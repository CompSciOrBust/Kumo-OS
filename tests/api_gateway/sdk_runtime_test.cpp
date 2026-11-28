#include <agw/runtime.hpp>
#include <cassert>
#include <string>
#include <vector>

namespace {
int connects, claims, registrations, stream_aborts, ws_claims, ws_rejections, ws_callbacks, cancelled_checks, stale_begins;
std::vector<std::uint64_t> ws_closed_channels;
std::vector<std::uint64_t> ws_callback_channels;
std::vector<std::string> replies;
using HandlerContext = agw::sdk::HttpContext;
AGW_GET(1, "/api/v1/user/{id}", GetUser) {
  int id = -1;
  if (!context.IntegerParameter("id", id))
    context.Send(400, "text/plain", "invalid id");
  else {
    assert(id == 42);
    context.Json(200, "ok");
  }
}
AGW_GET(2, "/api/v1/missing", Missing) { (void)context; }
AGW_GET(3, "/api/v1/stream", Stream) {
  assert(R_SUCCEEDED(context.BeginStream(200, "text/plain", 2)));
}
AGW_GET(4, "/api/v1/cancelled", Cancelled) {
  bool cancelled = false;
  assert(context.Cancelled(cancelled) == 0 && cancelled);
}
AGW_GET(5, "/api/v1/stale-stream", StaleStream) {
  assert(context.BeginStream(200, "text/plain", 2) == agw::sdk::StaleRequest);
}
void OnWebSocket(agw::sdk::WebSocketContext &context) {
  ++ws_callbacks;
  ws_callback_channels.push_back(context.event.channel);
}
constexpr auto routes =
    agw::sdk::MakeRouteRegistry(GetUser_route, Missing_route, Stream_route, Cancelled_route, StaleStream_route);
static_assert(sizeof(agw::sdk::Runtime<decltype(routes), 32>) > 0);
using TestRuntime = agw::sdk::Runtime<decltype(routes), 1>;
static_assert(TestRuntime::ObjectBytes() == sizeof(TestRuntime));
static_assert(TestRuntime::WorkerCount == 1);
static_assert(TestRuntime::MaxThreadStackBytes == 3 * 32 * 1024);
} // namespace
namespace agw::sdk {
Result Client::Connect() {
  ++connects;
  return 0;
}
void Client::Close() {}
Result Client::GetProtocol(std::uint16_t &major, std::uint16_t &minor) {
  major = 1;
  minor = 0;
  return 0;
}
Result Client::AbandonBody(std::uint64_t) { return 0; }
Result Client::Register(std::span<const Route> entries) {
  assert(entries.size() == 5);
  generation_ = 1;
  return ++registrations == 1 ? 0 : InvalidArgument;
}
Result Client::Claim(std::span<std::byte>, Request &request) {
  ++claims;
  if (claims == 1) {
    request = {};
    request.route_id = 1;
    request.path = "/api/v1/user/42";
    return 0;
  }
  if (claims == 2) {
    request = {};
    request.route_id = 1;
    request.path = "/api/v1/user/4x";
    return 0;
  }
  if (claims == 3) {
    request = {};
    request.route_id = 2;
    request.path = "/api/v1/missing";
    return 0;
  }
  if (claims == 4) {
    request = {};
    request.route_id = 3;
    request.path = "/api/v1/stream";
    return 0;
  }
  if (claims == 5 || claims == 6) {
    request = {};
    request.route_id = 1;
    request.path = "/api/v1/user/42";
    if (claims == 5) fail_next_thread_create = true;
    else fail_next_thread_start = true;
    return 0;
  }
  if (claims == 7 || claims == 8) {
    request = {};
    request.sequence = claims;
    request.route_id = claims == 7 ? 4 : 5;
    return 0;
  }
  return WouldBlock;
}
Result Client::CheckClaim(std::uint64_t sequence, bool &cancelled) {
  assert(sequence == 7); ++cancelled_checks; cancelled = true; return 0;
}
Result Client::ClaimWebSocket(std::span<std::byte>, WebSocketEvent &event, std::uint64_t) {
  if (ws_claims == 7 && claims < 6) return WouldBlock;
  if (++ws_claims <= 8) {
    event = {};
    event.channel = ws_claims;
    event.event = ws_claims <= 3 ? WebSocketEventType::Open :
                  ws_claims <= 5 || ws_claims == 8 ? WebSocketEventType::Message : WebSocketEventType::Closed;
    if (ws_claims == 1 || ws_claims == 4 || ws_claims == 6 || ws_claims == 8) fail_next_thread_create = true;
    else if (ws_claims == 2 || ws_claims == 5 || ws_claims == 7) fail_next_thread_start = true;
    return 0;
  }
  return WouldBlock;
}
Result Client::Wait(std::uint64_t) { return Unavailable; }
Result Client::Complete(std::uint64_t sequence, std::uint16_t status, std::string_view,
                        std::span<const std::byte> body, std::span<std::byte>) {
  replies.emplace_back(
      std::to_string(status) + ":" +
      std::string(reinterpret_cast<const char *>(body.data()), body.size()));
  return sequence == 7 ? StaleRequest : 0;
}
Result Client::BeginStream(std::uint64_t sequence, std::uint16_t, std::string_view,
                           std::uint64_t, bool, std::string_view) {
  if (sequence == 8) { ++stale_begins; return StaleRequest; }
  return 0;
}
Result Client::EndStream(std::uint64_t, bool abort) {
  if (abort)
    ++stream_aborts;
  return 0;
}
Result Client::ResolveWebSocket(std::uint64_t, bool accept) {
  if (!accept) ++ws_rejections;
  return 0;
}
Result Client::CloseWebSocket(std::uint64_t channel, std::uint16_t code, std::string_view reason) {
  assert(code == 1011 && reason.empty());
  ws_closed_channels.push_back(channel);
  if (channel == 4) return StaleRequest; // A concurrent close is harmless.
  return channel == 8 ? Unavailable : 0;  // Failure must force a reconnect.
}
} // namespace agw::sdk
int main() {
  auto runtime = agw::sdk::MakeRuntime<1>(routes, OnWebSocket);
  assert(runtime.Run() == agw::sdk::InvalidArgument);
  assert(connects == 2 && registrations == 2);
  assert((replies == std::vector<std::string>{"200:ok", "400:invalid id",
                                              "500:handler did not respond",
                                              "500:handler unavailable", "500:handler unavailable",
                                              "500:handler did not respond"}));
  assert(cancelled_checks == 1 && stale_begins == 1);
  assert(stream_aborts == 1);
  auto stats = runtime.Stats();
  assert(stats.http_thread_create_failures == 1 && stats.http_thread_start_failures == 1);
  assert(stats.websocket_thread_create_failures == 4 && stats.websocket_thread_start_failures == 3);
  assert(stats.http_handlers_running == 0 && stats.http_handlers_peak == 1);
  assert(stats.websocket_handlers_running == 0 && stats.websocket_handlers_peak == 1);
  assert(ws_callbacks == 3 && ws_rejections == 3);
  assert((ws_callback_channels == std::vector<std::uint64_t>{3, 6, 7}));
  assert((ws_closed_channels == std::vector<std::uint64_t>{4, 5, 8}));
}
