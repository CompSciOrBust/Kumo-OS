#include "../../sysmodules/api_gateway/source/dispatch/controller.hpp"
#include "../../sysmodules/api_gateway/source/http/http.hpp"
#include <agw/headers.hpp>
#include <array>
#include <cassert>
#include <cstring>
using namespace agw;
using namespace agw::dispatch;
using namespace agw::sdk;
static void put16(std::byte *p, unsigned n) { p[0] = std::byte(n); p[1] = std::byte(n >> 8); }
int main() {
    Header fields[]{{"Authorization", "Bearer abc"}, {"x-test", "one"}, {"X-Test", "two"}, {"empty", ""}};
    std::array<std::byte, MaxHeaderBytes> wire{};
    std::size_t n = 0;
    assert(EncodeHeaders(fields, wire, n, true));
    std::array<Header, MaxHeaders> parsed{};
    assert(DecodeHeaders(std::span(wire).first(n), 4, parsed));
    assert(parsed[0].name == "authorization" && parsed[0].value == "Bearer abc");
    std::string_view value;
    assert(SingleHeader(std::span(parsed).first(4), "EMPTY", value) && value.empty());
    assert(!SingleHeader(std::span(parsed).first(4), "x-test", value));
    assert(!DecodeHeaders(std::span(wire).first(n - 1), 4, parsed));
    Header injection{"x-test", "ok\r\nInjected: yes"};
    assert(!EncodeHeaders(std::span(&injection, 1), wire, n));
    Header too_large{"x", std::string_view(reinterpret_cast<const char *>(wire.data()), MaxHeaderBytes)};
    assert(!EncodeHeaders(std::span(&too_large, 1), wire, n));

    Initialize(nullptr, nullptr, 100); SetServing(true);
    routing::Route route{1, Method::Get, routing::Kind::Http, "/api/v1/test", 0};
    auto reg = Register(1, 2, std::span(&route, 1));
    assert(reg.result == Result::Ok);
    static std::array<std::byte, ResponseLimit> response{};
    static std::array<std::byte, 74 * 1024> request_wire{};
    Request req{.sequence = 1, .deadline = 1000, .route = Lookup(route.path, route.method, route.kind),
                .method = Method::Get, .kind = route.kind, .path = route.path,
                .headers = fields, .response = response};
    assert(Submit(0, req) == Admission::Accepted);
    auto claim = Claim(1, 2, reg.generation, 1, request_wire, false);
    assert(claim.result == Result::Ok);
    assert(std::to_integer<unsigned>(request_wire[44]) == 4);
    auto offset = 52 + route.path.size();
    assert(DecodeHeaders(std::span(request_wire).subspan(offset, claim.bytes - offset), 4, parsed));
    assert(parsed[0].value == "Bearer abc");
    std::array<std::byte, 256> data{};
    Header reply[]{{"WWW-Authenticate", "Bearer"}, {"Set-Cookie", "a=1"}, {"set-cookie", "b=2"}};
    assert(EncodeHeaders(reply, std::span(data).subspan(12), n));
    put16(data.data(), 401); put16(data.data() + 2, 3); put16(data.data() + 4, n);
    assert(Complete(1, 2, reg.generation, 1, 2, std::span(data).first(12 + n)) == Result::Ok);
    auto result = Poll(0, 1, 3);
    assert(result.state == ReplyState::Buffered && result.status == 401);
    assert(DecodeHeaders(std::span(result.headers).first(result.header_bytes), result.header_count, parsed));
    assert(parsed[1].value == "a=1" && parsed[2].value == "b=2");
    Detach(0, 1);
    req.sequence = 2;
    assert(Submit(0, req) == Admission::Accepted);
    assert(Claim(1, 2, reg.generation, 4, request_wire, false).result == Result::Ok);
    Header forbidden{"Content-Length", "0"};
    assert(EncodeHeaders(std::span(&forbidden, 1), std::span(data).subspan(12), n));
    put16(data.data(), 200); put16(data.data() + 2, 1); put16(data.data() + 4, n);
    assert(Complete(1, 2, reg.generation, 2, 5, std::span(data).first(12 + n)) == Result::InvalidArgument);
    assert(Poll(0, 2, 6).failure == Failure::InvalidResponse);
    Detach(0, 2);
    req.sequence = 3;
    assert(Submit(0, req) == Admission::Accepted);
    assert(Claim(1, 2, reg.generation, 7, request_wire, false).result == Result::Ok);
    std::array<std::byte, 256> stream{};
    stream[0] = std::byte{1}; put16(stream.data() + 8, 200);
    Header stream_fields[]{{"content-type", "text/plain"}, {"x-stream", "yes"}};
    assert(EncodeHeaders(stream_fields, std::span(stream).subspan(16), n));
    put16(stream.data() + 12, 2); put16(stream.data() + 14, n);
    assert(BeginStream(1, 2, reg.generation, 3, 8, std::span(stream).first(16 + n)) == Result::Ok);
    result = Poll(0, 3, 9);
    assert(result.state == ReplyState::Stream);
    assert(DecodeHeaders(std::span(result.headers).first(result.header_bytes), result.header_count, parsed));
    assert(parsed[1].name == "x-stream" && parsed[1].value == "yes");
    http::Response meta{200, "id", {}, {}, {}, {}, 1};
    meta.headers = std::span(parsed).first(result.header_count);
    std::array<char, 256> output{};
    auto size = http::serialize_headers(meta, output);
    assert(size && std::string_view(output.data(), size).find("x-stream: yes\r\n") != std::string_view::npos);
    Detach(0, 3);
    req.sequence = 4;
    assert(Submit(0, req) == Admission::Accepted);
    assert(Claim(1, 2, reg.generation, 10, request_wire, false).result == Result::Ok);
    put16(data.data(), 401); put16(data.data() + 2, 0); put16(data.data() + 4, 0);
    assert(Complete(1, 2, reg.generation, 4, 11, std::span(data).first(12)) == Result::InvalidArgument);
    assert(Poll(0, 4, 12).failure == Failure::InvalidResponse);
    Detach(0, 4); Withdraw(1);
}
