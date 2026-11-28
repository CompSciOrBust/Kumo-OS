#define AGW_TEST_REAL_THREADS
#include <agw/runtime.hpp>
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

namespace {
using namespace agw::sdk;
std::atomic<bool> pending_claimed{}, http_done{}, closed_entered{}, release_closed{};
std::atomic<bool> disconnect_case{}, allow_disconnect{};
std::atomic<int> closed_calls{}, premature_claims{}, retry_attempts{};
std::atomic<int> connects{}, registrations{};
bool http_claimed{}, ws_claimed{};
ThreadFunc websocket_entry{};
std::thread::id dispatcher_id;
using HandlerContext = HttpContext;
AGW_GET(1, "/api/v1/test", Http) {
  assert(context.Send(200, "text/plain", "ok") == 0);
  http_done = true;
}
constexpr auto routes = MakeRouteRegistry(Http_route);
void OnWebSocket(WebSocketContext &context) {
  assert(std::this_thread::get_id() != dispatcher_id);
  assert(context.event.event == WebSocketEventType::Closed);
  assert(context.event.channel == 42 && context.event.close_code == 1001);
  assert(context.event.payload.size() == 1 && context.event.payload[0] == std::byte{0x5a});
  ++closed_calls;
  closed_entered = true;
  while (!release_closed.load()) std::this_thread::yield();
}
bool FailWebSocketCreate(ThreadFunc function) {
  if (!pending_claimed.load()) return false;
  if (!websocket_entry) websocket_entry = function;
  if (function != websocket_entry) return false;
  const auto attempt = ++retry_attempts;
  return disconnect_case.load() || attempt <= 4 || !http_done.load();
}
}
namespace agw::sdk {
Result Client::Connect() { ++connects; return 0; }
void Client::Close() { generation_ = 0; }
Result Client::GetProtocol(std::uint16_t &major, std::uint16_t &minor) { major = 1; minor = 0; return 0; }
Result Client::AbandonBody(std::uint64_t) { return 0; }
Result Client::Register(std::span<const Route>) { generation_ = 1; return ++registrations == 1 ? 0 : InvalidArgument; }
Result Client::Claim(std::span<std::byte>, Request &request) {
  if (pending_claimed.load() && !http_claimed) {
    http_claimed = true; request = {}; request.route_id = 1; request.path = "/api/v1/test"; return 0;
  }
  if (disconnect_case.load()) return allow_disconnect.load() ? Unavailable : WouldBlock;
  return closed_calls.load() && release_closed.load() ? Unavailable : WouldBlock;
}
Result Client::ClaimWebSocket(std::span<std::byte> input, WebSocketEvent &event, std::uint64_t) {
  if (!ws_claimed) {
    ws_claimed = true; pending_claimed = true; input[0] = std::byte{0x5a};
    event = {}; event.channel = 42; event.event = WebSocketEventType::Closed;
    event.close_code = 1001; event.payload = input.first(1); return 0;
  }
  if (retry_attempts.load() <= 4) ++premature_claims;
  return WouldBlock;
}
Result Client::Wait(std::uint64_t) { return Unavailable; }
Result Client::Complete(std::uint64_t, std::uint16_t, std::string_view, std::span<const std::byte>, std::span<std::byte>) { return 0; }
Result Client::EndStream(std::uint64_t, bool) { return 0; }
Result Client::ResolveWebSocket(std::uint64_t, bool) { return 0; }
Result Client::CloseWebSocket(std::uint64_t, std::uint16_t, std::string_view) { return 0; }
}
void run_case(bool disconnect) {
  pending_claimed = false; http_done = false; closed_entered = false; release_closed = false;
  disconnect_case = disconnect; allow_disconnect = false; closed_calls = 0; premature_claims = 0;
  retry_attempts = 0; connects = 0; registrations = 0; http_claimed = false; ws_claimed = false;
  websocket_entry = nullptr; thread_create_failure_hook = FailWebSocketCreate;
  auto runtime = agw::sdk::MakeRuntime<1>(routes, OnWebSocket);
  Result result{};
  std::thread runner([&] { dispatcher_id = std::this_thread::get_id(); result = runtime.Run(); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while ((!http_done.load() || retry_attempts.load() < 4 || (!disconnect && !closed_entered.load())) &&
         std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  const bool progressed = http_done && retry_attempts >= 4;
  const bool delivered = closed_entered;
  // Before retry succeeds, a pending event must block further WebSocket claims.
  const auto early_claims = premature_claims.load();
  allow_disconnect = true; release_closed = true;
  runner.join();
  thread_create_failure_hook = nullptr;
  assert(progressed && early_claims == 0);
  assert(result == InvalidArgument && connects == 2 && registrations == 2);
  const auto stats = runtime.Stats();
  if (disconnect) {
    assert(!delivered && closed_calls == 0);
    assert(stats.websocket_pending_closed_dropped_on_disconnect == 1);
  } else {
    assert(delivered && closed_calls == 1);
    assert(stats.websocket_thread_create_failures == 4);
    assert(stats.websocket_pending_closed_dropped_on_disconnect == 0);
  }
}
int main() { run_case(false); run_case(true); }
