#include <agw/runtime.hpp>
#include <cassert>
#include <cstdint>
#include <string_view>

namespace {
using namespace agw::sdk;
using HandlerContext = HttpContext;
unsigned next{}, registrations{};
constexpr std::string_view paths[] = {
  "/api/v1/value/42", "/api/v1/value/-42", "/api/v1/value/4x",
  "/api/v1/value/2147483648", "/api/v1/value/1.25", "/api/v1/value/-2.5e2",
  "/api/v1/value/1e999", "/api/v1/value/nan", "/api/v1/value/true",
  "/api/v1/value/false", "/api/v1/value/1", "/api/v1/value/0",
  "/api/v1/value/TRUE", "/api/v1/value/1x", "/api/v1/value/1e100"
};
AGW_GET(1, "/api/v1/value/{value}", Check) {
  const auto text = context.Parameter("value");
  assert(!text.empty() && context.Parameter("missing").empty());
  int number = 17;
  assert(!context.IntegerParameter("missing", number) && number == 17);
  bool boolean = true;
  assert(!context.BoolParameter("missing", boolean) && boolean);
  double real = 17;
  assert(!context.FloatParameter("missing", real) && real == 17);
  switch (next) {
  case 1: assert(context.IntegerParameter("value", number) && number == 42); break;
  case 2: {
    assert(context.IntegerParameter("value", number) && number == -42);
    unsigned u = 12;
    assert(!context.IntegerParameter("value", u) && u == 12);
    break;
  }
  case 3: case 4:
    assert(!context.IntegerParameter("value", number) && number == 17); break;
  case 5: assert(context.FloatParameter("value", real) && real == 1.25); break;
  case 6: {
    float f = 0;
    assert(context.FloatParameter("value", f) && f == -250.0f); break;
  }
  case 7: case 8: case 14:
    assert(!context.FloatParameter("value", real) && real == 17); break;
  case 9: case 11: assert(context.BoolParameter("value", boolean) && boolean); break;
  case 10: case 12: assert(context.BoolParameter("value", boolean) && !boolean); break;
  case 13: assert(!context.BoolParameter("value", boolean) && boolean); break;
  case 15: {
    float f = 2;
    assert(!context.FloatParameter("value", f) && f == 2); break;
  }
  default: assert(false);
  }
  assert(context.Send(200, "text/plain", "ok") == 0);
}
constexpr auto routes = MakeRouteRegistry(Check_route);
}
namespace agw::sdk {
Result Client::Connect() { return 0; }
void Client::Close() { generation_ = 0; }
Result Client::GetProtocol(std::uint16_t &major, std::uint16_t &minor) { major = 1; minor = 0; return 0; }
Result Client::AbandonBody(std::uint64_t) { return 0; }
Result Client::Register(std::span<const Route>) { generation_ = 1; return ++registrations == 1 ? 0 : InvalidArgument; }
Result Client::Claim(std::span<std::byte>, Request &request) {
  if (next == std::size(paths)) return WouldBlock;
  request = {}; request.route_id = 1; request.path = paths[next++]; return 0;
}
Result Client::ClaimWebSocket(std::span<std::byte>, WebSocketEvent &, std::uint64_t) { return WouldBlock; }
Result Client::Wait(std::uint64_t) { return Unavailable; }
Result Client::Complete(std::uint64_t, std::uint16_t, std::string_view, std::span<const std::byte>, std::span<std::byte>) { return 0; }
Result Client::CheckClaim(std::uint64_t, bool &) { return Unavailable; }
Result Client::EndStream(std::uint64_t, bool) { return 0; }
Result Client::ResolveWebSocket(std::uint64_t, bool) { return 0; }
Result Client::CloseWebSocket(std::uint64_t, std::uint16_t, std::string_view) { return 0; }
}
int main() {
  auto runtime = MakeRuntime<1>(routes);
  assert(runtime.Run() == InvalidArgument);
  assert(next == std::size(paths));
}
