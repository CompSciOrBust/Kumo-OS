#include <kumo/api_gateway.h>
#include <agw/client.hpp>

#include "../session.hpp"
#include <algorithm>
#include <new>

struct ApiGatewayClient {
    agw::sdk::Client session;
};

namespace {
using namespace kumo::detail;
using namespace agw::sdk;
static_assert(ApiGatewayMaxHeaders == MaxHeaders);

std::span<std::byte> Bytes(void *buffer, size_t size) {
    return {static_cast<std::byte *>(buffer), size};
}

std::span<const std::byte> Bytes(const void *buffer, size_t size) {
    return {static_cast<const std::byte *>(buffer), size};
}

ApiGatewayText View(std::string_view text) { return {text.data(), text.size()}; }

std::string_view View(ApiGatewayText text) {
    return text.size ? std::string_view{text.data, text.size} : std::string_view{};
}

void CopyRequest(const Request &request, ApiGatewayRequest &out) {
    out = {};
    out.sequence = request.sequence;
    out.deadline = request.deadline;
    std::copy(request.request_id.begin(), request.request_id.end(),
              reinterpret_cast<std::byte *>(out.request_id));
    out.route_id = request.route_id;
    out.method = static_cast<ApiGatewayMethod>(request.method);
    out.transport = request.transport;
    out.path = View(request.path);
    out.query = View(request.query);
    out.header_count = request.header_count;
    for (size_t i = 0; i < request.header_count; ++i)
        out.headers[i] = {View(request.headers[i].name), View(request.headers[i].value)};
    out.body = request.body.data();
    out.body_size = request.body.size();
    out.streaming_body = request.streaming_body;
}

bool CopyHeaders(const ApiGatewayHeader *headers, size_t count, std::span<Header> out) {
    if ((!headers && count) || count > out.size())
        return false;
    for (size_t i = 0; i < count; ++i) {
        const auto &h = headers[i];
        if ((!h.name.data && h.name.size) || (!h.value.data && h.value.size))
            return false;
        out[i] = {View(h.name), View(h.value)};
    }
    return true;
}
} // namespace

Result apiGatewayConnect(ApiGatewayClient **out) {
    if (!out || *out)
        return BadInput;
    auto *client = new (std::nothrow) ApiGatewayClient;
    if (!client)
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    const Result rc = client->session.Connect();
    if (R_FAILED(rc))
        delete client;
    else
        *out = client;
    return rc;
}

void apiGatewayClose(ApiGatewayClient **client) {
    if (client) {
        delete *client;
        *client = nullptr;
    }
}

Result apiGatewayGetProtocol(ApiGatewayClient *client, u16 *major, u16 *minor) {
    return client && major && minor ? client->session.GetProtocol(*major, *minor) : BadInput;
}

Result apiGatewayRegister(ApiGatewayClient *client, const ApiGatewayRoute *routes, size_t count) {
    if (!client || !routes || !count || count > agw::MaxRoutesPerController)
        return BadInput;
    std::array<Route, agw::MaxRoutesPerController> entries;
    for (size_t i = 0; i < count; ++i) {
        const auto &route = routes[i];
        if (!route.websocket && (route.method < ApiGatewayGet || route.method > ApiGatewayDelete))
            return BadInput;
        entries[i] = {route.id, route.websocket ? Method::Get : static_cast<Method>(route.method),
                      route.websocket ? RouteKind::WebSocket : RouteKind::Http,
                      BoundedText(route.path, 128), route.max_body, route.streaming};
    }
    return client->session.Register(std::span(entries).first(count));
}

Result apiGatewayUnregister(ApiGatewayClient *client) {
    return client ? client->session.Unregister() : BadInput;
}

Result apiGatewayWait(ApiGatewayClient *client, u64 timeout_ns) {
    if (!client)
        return BadInput;
    return client->session.Generation() ? client->session.Wait(timeout_ns) : NotRegistered;
}

Result apiGatewayClaim(ApiGatewayClient *client, void *buffer, size_t capacity, ApiGatewayRequest *out) {
    if (!client || (!buffer && capacity) || !out)
        return BadInput;
    Request request{};
    const Result rc = client->session.Claim(Bytes(buffer, capacity), request);
    if (R_SUCCEEDED(rc))
        CopyRequest(request, *out);
    return rc;
}

