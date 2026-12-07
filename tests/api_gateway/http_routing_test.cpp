#include "../../sysmodules/api_gateway/source/http/http.hpp"
#include "../../sysmodules/api_gateway/source/routing/routing.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <string>
using namespace agw;
static http::ParseResult feed(http::Parser &p, std::string_view s) {
    std::size_t used;
    return p.feed(std::as_bytes(std::span(s)), used);
}
int main() {
    http::Parser p;
    std::string h =
        "POST /api/v1/x HTTP/1.1\r\nHost: example.com\r\nTransfer-Encoding: chunked\r\n\r\n";
    for (std::size_t i = 0; i < h.size(); i++)
        assert(feed(p, {&h[i], 1}) ==
               (i + 1 == h.size() ? http::ParseResult::Headers : http::ParseResult::NeedMore));
    assert(p.begin_body(4) == http::ParseResult::NeedMore);
    std::string body = "4;foo=bar\r\ntest\r\n0\r\n\r\n";
    for (std::size_t i = 0; i < body.size(); i++)
        assert(feed(p, {&body[i], 1}) ==
               (i + 1 == body.size() ? http::ParseResult::Complete : http::ParseResult::NeedMore));
    assert(p.request().body.size() == 4);
    // Streaming accepts bodies larger than the buffered ceiling and respects
    // output backpressure without consuming body bytes prematurely.
    p.reset();
    assert(feed(p, "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 70000\r\n\r\n") ==
           http::ParseResult::Headers);
    assert(p.begin_stream(70000) == http::ParseResult::NeedMore);
    std::string large(70000, 'x');
    std::array<std::byte, 257> block{};
    std::size_t offset = 0, total = 0;
    while (offset < large.size()) {
        std::size_t used{}, written{};
        auto r = p.feed_stream(std::as_bytes(std::span(large)).subspan(offset), used, block, written);
        assert(used == written && written <= block.size());
        offset += used; total += written;
        assert(r == (offset == large.size() ? http::ParseResult::Complete : http::ParseResult::NeedMore));
    }
    assert(total == 70000 && p.request().body.empty());
    p.reset();
    assert(feed(p, h) == http::ParseResult::Headers);
    assert(p.begin_stream(4) == http::ParseResult::NeedMore);
    std::size_t used{}, written{};
    auto bytes = std::as_bytes(std::span(body));
    assert(p.feed_stream(bytes, used, {}, written) == http::ParseResult::NeedMore);
    assert(used == 11 && written == 0); // chunk header only
    auto result = p.feed_stream(bytes.subspan(used), offset, block, written);
    assert(result == http::ParseResult::Complete && written == 4 && offset == bytes.size() - used);
    p.reset();
    assert(feed(p, "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 70001\r\n\r\n") ==
           http::ParseResult::Headers);
    assert(p.begin_stream(70000) == http::ParseResult::BodyTooLarge);
    p.reset();
    assert(feed(p, h) == http::ParseResult::Headers);
    assert(p.begin_stream(3) == http::ParseResult::NeedMore);
    assert(p.feed_stream(bytes, used, block, written) == http::ParseResult::BodyTooLarge);
    p.reset();
    assert(feed(p, "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\n") ==
           http::ParseResult::Headers);
    assert(p.begin_stream(2) == http::ParseResult::NeedMore);
    assert(p.feed_stream(std::as_bytes(std::span("a", 1)), used, block, written) ==
           http::ParseResult::NeedMore);
    assert(p.eof() == http::ParseResult::BadRequest);
    p.reset();
    assert(
        feed(p, "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\n") ==
        http::ParseResult::BadRequest);
    p.reset();
    assert(feed(p, "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip, chunked\r\n\r\n") ==
           http::ParseResult::Unsupported);
    p.reset();
    assert(feed(p, "GET / BAD\r\nHost: x\r\n\r\n") == http::ParseResult::BadRequest);
    p.reset();
    assert(feed(p, "GET / HTTP/1.0\r\nHost: x\r\n\r\n") == http::ParseResult::VersionUnsupported);
    assert(http::valid_media_type("application/json; charset=utf-8"));
    assert(!http::valid_media_type("application/"));
    http::Listener l{"https", "example.com", 443};
    assert(http::authority_matches("EXAMPLE.com", l));
    assert(http::origin_matches("https://example.com", "EXAMPLE.com", l));
    assert(!http::origin_matches("http://example.com", "example.com", l));

    const http::Listener wildcard{"https", "*", 8443};
    assert(http::authority_matches("example.com:8443", wildcard));
    assert(http::authority_matches("api.example.com:8443", wildcard));
    assert(!http::authority_matches("*:8443", wildcard));
    assert(!http::authority_matches("example.com", wildcard));
    assert(http::origin_matches("https://example.com:8443", "EXAMPLE.com:8443", wildcard));
    assert(!http::origin_matches("https://api.example.com:8443", "example.com:8443", wildcard));
    assert(!http::origin_matches("https://example.com", "example.com:8443", wildcard));
    assert(!http::valid_host("127.00.0.1"));
    routing::Target t;
    assert(routing::parse_target("/api/v1/x?a=%20", t));
    assert(!routing::parse_target("/api/v1/%78", t));
    routing::Route unknown{10, routing::Method::Unknown, routing::Kind::Http, "/api/v1/test", 0};
    assert(!routing::valid_route(unknown));
    routing::Route flexible{11, routing::Method::Get, routing::Kind::Http, "/api/v2/items", 0};
    assert(routing::valid_route(flexible));
    flexible.path = "/api/items";
    assert(routing::valid_route(flexible));
    flexible.path = "/api/{version}";
    assert(routing::valid_route(flexible));
    flexible.path = "/api";
    assert(!routing::valid_route(flexible));
    flexible.path = "/other/items";
    assert(!routing::valid_route(flexible));
    unknown.method = static_cast<routing::Method>(255);
    assert(!routing::valid_route(unknown));
    // Registration is atomic at the per-controller and global boundaries.
    std::array<std::string, agw::MaxRoutesTotal + 1> paths;
    std::array<routing::Route, agw::MaxRoutesTotal + 1> many_routes{};
    for (std::size_t i = 0; i < many_routes.size(); ++i) {
        paths[i] = "/api/v1/item" + std::to_string(i);
        many_routes[i] = {static_cast<std::uint32_t>(i + 1), routing::Method::Get,
                          routing::Kind::Http, paths[i], 0};
    }
    routing::Registry capacity_registry;
    auto batch = std::span(many_routes);
    assert(capacity_registry.add(1, 1, batch.first(agw::MaxRoutesPerController + 1)) ==
           routing::Registry::AddResult::Invalid);
    assert(capacity_registry.match(paths[0], routing::Method::Get, routing::Kind::Http).result ==
           routing::Registry::Match::Result::NotFound);
    assert(capacity_registry.add(1, 1, batch.first(agw::MaxRoutesPerController)) ==
           routing::Registry::AddResult::Ok);
    assert(capacity_registry.match(paths[agw::MaxRoutesPerController - 1], routing::Method::Get,
                                   routing::Kind::Http).id == agw::MaxRoutesPerController);
    for (std::size_t offset = agw::MaxRoutesPerController; offset < agw::MaxRoutesTotal;) {
        const auto remaining = agw::MaxRoutesTotal - offset;
        const auto count = std::min(remaining, agw::MaxRoutesPerController);
        assert(capacity_registry.add(offset + 1, offset + 1, batch.subspan(offset, count)) ==
               routing::Registry::AddResult::Ok);
        offset += count;
    }
    assert(capacity_registry.add(3, 3, batch.last(1)) == routing::Registry::AddResult::Full);
    assert(capacity_registry.match(paths.back(), routing::Method::Get, routing::Kind::Http).result ==
           routing::Registry::Match::Result::NotFound);
    capacity_registry.remove(1);
    assert(capacity_registry.add(3, 3, batch.last(1)) == routing::Registry::AddResult::Ok);
    routing::Registry registry;
    routing::Route routes[] = {
        {1, routing::Method::Get, routing::Kind::Http, "/api/v1/devices/current", 0},
        {2, routing::Method::Delete, routing::Kind::Http, "/api/v1/devices/{id}", 0}};
    assert(registry.add(1, 1, routes) == routing::Registry::AddResult::Ok);
    routing::Route fallback{4, routing::Method::Get, routing::Kind::Http, "/", 0};
    assert(registry.add(2, 2, std::span(&fallback, 1)) == routing::Registry::AddResult::Ok);
    assert(registry.add(3, 3, std::span(&fallback, 1)) == routing::Registry::AddResult::Conflict);
    assert(registry.match("/", routing::Method::Get, routing::Kind::Http).id == 4);
    assert(registry.match("/api/missing", routing::Method::Get, routing::Kind::Http).id == 4);
    assert(registry.match("/image.png", routing::Method::Get, routing::Kind::Http).id == 4);
    assert(registry.match("/api/v1/devices/current", routing::Method::Get, routing::Kind::Http).id == 1);
    assert(registry.match("/image.png", routing::Method::Post, routing::Kind::Http).result ==
           routing::Registry::Match::Result::NotFound);
    auto m =
        registry.match("/api/v1/devices/current", routing::Method::Delete, routing::Kind::Http);
    assert(m.result == routing::Registry::Match::Result::MethodNotAllowed);
    assert(std::string_view(m.allow.data(), m.allow_size) == "GET");
    routing::Route conflict{3, routing::Method::Post, routing::Kind::Http, "/api/v1/devices/{name}",
                            1};
    assert(registry.add(3, 3, std::span(&conflict, 1)) == routing::Registry::AddResult::Conflict);
    registry.remove(2);
    assert(registry.match("/", routing::Method::Get, routing::Kind::Http).result ==
           routing::Registry::Match::Result::NotFound);
    char output[1024];
    http::Response response{.status = 503, .request_id = "abc", .length = 0, .retry_after = true};
    auto n = http::serialize_headers(response, output);
    assert(n && std::string_view(output, n).find("Retry-After: 1\r\n") != std::string_view::npos);
    response.status = 426;
    response.advertise_websocket_version = true;
    n = http::serialize_headers(response, output);
    assert(std::string_view(output, n).find("Upgrade: websocket\r\n") != std::string_view::npos);
    response.status = 204;
    response.length = 1;
    assert(!http::serialize_headers(response, output));
}
