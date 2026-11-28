#define AGW_TEST_REAL_THREADS
#include <agw/runtime.hpp>
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

namespace {
using namespace agw::sdk;
enum class Mode { ConnectFailure, QueryFailure, Mismatch, RegisterFailure };
Mode mode;
Result failure;
std::atomic<unsigned> connects{};
std::atomic<bool> release_retry{}, block_first{}, first_entered{}, release_first{};
using HandlerContext = HttpContext;
AGW_GET(1, "/test", Handler) { (void)context; }
constexpr auto routes = MakeRouteRegistry(Handler_route);
constexpr Result OtherError = MAKERESULT(42, 3);
}
namespace agw::sdk {
Result Client::Connect() {
  const auto attempt = ++connects;
  if (attempt == 1 && block_first) {
    first_entered = true;
    while (!release_first.load()) std::this_thread::yield();
  }
  if (attempt > 1) while (!release_retry.load()) std::this_thread::yield();
  if (mode == Mode::ConnectFailure && attempt == 1) return failure;
  return 0;
}
void Client::Close() { generation_ = 0; }
Result Client::GetProtocol(std::uint16_t &major, std::uint16_t &minor) {
  if (mode == Mode::QueryFailure && connects == 1) return failure;
  major = mode == Mode::Mismatch ? 2 : 1;
  minor = mode == Mode::Mismatch ? 7 : 0;
  return 0;
}
Result Client::AbandonBody(std::uint64_t) { return 0; }
Result Client::Register(std::span<const Route>) {
  if (mode == Mode::RegisterFailure && connects == 1) return failure;
  generation_ = 1; return 0;
}
Result Client::Claim(std::span<std::byte>, Request &) { return WouldBlock; }
Result Client::ClaimWebSocket(std::span<std::byte>, WebSocketEvent &, std::uint64_t) { return WouldBlock; }
Result Client::Wait(std::uint64_t) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); return MAKERESULT(Module_Kernel, KernelError_TimedOut); }
Result Client::Complete(std::uint64_t, std::uint16_t, std::string_view, std::span<const std::byte>, std::span<std::byte>) { return 0; }
Result Client::CheckClaim(std::uint64_t, bool &) { return Unavailable; }
Result Client::EndStream(std::uint64_t, bool) { return 0; }
Result Client::ResolveWebSocket(std::uint64_t, bool) { return 0; }
Result Client::CloseWebSocket(std::uint64_t, std::uint16_t, std::string_view) { return 0; }
}
void retry_case(Mode selected, Result raw, StartupStage stage, StartupError expected) {
  mode = selected; failure = raw; connects = 0; release_retry = false;
  auto runtime = MakeRuntime<1>(routes);
  auto initial = runtime.LastStartupError();
  assert(initial.stage == StartupStage::NotStarted && initial.error == StartupError::None && initial.attempt == 0);
  assert(runtime.CurrentStartupStage() == StartupStage::NotStarted);
  std::thread runner([&] { assert(runtime.Run() == 0); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  StartupDiagnostic diagnostic;
  do { diagnostic = runtime.LastStartupError(); std::this_thread::yield(); }
  while (diagnostic.error != expected && std::chrono::steady_clock::now() < deadline);
  assert(diagnostic.stage == stage && diagnostic.error == expected && diagnostic.result == raw && diagnostic.attempt == 1);
  while (connects < 2 && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  assert(connects >= 2 && runtime.CurrentStartupStage() == StartupStage::Connect);
  diagnostic = runtime.LastStartupError();
  assert(diagnostic.stage == stage && diagnostic.error == expected && diagnostic.result == raw && diagnostic.attempt == 1);
  release_retry = true;
  do { diagnostic = runtime.LastStartupError(); std::this_thread::yield(); }
  while (diagnostic.stage != StartupStage::Finished && std::chrono::steady_clock::now() < deadline);
  assert(diagnostic.stage == StartupStage::Finished && diagnostic.error == StartupError::None && diagnostic.result == 0);
  assert(diagnostic.protocol_major == 1 && diagnostic.protocol_minor == 0 && diagnostic.attempt == 2);
  runtime.RequestStop(); runner.join();
  assert(runtime.CurrentStartupStage() == StartupStage::Finished);
}
void register_case(Result raw, StartupError expected) {
  mode = Mode::RegisterFailure; failure = raw; connects = 0; release_retry = false;
  auto runtime = MakeRuntime<1>(routes);
  assert(runtime.Run() == raw);
  const auto diagnostic = runtime.LastStartupError();
  assert(diagnostic.stage == StartupStage::RegisterRoutes && diagnostic.error == expected && diagnostic.result == raw);
  assert(diagnostic.protocol_major == 1 && diagnostic.protocol_minor == 0 && diagnostic.attempt == 1);
}
int main() {
  // An SM ACL rejection is permanent and the original result is returned.
  mode = Mode::ConnectFailure; failure = MAKERESULT(21, 8); connects = 0;
  {
    auto runtime = MakeRuntime<1>(routes);
    assert(runtime.Run() == failure && connects == 1);
    const auto diagnostic = runtime.LastStartupError();
    assert(diagnostic.stage == StartupStage::Connect && diagnostic.error == StartupError::PermissionDenied);
    assert(diagnostic.result == failure && diagnostic.attempt == 1);
  }
  // A stop already requested while Connect was in progress takes precedence.
  connects = 0; block_first = true; first_entered = false; release_first = false;
  {
    auto runtime = MakeRuntime<1>(routes);
    Result result = 999;
    std::thread runner([&] { result = runtime.Run(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!first_entered && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    assert(first_entered);
    runtime.RequestStop(); release_first = true; runner.join();
    assert(result == 0 && connects == 1);
    assert(runtime.LastStartupError().error == StartupError::PermissionDenied);
  }
  block_first = false;
  // A stop during a transient failure's retry delay prevents another attempt.
  failure = OtherError; connects = 0;
  {
    auto runtime = MakeRuntime<1>(routes);
    Result result = 999;
    std::thread runner([&] { result = runtime.Run(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (runtime.LastStartupError().error != StartupError::ServiceOpenFailed &&
           std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    assert(runtime.LastStartupError().error == StartupError::ServiceOpenFailed);
    runtime.RequestStop(); release_retry = true; runner.join();
    assert(result == 0 && connects == 1);
  }
  retry_case(Mode::ConnectFailure, OtherError, StartupStage::Connect, StartupError::ServiceOpenFailed);
  retry_case(Mode::QueryFailure, OtherError, StartupStage::CheckProtocol, StartupError::ProtocolQueryFailed);
  retry_case(Mode::RegisterFailure, Unavailable, StartupStage::RegisterRoutes, StartupError::GatewayUnavailable);
  register_case(InvalidArgument, StartupError::InvalidRoutes);
  register_case(RouteConflict, StartupError::RouteConflict);
  register_case(PermissionDenied, StartupError::PermissionDenied);
  register_case(AlreadyRegistered, StartupError::AlreadyRegistered);
  register_case(UnsupportedVersion, StartupError::ProtocolMismatch);
  register_case(MAKERESULT(490, 99), StartupError::Unknown);
  mode = Mode::Mismatch; connects = 0;
  auto runtime = MakeRuntime<1>(routes);
  assert(runtime.Run() == InvalidArgument);
  const auto diagnostic = runtime.LastStartupError();
  assert(diagnostic.stage == StartupStage::CheckProtocol && diagnostic.error == StartupError::ProtocolMismatch);
  assert(diagnostic.result == 0 && diagnostic.protocol_major == 2 && diagnostic.protocol_minor == 7 && diagnostic.attempt == 1);
}
