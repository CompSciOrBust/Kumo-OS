#include "../../sysmodules/api_gateway/source/dispatch/controller.hpp"
#include <array>
#include <cassert>
using namespace agw;
using namespace agw::dispatch;
int main() {
    Initialize(nullptr, nullptr, 100); SetServing(true);
    routing::Route route{1, Method::Get, routing::Kind::WebSocket, "/api/v1/ws", 0};
    auto reg = Register(1, 2, std::span(&route, 1)); assert(reg.result == Result::Ok);
    static std::array<std::byte, ResponseLimit> response1{}, response2{};
    static std::array<std::byte, 17 * 1024> wire{};
    Request req{.sequence=1, .deadline=1000, .route=Lookup("/api/v1/ws", Method::Get, routing::Kind::WebSocket),
                .method=Method::Get, .kind=routing::Kind::WebSocket, .path="/api/v1/ws", .response=response1};
    assert(Submit(0, req) == Admission::Accepted);
    req.sequence=2; req.response=response2;
    assert(Submit(1, req) == Admission::Accepted);
    // An excluded opening channel does not prevent another open from being claimed.
    assert(Claim(1, 2, reg.generation, 1, wire, true, 1).result == Result::Ok);
    assert(wire[0] == std::byte{2} && wire[8] == std::byte{1});
    assert(Claim(1, 2, reg.generation, 1, wire, true, 1).result == Result::WouldBlock);
    assert(Claim(1, 2, reg.generation, 1, wire, true).result == Result::Ok);
    assert(wire[0] == std::byte{1});
    assert(ResolveWebSocket(1, 2, reg.generation, 1, 2, true) == Result::Ok);
    assert(ResolveWebSocket(1, 2, reg.generation, 2, 2, true) == Result::Ok);
    assert(OpenWebSocket(0, 1) && OpenWebSocket(1, 2));
    const std::array<std::byte, 1> a{std::byte{'a'}}, b{std::byte{'b'}};
    assert(PushWebSocket(0, 1, 2, a) == Incoming::Accepted);
    assert(PushWebSocket(1, 2, 2, b) == Incoming::Accepted);
    assert(Claim(1, 2, reg.generation, 3, wire, true, 1).result == Result::Ok);
    assert(wire[0] == std::byte{2} && wire[16] == std::byte{'b'});
    assert(Claim(1, 2, reg.generation, 3, wire, true, 1).result == Result::WouldBlock);
    assert(Claim(1, 2, reg.generation, 3, wire, true).result == Result::Ok);
    assert(wire[0] == std::byte{1} && wire[16] == std::byte{'a'});
    Detach(0, 1, 1000); Detach(1, 2, 1000);
    assert(Claim(1, 2, reg.generation, 4, wire, true, 1).result == Result::Ok);
    assert(wire[0] == std::byte{2} && wire[8] == std::byte{3});
    assert(Claim(1, 2, reg.generation, 4, wire, true, 1).result == Result::WouldBlock);
    assert(Claim(1, 2, reg.generation, 4, wire, true).result == Result::Ok);
    assert(wire[0] == std::byte{1} && wire[8] == std::byte{3});
    Withdraw(1);
}
