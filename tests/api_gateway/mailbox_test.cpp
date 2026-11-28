#include "../../sysmodules/api_gateway/source/dispatch/controller.hpp"
#include <array>
#include <cassert>
using namespace agw;
using namespace agw::dispatch;
static void put16(std::byte *p, unsigned x) {
    p[0] = std::byte(x);
    p[1] = std::byte(x >> 8);
}
static void put64(std::byte *p, std::uint64_t x) {
    for (int i = 0; i < 8; i++)
        p[i] = std::byte(x >> (i * 8));
}
int main() {
    Initialize(nullptr, nullptr, 10);
    SetServing(true);
    routing::Route route{1, routing::Method::Post, routing::Kind::Http, "/api/v1/data", 65536};
    auto registration = Register(1, 42, std::span(&route, 1));
    assert(registration.result == Result::Ok);
    auto match = Lookup("/api/v1/data", routing::Method::Post, routing::Kind::Http);
    static std::array<std::byte, ResponseLimit> response{};
    static std::array<std::byte, 74 * 1024> wire{};
    Request request{.sequence = 1,
                    .deadline = 100,
                    .route = match,
                    .method = routing::Method::Post,
                    .kind = routing::Kind::Http,
                    .path = "/api/v1/data",
                    .response = response};
    assert(Submit(0, request) == Admission::Accepted);
    assert(Claim(1, 42, registration.generation, 1, wire, false).result == Result::Ok);
    std::array<std::byte, 64> descriptor{};
    put64(descriptor.data(), 4);
    put16(descriptor.data() + 8, 200);
    put16(descriptor.data() + 12, 1);
    agw::sdk::Header h{"content-type", "text/plain"};
    std::size_t header_bytes = 0;
    assert(agw::sdk::EncodeHeaders(std::span(&h, 1), std::span(descriptor).subspan(16), header_bytes));
    put16(descriptor.data() + 14, header_bytes);
    assert(BeginStream(1, 42, registration.generation, 1, 2, {descriptor.data(), 16 + header_bytes}) ==
           Result::Ok);
    std::array<std::byte, 4> block{};
    assert(WriteStream(1, 42, registration.generation, 1, 3, block) == Result::Ok);
    std::array<std::byte, StreamBlockLimit> scratch{};
    assert(ReadStreamBlock(0, 1, 4, scratch).state == BlockState::Wait);
    assert(EndStream(1, 42, registration.generation, 1, 5, false) == Result::Ok);
    assert(ReadStreamBlock(0, 1, 5, scratch).state == BlockState::Data);
    ConsumeStreamBlock(0, 1, 5);
    assert(ReadStreamBlock(0, 1, 5, scratch).state == BlockState::End);
    Detach(0, 1);
    request.sequence = 2;
    request.deadline = 20;
    assert(Submit(0, request) == Admission::Accepted);
    assert(Claim(1, 42, registration.generation, 6, wire, false).result == Result::Ok);
    assert(Poll(0, 2, 20).failure == Failure::Timeout);
    Detach(0, 2);
    bool cancelled = false;
    assert(CheckClaim(1, 42, registration.generation, 2, 21, cancelled) == Result::Ok && cancelled);
    assert(Complete(1, 42, registration.generation, 2, 21, {}) == Result::StaleRequest);
    assert(CheckClaim(1, 42, registration.generation, 2, 21, cancelled) == Result::StaleRequest);
    request.sequence = 3;
    request.deadline = 100;
    assert(Submit(0, request) == Admission::Accepted);
    assert(Claim(1, 42, registration.generation, 22, wire, false).result == Result::Ok);
    assert(BeginStream(1, 42, registration.generation, 3, 23, {descriptor.data(), 16 + header_bytes}) ==
           Result::Ok);
    assert(EndStream(1, 42, registration.generation, 3, 24, false) == Result::InvalidArgument);
    assert(EndStream(1, 42, registration.generation, 3, 25, true) == Result::StaleRequest);
    assert(CheckClaim(1, 42, registration.generation, 3, 25, cancelled) == Result::Ok && cancelled);
    Detach(0, 3);
    assert(CheckClaim(1, 42, registration.generation, 3, 25, cancelled) == Result::StaleRequest);
    request.sequence = 4;
    request.deadline = 30;
    assert(Submit(0, request) == Admission::Accepted);
    assert(Claim(1, 42, registration.generation, 26, wire, false).result == Result::Ok);
    assert(Poll(0, 4, 30).failure == Failure::Timeout);
    assert(EndStream(1, 42, registration.generation, 4, 31, true) == Result::InvalidArgument);
    assert(CheckClaim(1, 42, registration.generation, 4, 31, cancelled) == Result::Ok && cancelled);
    Detach(0, 4);
    assert(Complete(1, 42, registration.generation, 4, 31, {}) == Result::StaleRequest);
    request.sequence = 5;
    request.deadline = 100;
    assert(Submit(0, request) == Admission::Accepted);
    assert(Claim(1, 42, registration.generation, 32, wire, false).result == Result::Ok);
    std::array<std::byte, 12> empty_response{};
    put16(empty_response.data(), 200);
    assert(Complete(1, 42, registration.generation, 5, 33, empty_response) == Result::Ok);
    Withdraw(1);
    assert(Poll(0, 5, 34).state == ReplyState::Buffered);
    Detach(0, 5);
    routing::Route ws{2, routing::Method::Get, routing::Kind::WebSocket, "/api/v1/ws", 0};
    auto second = Register(2, 43, std::span(&ws, 1));
    assert(second.result == Result::Ok);
    request.sequence = 6;
    request.kind = routing::Kind::WebSocket;
    request.method = routing::Method::Get;
    request.route = Lookup("/api/v1/ws", request.method, request.kind);
    request.path = "/api/v1/ws";
    assert(Submit(0, request) == Admission::Accepted);
    assert(Claim(2, 43, second.generation, 35, wire, true).result == Result::Ok);
    assert(ResolveWebSocket(2, 43, second.generation, 6, 36, true) == Result::Ok);
    Withdraw(2);
    assert(Poll(0, 6, 37).failure == Failure::Unavailable);
    Detach(0, 6);

    // Closing after a lost claimed message must discard later queued messages,
    // while retaining the terminal Closed event for the controller.
    auto third = Register(3, 44, std::span(&ws, 1));
    assert(third.result == Result::Ok);
    request.sequence = 7;
    request.route = Lookup("/api/v1/ws", request.method, request.kind);
    assert(Submit(0, request) == Admission::Accepted);
    assert(Claim(3, 44, third.generation, 38, wire, true).result == Result::Ok);
    assert(ResolveWebSocket(3, 44, third.generation, 7, 39, true) == Result::Ok);
    assert(OpenWebSocket(0, 7));
    const std::array<std::byte, 1> payload{std::byte{'x'}};
    assert(PushWebSocket(0, 7, 2, payload) == Incoming::Accepted);
    assert(PushWebSocket(0, 7, 2, payload) == Incoming::Accepted);
    assert(Claim(3, 44, third.generation, 40, wire, true).result == Result::Ok);
    assert(wire[8] == std::byte{2});
    assert(CloseWebSocket(3, 44, third.generation, 7, 1011, {}) == Result::Ok);
    assert(Claim(3, 44, third.generation, 41, wire, true).result == Result::WouldBlock);
    auto close = ReadWebSocket(0, 7, wire);
    assert(close.state == WebSocketOutput::State::Close && close.close_code == 1011);
    Detach(0, 7, 1011);
    assert(Claim(3, 44, third.generation, 42, wire, true).result == Result::Ok);
    assert(wire[8] == std::byte{3});
    Withdraw(3);
}