Result apiGatewayComplete(ApiGatewayClient *client, u64 sequence, u16 status,
                          const ApiGatewayHeader *headers, size_t count, const void *body,
                          size_t body_size, void *scratch, size_t scratch_size) {
    std::array<Header, MaxHeaders> entries;
    if (!client || (!body && body_size) || (!scratch && scratch_size) ||
        !CopyHeaders(headers, count, entries))
        return BadInput;
    return client->session.Complete(sequence, status, std::span(entries).first(count),
                                   Bytes(body, body_size), Bytes(scratch, scratch_size));
}

Result apiGatewayReadBody(ApiGatewayClient *client, u64 sequence, void *buffer, size_t capacity,
                          size_t *bytes_read, bool *end) {
    return client && (buffer || !capacity) && bytes_read && end ?
        client->session.ReadBody(sequence, Bytes(buffer, capacity), *bytes_read, *end) : BadInput;
}

Result apiGatewayAbandonBody(ApiGatewayClient *client, u64 sequence) {
    return client ? client->session.AbandonBody(sequence) : BadInput;
}

Result apiGatewayCheckClaim(ApiGatewayClient *client, u64 sequence, bool *cancelled) {
    return client && cancelled ? client->session.CheckClaim(sequence, *cancelled) : BadInput;
}

Result apiGatewayBeginStream(ApiGatewayClient *client, u64 sequence, u16 status,
                             const ApiGatewayHeader *headers, size_t count, u64 length, bool chunked) {
    std::array<Header, MaxHeaders> entries;
    if (!client || !CopyHeaders(headers, count, entries))
        return BadInput;
    return client->session.BeginStream(sequence, status, std::span(entries).first(count), length, chunked);
}

Result apiGatewayWriteStream(ApiGatewayClient *client, u64 sequence, const void *block, size_t size) {
    return client && (block || !size) ? client->session.WriteStream(sequence, Bytes(block, size)) : BadInput;
}

Result apiGatewayEndStream(ApiGatewayClient *client, u64 sequence, bool abort_stream) {
    return client ? client->session.EndStream(sequence, abort_stream) : BadInput;
}

Result apiGatewayClaimWebSocket(ApiGatewayClient *client, void *buffer, size_t capacity,
                                 ApiGatewayWebSocketEvent *out) {
    if (!client || (!buffer && capacity) || !out)
        return BadInput;
    WebSocketEvent event{};
    const Result rc = client->session.ClaimWebSocket(Bytes(buffer, capacity), event);
    if (R_SUCCEEDED(rc)) {
        *out = {event.channel, static_cast<ApiGatewayWebSocketEventType>(event.event),
                static_cast<ApiGatewayWebSocketOpcode>(event.opcode), event.close_code,
                event.payload.data(), event.payload.size()};
    }
    return rc;
}

Result apiGatewayDecodeWebSocketOpen(const ApiGatewayWebSocketEvent *event, ApiGatewayRequest *out) {
    if (!event || event->type != ApiGatewayWsOpen || (!event->payload && event->payload_size) || !out)
        return BadInput;
    Request request{};
    const Result rc = Client::DecodeRequest(Bytes(event->payload, event->payload_size), request);
    if (R_SUCCEEDED(rc))
        CopyRequest(request, *out);
    return rc;
}

Result apiGatewayAcceptWebSocket(ApiGatewayClient *client, u64 channel) {
    return client ? client->session.ResolveWebSocket(channel, true) : BadInput;
}

Result apiGatewayRejectWebSocket(ApiGatewayClient *client, u64 channel) {
    return client ? client->session.ResolveWebSocket(channel, false) : BadInput;
}

Result apiGatewaySendText(ApiGatewayClient *client, u64 channel, ApiGatewayText text) {
    return client && (text.data || !text.size) ?
        client->session.SendWebSocket(channel, WebSocketOpcode::Text, Bytes(text.data, text.size)) : BadInput;
}

Result apiGatewaySendBinary(ApiGatewayClient *client, u64 channel, const void *data, size_t size) {
    return client && (data || !size) ?
        client->session.SendWebSocket(channel, WebSocketOpcode::Binary, Bytes(data, size)) : BadInput;
}

Result apiGatewayCloseWebSocket(ApiGatewayClient *client, u64 channel, u16 code, const char *reason) {
    return client ? client->session.CloseWebSocket(channel, code, BoundedText(reason, 123)) : BadInput;
}
