#define AGW_TEST_REAL_THREADS
#include <agw/runtime.hpp>
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

namespace {
using namespace agw::sdk;
enum class Mode { Idle, Http, WebSocket, PendingClosed, Reconnecting, ClaimInFlight };
std::atomic<Mode> mode;
std::atomic<bool> connected{}, waiting{}, entered{}, observed_stop{}, release_handler{}, closed{};
std::atomic<bool> claim_entered{}, allow_claim{};
std::atomic<int> connects{}, registrations{}, websocket_callbacks{};
bool http_claimed{}, ws_claimed{};
using HandlerContext = HttpContext;
AGW_GET(1, "/api/v1/test", Handler) {
  entered = true;
  while (!context.StopRequested()) std::this_thread::yield();
  bool cancelled = false;
  assert(context.Cancelled(cancelled) == 0 && cancelled);
  observed_stop = true;
  while (!release_handler.load()) std::this_thread::yield();
}
constexpr auto routes = MakeRouteRegistry(Handler_route);
void OnWebSocket(WebSocketContext &context) {
  ++websocket_callbacks;
  entered = true;
  while (!context.StopRequested()) std::this_thread::yield();
  observed_stop = true;
  while (!release_handler.load()) std::this_thread::yield();
}
bool FailCreate(ThreadFunc) { return mode == Mode::PendingClosed; }
bool WaitFor(const std::atomic<bool> &value) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!value.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  return value.load();
}
}
namespace agw::sdk {
Result Client::Connect() {
  ++connects;
  connected = true;
  return mode == Mode::Reconnecting ? Unavailable : 0;
}
void Client::Close() { generation_ = 0; closed = true; }
Result Client::GetProtocol(std::uint16_t &major, std::uint16_t &minor) { major = 1; minor = 0; return 0; }
Result Client::AbandonBody(std::uint64_t) { return 0; }
Result Client::Register(std::span<const Route>) { ++registrations; generation_ = 1; return 0; }
Result Client::Claim(std::span<std::byte>, Request &request) {
  if (mode == Mode::ClaimInFlight && !http_claimed) {
    http_claimed = true; claim_entered = true;
    while (!allow_claim.load()) std::this_thread::yield();
    request = {}; request.route_id = 1; request.sequence = 7;
    request.path = "/api/v1/test"; return 0;
  }
  if (mode == Mode::Http && !http_claimed) {
    http_claimed = true; request = {}; request.route_id = 1; request.sequence = 7;
    request.path = "/api/v1/test"; return 0;
  }
  return WouldBlock;
}
Result Client::ClaimWebSocket(std::span<std::byte>, WebSocketEvent &event, std::uint64_t) {
  if ((mode == Mode::WebSocket || mode == Mode::PendingClosed) && !ws_claimed) {
    ws_claimed = true; event = {}; event.channel = 42;
    event.event = mode == Mode::WebSocket ? WebSocketEventType::Message : WebSocketEventType::Closed;
    if (mode == Mode::PendingClosed) entered = true;
    return 0;
  }
  return WouldBlock;
}
Result Client::Wait(std::uint64_t timeout) {
  waiting = true;
  std::this_thread::sleep_for(std::chrono::nanoseconds(timeout));
  return MAKERESULT(Module_Kernel, KernelError_TimedOut);
}
Result Client::Complete(std::uint64_t, std::uint16_t, std::string_view, std::span<const std::byte>, std::span<std::byte>) { return 0; }
Result Client::CheckClaim(std::uint64_t, bool &) { return Unavailable; }
Result Client::EndStream(std::uint64_t, bool) { return 0; }
Result Client::ResolveWebSocket(std::uint64_t, bool) { return 0; }
Result Client::CloseWebSocket(std::uint64_t, std::uint16_t, std::string_view) { return 0; }
}
void run_case(Mode selected) {
  mode = selected; connected = false; waiting = false; entered = false; observed_stop = false;
  release_handler = false; closed = false; connects = 0; registrations = 0; websocket_callbacks = 0;
  http_claimed = false; ws_claimed = false; claim_entered = false; allow_claim = false;
  thread_create_failure_hook = FailCreate;
  auto runtime = MakeRuntime<1>(routes, OnWebSocket);
  std::atomic<bool> returned{};
  Result result = 999;
  std::thread runner([&] { result = runtime.Run(); returned = true; });
  const bool ready = selected == Mode::Idle ? WaitFor(waiting) :
                     selected == Mode::Reconnecting ? WaitFor(connected) :
                     selected == Mode::ClaimInFlight ? WaitFor(claim_entered) : WaitFor(entered);
  if (selected == Mode::PendingClosed) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!runtime.Stats().websocket_thread_create_failures &&
           std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    assert(runtime.Stats().websocket_thread_create_failures > 0);
  }
  runtime.RequestStop();
  allow_claim = true;
  runtime.RequestStop(); // Repeated requests are harmless.
  bool saw_stop = true, waited_for_handler = true, session_closed = true;
  if (selected == Mode::Http || selected == Mode::WebSocket) {
    saw_stop = WaitFor(observed_stop);
    session_closed = WaitFor(closed);
    waited_for_handler = !returned.load();
  }
  release_handler = true;
  runner.join();
  thread_create_failure_hook = nullptr;
  assert(ready && saw_stop && session_closed && waited_for_handler);
  assert(result == 0 && runtime.StopRequested());
  assert(runtime.Run() == 0); // A stopped runtime stays stopped.
  if (selected == Mode::ClaimInFlight) assert(!entered.load());
  if (selected == Mode::PendingClosed) {
    assert(websocket_callbacks == 0);
    assert(runtime.Stats().websocket_pending_closed_dropped_on_shutdown == 1);
    assert(runtime.Stats().websocket_pending_closed_dropped_on_disconnect == 0);
  }
}
int main() {
  run_case(Mode::Idle);
  run_case(Mode::Http);
  run_case(Mode::WebSocket);
  run_case(Mode::PendingClosed);
  run_case(Mode::Reconnecting);
  run_case(Mode::ClaimInFlight);
  auto runtime = MakeRuntime<1>(routes);
  const auto previous_connects = connects.load();
  runtime.RequestStop();
  assert(runtime.Run() == 0 && connects == previous_connects);
}
