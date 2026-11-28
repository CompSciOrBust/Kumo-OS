#define AGW_TEST_REAL_THREADS
#include <agw/runtime.hpp>
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

namespace {
std::atomic<bool> release_first{};
std::atomic<int> first_entered{}, other_completed{}, first_completed{}, second_completed{}, closed_completed{};
int registrations;
bool claimed[4]{};
using HandlerContext = agw::sdk::HttpContext;
AGW_GET(1, "/test", Http) { (void)context; }
constexpr auto routes = agw::sdk::MakeRouteRegistry(Http_route);
void OnWebSocket(agw::sdk::WebSocketContext &ctx) {
  const auto &event = ctx.event;
  if (event.channel == 1 && event.close_code == 1) {
    first_entered = 1;
    while (!release_first.load()) std::this_thread::yield();
    first_completed = 1;
  } else if (event.channel == 2) {
    other_completed = 1;
  } else if (event.event == agw::sdk::WebSocketEventType::Message) {
    assert(first_completed == 1);
    second_completed = 1;
  } else {
    assert(second_completed == 1);
    closed_completed = 1;
  }
}
}
namespace agw::sdk {
Result Client::Connect() { return 0; }
void Client::Close() { generation_ = 0; }
Result Client::GetProtocol(std::uint16_t &major, std::uint16_t &minor) { major = 1; minor = 0; return 0; }
Result Client::AbandonBody(std::uint64_t) { return 0; }
Result Client::Register(std::span<const Route>) { generation_ = 1; return ++registrations == 1 ? 0 : InvalidArgument; }
Result Client::Claim(std::span<std::byte>, Request &) { return WouldBlock; }
Result Client::ClaimWebSocket(std::span<std::byte>, WebSocketEvent &event, std::uint64_t excluded) {
  constexpr std::uint64_t channels[] = {1, 1, 2, 1};
  for (int i = 0; i < 4; ++i) {
    if (claimed[i] || channels[i] == excluded) continue;
    if (channels[i] == 2 && !first_entered.load()) continue;
    if (i == 3 && !claimed[1]) continue;
    claimed[i] = true; event = {}; event.channel = channels[i];
    event.event = i == 3 ? WebSocketEventType::Closed : WebSocketEventType::Message;
    event.close_code = i == 0 ? 1 : 0;
    return 0;
  }
  return closed_completed.load() ? Unavailable : WouldBlock;
}
Result Client::Wait(std::uint64_t) { return Unavailable; }
Result Client::Complete(std::uint64_t, std::uint16_t, std::string_view, std::span<const std::byte>, std::span<std::byte>) { return 0; }
Result Client::EndStream(std::uint64_t, bool) { return 0; }
Result Client::ResolveWebSocket(std::uint64_t, bool) { return 0; }
Result Client::CloseWebSocket(std::uint64_t, std::uint16_t, std::string_view) { return 0; }
}
int main() {
  auto runtime = agw::sdk::MakeRuntime<1>(routes, OnWebSocket);
  Result result = 0;
  std::thread runner([&] { result = runtime.Run(); });
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while ((!first_entered.load() || !other_completed.load()) && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  bool independent_progress = first_entered && other_completed && !second_completed && !closed_completed;
  auto during = runtime.Stats();
  release_first = true;
  runner.join();
  assert(independent_progress);
  assert(first_completed && second_completed && closed_completed);
  assert(during.websocket_handlers_peak == 2);
  assert(result == agw::sdk::InvalidArgument);
}
