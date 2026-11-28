#define AGW_TEST_REAL_THREADS
#include <agw/runtime.hpp>
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

namespace {
std::atomic<bool> entered{}, closed{}, observed_loss{}, release_handler{};
std::atomic<int> connects{}, completes{}, registrations{}, stream_begins{}, stream_ends{};
std::atomic<Result> send_result{};
bool delivered{}, streaming_case{};
using HandlerContext = agw::sdk::HttpContext;
AGW_GET(1, "/api/v1/test", Handler) {
  if (streaming_case)
    assert(R_SUCCEEDED(context.BeginStream(200, "text/plain", 2)));
  entered = true;
  while (!closed.load() && !release_handler.load()) std::this_thread::yield();
  if (!closed.load()) return;
  send_result = streaming_case ? context.EndStream(true) : context.Send(200, "text/plain", "late reply");
  assert(context.request.path == "/api/v1/test");
  observed_loss = true;
  while (!release_handler.load()) std::this_thread::yield();
}
constexpr auto routes = agw::sdk::MakeRouteRegistry(Handler_route);
}
namespace agw::sdk {
Result Client::Connect() { ++connects; return 0; }
void Client::Close() { generation_ = 0; closed = true; }
Result Client::GetProtocol(std::uint16_t &major, std::uint16_t &minor) { major = 1; minor = 0; return 0; }
Result Client::AbandonBody(std::uint64_t) { return 0; }
Result Client::Register(std::span<const Route>) { generation_ = 1; return ++registrations == 1 ? 0 : InvalidArgument; }
Result Client::Claim(std::span<std::byte> buffer, Request &request) {
  if (!delivered) {
    constexpr std::string_view path = "/api/v1/test";
    std::copy(path.begin(), path.end(), reinterpret_cast<char *>(buffer.data()));
    request = {}; request.route_id = 1;
    request.path = {reinterpret_cast<const char *>(buffer.data()), path.size()};
    delivered = true; return 0;
  }
  return entered.load() ? Unavailable : WouldBlock;
}
Result Client::ClaimWebSocket(std::span<std::byte>, WebSocketEvent &, std::uint64_t) { return WouldBlock; }
Result Client::Wait(std::uint64_t) { return Unavailable; }
Result Client::Complete(std::uint64_t, std::uint16_t, std::string_view, std::span<const std::byte>, std::span<std::byte>) { ++completes; return 0; }
Result Client::BeginStream(std::uint64_t, std::uint16_t, std::string_view, std::uint64_t, bool, std::string_view) { ++stream_begins; return 0; }
Result Client::EndStream(std::uint64_t, bool) { ++stream_ends; return 0; }
Result Client::ResolveWebSocket(std::uint64_t, bool) { return 0; }
Result Client::CloseWebSocket(std::uint64_t, std::uint16_t, std::string_view) { return 0; }
}
void run_case(bool stream) {
  entered = false; closed = false; observed_loss = false; release_handler = false;
  connects = 0; completes = 0; registrations = 0; stream_begins = 0; stream_ends = 0;
  send_result = 0; delivered = false; streaming_case = stream;
  auto runtime = agw::sdk::MakeRuntime<2>(routes);
  Result result = 0;
  std::thread runner([&] { result = runtime.Run(); });
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!observed_loss.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  bool observed = observed_loss.load();
  // Give Run an opportunity to reconnect while the old handler remains live.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  bool waited_for_handler = connects.load() == 1 && runtime.Stats().http_handlers_running == 1;
  release_handler = true;
  runner.join();
  assert(observed && waited_for_handler);
  assert(send_result == agw::sdk::Unavailable && completes == 0);
  assert(stream_begins == (stream ? 1 : 0) && stream_ends == 0);
  assert(connects == 2 && registrations == 2 && result == agw::sdk::InvalidArgument);
  assert(runtime.Stats().http_handlers_running == 0);
}
int main() {
  run_case(false);
  run_case(true);
}
