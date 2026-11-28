#define AGW_TEST_REAL_THREADS
#include <agw/runtime.hpp>
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

namespace {
std::atomic<bool> release_handlers{};
std::atomic<int> entered{}, completed{};
int claims, registrations;
using HandlerContext = agw::sdk::HttpContext;
AGW_GET(1, "/test", TestHandler) {
  entered.fetch_add(1);
  while (!release_handlers.load()) std::this_thread::yield();
  context.Send(200, "text/plain", "ok");
  completed.fetch_add(1);
}
constexpr auto routes = agw::sdk::MakeRouteRegistry(TestHandler_route);
}
namespace agw::sdk {
Result Client::Connect() { return 0; }
void Client::Close() { generation_ = 0; }
Result Client::GetProtocol(std::uint16_t &major, std::uint16_t &minor) { major = 1; minor = 0; return 0; }
Result Client::AbandonBody(std::uint64_t) { return 0; }
Result Client::Register(std::span<const Route>) { generation_ = 1; return ++registrations == 1 ? 0 : InvalidArgument; }
Result Client::Claim(std::span<std::byte>, Request &request) {
  if (claims++ >= 2) return WouldBlock;
  request = {}; request.route_id = 1; request.path = "/test"; return 0;
}
Result Client::ClaimWebSocket(std::span<std::byte>, WebSocketEvent &, std::uint64_t) { return WouldBlock; }
Result Client::Wait(std::uint64_t) { return Unavailable; }
Result Client::Complete(std::uint64_t, std::uint16_t, std::string_view, std::span<const std::byte>, std::span<std::byte>) { return 0; }
Result Client::EndStream(std::uint64_t, bool) { return 0; }
Result Client::ResolveWebSocket(std::uint64_t, bool) { return 0; }
Result Client::CloseWebSocket(std::uint64_t, std::uint16_t, std::string_view) { return 0; }
}
int main() {
  auto runtime = agw::sdk::MakeRuntime<2>(routes);
  Result result = 0;
  std::thread runner([&] { result = runtime.Run(); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while ((entered.load() != 2 || runtime.Stats().http_all_workers_busy_polls == 0) &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  const auto during = runtime.Stats();
  release_handlers = true;
  runner.join();
  assert(entered == 2 && completed == 2);
  assert(during.http_handlers_running == 2 && during.http_handlers_peak == 2);
  assert(during.http_all_workers_busy_polls > 0);
  auto after = runtime.Stats();
  assert(after.http_handlers_running == 0 && after.http_handlers_peak == 2);
  assert(after.http_thread_create_failures == 0 && after.http_thread_start_failures == 0);
  assert(result == agw::sdk::InvalidArgument);
}
