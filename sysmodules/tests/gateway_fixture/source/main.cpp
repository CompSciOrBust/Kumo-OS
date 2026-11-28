#include <agw/runtime.hpp>
#include <algorithm>
#include <array>
#include <cstdio>
#include <switch.h>

using namespace agw::sdk;

namespace {
constexpr std::size_t StreamLength = 1'048'593;
constexpr std::size_t StreamBlockSize = 4096;
constexpr std::uint64_t RetryDelayNs = 10'000'000;

using HandlerContext = HttpContext;

AGW_GET(1, "/api/v1/fixture", GetFixture) {
    context.Json(200, R"({"fixture":"ok"})");
}

AGW_POST(2, "/api/v1/fixture/echo", 65536, Echo) {
    const auto &request = context.request;
    std::string_view content_type;
    if (!SingleHeader(request.Headers(), "content-type", content_type))
        content_type = "application/octet-stream";
    std::string_view mode;
    if (SingleHeader(request.Headers(), "x-fixture-mode", mode) && mode == "auth") {
        std::string_view authorization;
        if (!SingleHeader(request.Headers(), "authorization", authorization) || authorization != "Bearer fixture-token") {
            const Header fields[]{{"WWW-Authenticate", "Bearer"}};
            context.Send(401, fields, "");
            return;
        }
    }
    std::string_view value;
    if (SingleHeader(request.Headers(), "x-fixture-header", value)) {
        const Header fields[]{{"content-type", content_type}, {"x-fixture-echo", value}};
        context.Send(200, fields, request.body);
    } else {
        context.Send(200, content_type, request.body);
    }
}

AGW_POST_STREAM(6, "/api/v1/fixture/upload", 2 * 1024 * 1024, Upload) {
    std::string_view mode;
    if (SingleHeader(context.request.Headers(), "x-fixture-mode", mode) && mode == "reject") {
        if (R_SUCCEEDED(context.AbandonBody())) context.Send(403, "text/plain", "rejected");
        return;
    }
    std::array<std::byte, 16 * 1024> block{};
    std::uint64_t count = 0, sum = 0;
    for (;;) {
        std::size_t size = 0;
        bool end = false;
        const auto rc = context.ReadBody(block, size, end);
        if (rc == WouldBlock) { svcSleepThread(RetryDelayNs); continue; }
        if (R_FAILED(rc)) return;
        if (end) break;
        for (auto b : std::span(block).first(size)) sum += std::to_integer<unsigned>(b);
        count += size;
    }
    char result[80];
    const auto length = std::snprintf(result, sizeof(result), "%llu %llu",
                                      static_cast<unsigned long long>(count),
                                      static_cast<unsigned long long>(sum));
    if (length > 0) context.Send(200, "text/plain", std::string_view(result, length));
}

// Both download endpoints generate the same predictable bytes. The smoke test
// checks the full content as well as the fixed-length and chunked framing.
void SendDownload(HttpContext &context, bool chunked) {
    Result result;
    do {
        const Header headers[]{{"Content-Type", "application/octet-stream"}, {"X-Fixture-Stream", "yes"}};
        result = chunked ? context.BeginStream(200, headers, 0, true)
                         : context.BeginStream(200, "application/octet-stream", StreamLength, false, "fixture.bin");
        if (result == WouldBlock)
            svcSleepThread(RetryDelayNs);
    } while (result == WouldBlock);
    if (R_FAILED(result)) {
        context.Send(500, "text/plain", "stream unavailable");
        return;
    }

    std::array<std::byte, StreamBlockSize> block{};
    for (std::size_t offset = 0; offset < StreamLength;) {
        const auto block_length = std::min(block.size(), StreamLength - offset);
        for (std::size_t i = 0; i < block_length; ++i)
            block[i] = std::byte((offset + i) % 251);

        // WouldBlock means the gateway did not consume the block; retry it.
        do {
            result = context.WriteStream(std::span(block).first(block_length));
            if (result == WouldBlock)
                svcSleepThread(RetryDelayNs);
        } while (result == WouldBlock);

        if (R_FAILED(result)) {
            context.EndStream(true);
            return;
        }
        offset += block_length;
    }
    context.EndStream();
}

AGW_GET(3, "/api/v1/fixture/stream", Download) {
    SendDownload(context, false);
}

AGW_GET(4, "/api/v1/fixture/chunked", DownloadChunked) {
    SendDownload(context, true);
}

void OnWebSocket(WebSocketContext &context) {
    const auto &event = context.event;
    if (event.event == WebSocketEventType::Open) {
        if (R_FAILED(context.Accept()))
            return;

        Result result;
        do {
            result = context.Send(WebSocketOpcode::Text, "fixture ready");
            if (result == WouldBlock)
                svcSleepThread(RetryDelayNs);
        } while (result == WouldBlock);
    } else if (event.event == WebSocketEventType::Message) {
        Result result;
        // Exercise per-channel scheduling in the integration test.
        if (event.opcode == WebSocketOpcode::Text && event.payload.size() == 8 &&
            std::string_view(reinterpret_cast<const char *>(event.payload.data()), event.payload.size()) == "__slow__") {
            do {
                result = context.Send(WebSocketOpcode::Text, "slow-start");
                if (result == WouldBlock) svcSleepThread(RetryDelayNs);
            } while (result == WouldBlock);
            if (R_FAILED(result)) return;
            svcSleepThread(2'000'000'000);
        }
        do {
            result = context.Send(event.opcode, event.payload);
            if (result == WouldBlock)
                svcSleepThread(RetryDelayNs);
        } while (result == WouldBlock);
    }
}

// WebSocket events are handled separately from HTTP requests.
AGW_WEBSOCKET(5, "/api/v1/fixture/ws", WebSocketRoute);
constexpr auto Routes = MakeRouteRegistry(GetFixture_route, Echo_route, Download_route,
                                          DownloadChunked_route, WebSocketRoute, Upload_route);

// The runtime owns the worker buffers, so keep it in static storage.
auto fixture_runtime = MakeRuntime(Routes, OnWebSocket);
} // namespace

int main() {
    return R_FAILED(fixture_runtime.Run()) ? 1 : 0;
}
