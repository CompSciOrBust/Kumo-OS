#include <agw/client.hpp>
#include <algorithm>
#include <cstring>
namespace agw::sdk {
namespace {
void put16(std::byte *p, std::uint16_t n) {
    p[0] = std::byte(n);
    p[1] = std::byte(n >> 8);
}
void put32(std::byte *p, std::uint32_t n) {
    for (int i = 0; i < 4; i++)
        p[i] = std::byte(n >> (8 * i));
}
void put64(std::byte *p, std::uint64_t n) {
    for (int i = 0; i < 8; i++)
        p[i] = std::byte(n >> (8 * i));
}
std::uint16_t get16(const std::byte *p) {
    return std::to_integer<unsigned>(p[0]) | (std::to_integer<unsigned>(p[1]) << 8);
}
std::uint32_t get32(const std::byte *p) {
    std::uint32_t n = 0;
    for (int i = 3; i >= 0; i--)
        n = (n << 8) | std::to_integer<unsigned>(p[i]);
    return n;
}
std::uint64_t get64(const std::byte *p) {
    std::uint64_t n = 0;
    for (int i = 7; i >= 0; i--)
        n = (n << 8) | std::to_integer<unsigned>(p[i]);
    return n;
}
struct Pair {
    std::uint64_t generation, sequence;
};
struct Decision {
    std::uint64_t generation, sequence;
    std::uint32_t value, reserved;
};
struct WsSend {
    std::uint64_t generation, sequence;
    std::uint8_t opcode, reserved[3];
    std::uint32_t size;
};
struct WsClose {
    std::uint64_t generation, sequence;
    std::uint16_t code, size;
    std::uint32_t reserved;
};
} // namespace
Result Client::Connect() {
    Close();
    return smGetService(&service_, "agw:ctl");
}
void Client::Close() {
    if (eventActive(&event_))
        eventClose(&event_);
    if (serviceIsActive(&service_))
        serviceClose(&service_);
    generation_ = 0;
}
Result Client::Register(std::span<const Route> routes) {
    if (routes.empty() || routes.size() > MaxRoutesPerController)
        return InvalidArgument;
    std::array<std::byte, MaxRoutesPerController * 144> data{};
    for (std::size_t i = 0; i < routes.size(); i++) {
        auto &r = routes[i];
        if (r.path.empty() || r.path.size() > 128)
            return InvalidArgument;
        auto *p = data.data() + i * 144;
        put32(p, r.id);
        p[4] = std::byte(static_cast<std::uint8_t>(r.method));
        p[5] = std::byte(r.path.size());
        p[6] = std::byte(static_cast<std::uint8_t>(r.kind));
        p[7] = std::byte(r.streaming ? 1 : 0);
        std::memcpy(p + 8, r.path.data(), r.path.size());
        put64(p + 136, r.max_body);
    }
    struct Input {
        std::uint16_t major, minor, count, reserved;
    } in{1, 0, static_cast<std::uint16_t>(routes.size()), 0};
    Handle h = INVALID_HANDLE;
    auto rc =
        serviceDispatchInOut(&service_, 1, in, generation_,
                             .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                             .buffers = {{data.data(), routes.size() * 144}}, .in_send_pid = true,
                             .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &h);
    if (R_SUCCEEDED(rc))
        eventLoadRemote(&event_, h, false);
    return rc;
}
Result Client::Unregister() {
    auto rc = serviceDispatchIn(&service_, 5, generation_, .in_send_pid = true);
    if (R_SUCCEEDED(rc)) {
        generation_ = 0;
        if (eventActive(&event_))
            eventClose(&event_);
    }
    return rc;
}
Result Client::Wait(std::uint64_t timeout) { return eventWait(&event_, timeout); }
Result Client::GetProtocol(std::uint16_t &major, std::uint16_t &minor) {
    std::uint32_t version = 0;
    auto rc = serviceDispatchOut(&service_, 0, version, .in_send_pid = true);
    if (R_SUCCEEDED(rc)) {
        major = version & 0xffff;
        minor = version >> 16;
    }
    return rc;
}
Result Client::Claim(std::span<std::byte> buffer, Request &r) {
    std::uint32_t size = 0;
    auto rc =
        serviceDispatchInOut(&service_, 2, generation_, size,
                             .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                             .buffers = {{buffer.data(), buffer.size()}}, .in_send_pid = true);
    if (R_FAILED(rc))
        return rc;
    if (size > buffer.size())
        return InvalidArgument;
    return DecodeRequest(buffer.first(size), r);
}
Result Client::AbandonBody(std::uint64_t seq) {
    Pair in{generation_, seq};
    return serviceDispatchIn(&service_, 14, in, .in_send_pid = true);
}
Result Client::ReadBody(std::uint64_t seq, std::span<std::byte> buffer, std::size_t &size, bool &end) {
    if (buffer.empty()) return InvalidArgument;
    Pair in{generation_, seq};
    struct { std::uint32_t size, end; } out{};
    auto rc = serviceDispatchInOut(&service_, 13, in, out,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
        .buffers = {{buffer.data(), buffer.size()}}, .in_send_pid = true);
    if (R_SUCCEEDED(rc)) {
        if (out.size > buffer.size() || out.end > 1 || (out.end && out.size)) return InvalidArgument;
        size = out.size; end = out.end != 0;
    }
    return rc;
}
Result Client::DecodeRequest(std::span<const std::byte> buffer, Request &r) {
    const auto size = buffer.size();
    if (size < 52)
        return InvalidArgument;
    const auto *p = buffer.data();
    auto path = get16(p + 40), query = get16(p + 42), count = get16(p + 44), hb = get16(p + 46);
    auto body = get32(p + 48);
    if (std::uint64_t(52) + path + query + hb + body != size)
        return InvalidArgument;
    r.sequence = get64(p);
    r.deadline = get64(p + 8);
    std::copy_n(p + 16, 16, r.request_id.begin());
    r.route_id = get32(p + 32);
    r.method = static_cast<Method>(std::to_integer<std::uint8_t>(p[36]));
    r.transport = std::to_integer<unsigned>(p[37]);
    if (std::to_integer<unsigned>(p[38]) > 1 || p[39] != std::byte{}) return InvalidArgument;
    r.streaming_body = p[38] != std::byte{};
    std::size_t pos = 52;
    auto text = [&](std::size_t n) {
        std::string_view s(reinterpret_cast<const char *>(p + pos), n);
        pos += n;
        return s;
    };
    r.path = text(path);
    r.query = text(query);
    r.header_count = count;
    if (!DecodeHeaders(buffer.subspan(pos, hb), count, r.headers)) return InvalidArgument;
    pos += hb;
    r.body = {p + pos, body};
    return 0;
}
Result Client::ClaimWebSocket(std::span<std::byte> buffer, WebSocketEvent &event,
                              std::uint64_t excluded_channel) {
    std::uint32_t size = 0;
    Pair in{generation_, excluded_channel};
    auto rc =
        serviceDispatchInOut(&service_, 6, in, size,
                             .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                             .buffers = {{buffer.data(), buffer.size()}}, .in_send_pid = true);
    if (R_FAILED(rc))
        return rc;
    if (size < 16 || size > buffer.size() || get32(buffer.data() + 12) != size - 16)
        return InvalidArgument;
    auto *p = buffer.data();
    event = {get64(p),
             static_cast<WebSocketEventType>(std::to_integer<std::uint8_t>(p[8])),
             static_cast<WebSocketOpcode>(std::to_integer<std::uint8_t>(p[9])),
             get16(p + 10),
             {p + 16, size - 16}};
    return 0;
}
Result Client::Complete(std::uint64_t seq, std::uint16_t status, std::string_view type,
                        std::span<const std::byte> body, std::span<std::byte> scratch) {
    Header h{"Content-Type", type};
    return Complete(seq, status, type.empty() ? std::span<const Header>{} : std::span(&h, 1), body, scratch);
}
Result Client::Complete(std::uint64_t seq, std::uint16_t status, std::span<const Header> headers,
                        std::span<const std::byte> body, std::span<std::byte> scratch) {
    if (scratch.size() < 12 || body.size() > 131072) return InvalidArgument;
    std::size_t size = 0;
    if (!EncodeHeaders(headers, scratch.subspan(12), size) || body.size() > scratch.size() - 12 - size)
        return InvalidArgument;
    put16(scratch.data(), status); put16(scratch.data() + 2, headers.size());
    put16(scratch.data() + 4, size); put16(scratch.data() + 6, 0);
    put32(scratch.data() + 8, body.size());
    if (!body.empty()) std::memcpy(scratch.data() + 12 + size, body.data(), body.size());
    Pair in{generation_, seq};
    return serviceDispatchIn(&service_, 3, in,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
        .buffers = {{scratch.data(), 12 + size + body.size()}}, .in_send_pid = true);
}
Result Client::CheckClaim(std::uint64_t seq, bool &cancelled) {
    Pair in{generation_, seq};
    std::uint32_t state = 0;
    auto rc = serviceDispatchInOut(&service_, 4, in, state, .in_send_pid = true);
    if (R_SUCCEEDED(rc))
        cancelled = state != 0;
    return rc;
}
Result Client::BeginStream(std::uint64_t seq, std::uint16_t status, std::string_view type,
                           std::uint64_t length, bool chunked, std::string_view filename) {
    if (type.empty() || type.size() > 128 || filename.size() > 96 || filename == "." || filename == "..") return InvalidArgument;
    std::array<char, 128> disposition{};
    Header headers[2]{{"Content-Type", type}, {}};
    std::size_t count = 1;
    if (!filename.empty()) {
        for (char c : filename)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return InvalidArgument;
        constexpr std::string_view prefix = "attachment; filename=\"";
        std::memcpy(disposition.data(), prefix.data(), prefix.size());
        std::memcpy(disposition.data() + prefix.size(), filename.data(), filename.size());
        disposition[prefix.size() + filename.size()] = '\"';
        headers[count++] = {"Content-Disposition", {disposition.data(), prefix.size() + filename.size() + 1}};
    }
    return BeginStream(seq, status, std::span(headers).first(count), length, chunked);
}
Result Client::BeginStream(std::uint64_t seq, std::uint16_t status, std::span<const Header> headers,
                           std::uint64_t length, bool chunked) {
    std::array<std::byte, 16 + MaxHeaderBytes> data{};
    std::size_t size = 0;
    if (!EncodeHeaders(headers, std::span(data).subspan(16), size)) return InvalidArgument;
    put64(data.data(), length); put16(data.data() + 8, status); data[10] = std::byte(chunked);
    put16(data.data() + 12, headers.size()); put16(data.data() + 14, size);
    Pair in{generation_, seq};
    return serviceDispatchIn(&service_, 10, in,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
        .buffers = {{data.data(), 16 + size}}, .in_send_pid = true);
}
Result Client::WriteStream(std::uint64_t seq, std::span<const std::byte> block) {
    Pair in{generation_, seq};
    return serviceDispatchIn(&service_, 11, in,
                             .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                             .buffers = {{block.data(), block.size()}}, .in_send_pid = true);
}
Result Client::EndStream(std::uint64_t seq, bool abort) {
    Decision in{generation_, seq, abort ? 1u : 0u, 0};
    return serviceDispatchIn(&service_, 12, in, .in_send_pid = true);
}
Result Client::ResolveWebSocket(std::uint64_t seq, bool accept) {
    Decision in{generation_, seq, accept ? 0u : 1u, 0};
    return serviceDispatchIn(&service_, 7, in, .in_send_pid = true);
}
Result Client::SendWebSocket(std::uint64_t seq, WebSocketOpcode opcode,
                             std::span<const std::byte> bytes) {
    if (bytes.size() > 16384)
        return InvalidArgument;
    WsSend in{generation_, seq, static_cast<std::uint8_t>(opcode), {}, static_cast<std::uint32_t>(bytes.size())};
    if (bytes.empty())
        return serviceDispatchIn(&service_, 8, in, .in_send_pid = true);
    return serviceDispatchIn(&service_, 8, in,
                             .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                             .buffers = {{bytes.data(), bytes.size()}}, .in_send_pid = true);
}
Result Client::CloseWebSocket(std::uint64_t seq, std::uint16_t code, std::string_view reason) {
    if (reason.size() > 123)
        return InvalidArgument;
    WsClose in{generation_, seq, code, static_cast<std::uint16_t>(reason.size()), 0};
    if (reason.empty())
        return serviceDispatchIn(&service_, 9, in, .in_send_pid = true);
    return serviceDispatchIn(&service_, 9, in,
                             .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                             .buffers = {{reason.data(), reason.size()}}, .in_send_pid = true);
}
} // namespace agw::sdk
