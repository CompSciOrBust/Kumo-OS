#include "../../sysmodules/api_gateway/source/dispatch/controller.hpp"
#include <array>
#include <cassert>
using namespace agw;
using namespace agw::dispatch;
int main() {
    Initialize(nullptr, nullptr, 10);
    SetServing(true);
    routing::Route route{1, routing::Method::Post, routing::Kind::Http, "/api/v1/upload", 1000000, true};
    assert(routing::valid_route(route));
    auto invalid = route;
    invalid.max_body = 0;
    assert(!routing::valid_route(invalid));
    invalid = route;
    invalid.method = routing::Method::Get;
    assert(!routing::valid_route(invalid));
    invalid = route;
    invalid.streaming = false;
    assert(!routing::valid_route(invalid));
    auto reg = Register(1, 42, std::span(&route, 1));
    assert(reg.result == Result::Ok);
    auto match = Lookup(route.path, route.method, route.kind);
    assert(match.streaming && match.max_body == 1000000);
    static std::array<std::byte, ResponseLimit> response{};
    static std::array<std::byte, 74 * 1024> wire{};
    Request req{.sequence=1, .deadline=100, .route=match, .method=route.method,
                .kind=route.kind, .path=route.path, .response=response};
    assert(Submit(0, req) == Admission::Accepted);
    assert(Claim(1, 42, reg.generation, 1, wire, false).result == Result::Ok);
    assert(wire[38] == std::byte{1});
    std::array<std::byte, 3> data{std::byte{1}, std::byte{2}, std::byte{3}};
    std::array<std::byte, 8> out{};
    bool end = false;
    assert(ReadInput(1, 42, reg.generation, 1, 2, out, end).result == Result::WouldBlock);
    assert(PushInput(0, 1, data, false, 2));
    assert(PushInput(0, 1, data, false, 2));
    assert(InputCapacity(0, 1) == InputState::Full);
    assert(!PushInput(0, 1, data, false, 2));
    assert(ReadInput(1, 99, reg.generation, 1, 3, out, end).result == Result::NotRegistered);
    assert(ReadInput(1, 42, reg.generation, 1, 3, std::span(out).first(1), end).result == Result::InvalidArgument);
    auto first = ReadInput(1, 42, reg.generation, 1, 3, out, end);
    assert(first.result == Result::Ok && first.bytes == 3 && !end && out[2] == std::byte{3});
    assert(PushInput(0, 1, data, true, 4));
    assert(ReadInput(1, 42, reg.generation, 1, 5, out, end).bytes == 3);
    assert(ReadInput(1, 42, reg.generation, 1, 5, out, end).bytes == 3);
    auto last = ReadInput(1, 42, reg.generation, 1, 5, out, end);
    assert(last.result == Result::Ok && last.bytes == 0 && end);
    std::array<std::byte, 12> completion{}; completion[0] = std::byte{200};
    assert(Complete(1, 42, reg.generation, 1, 5, completion) == Result::Ok);
    Detach(0, 1);
    req.sequence = 2;
    assert(Submit(0, req) == Admission::Accepted);
    assert(Claim(1, 42, reg.generation, 2, wire, false).result == Result::Ok);
    assert(Complete(1, 42, reg.generation, 2, 3, completion) == Result::InvalidArgument);
    assert(AbandonInput(1, 42, reg.generation, 2, 3) == Result::Ok);
    assert(InputCapacity(0, 2) == InputState::Abandoned);
    assert(Complete(1, 42, reg.generation, 2, 4, completion) == Result::Ok);
    assert(!CancelInput(0, 2)); // accepted response wins the race
    Detach(0, 2);
    req.sequence = 3;
    assert(Submit(0, req) == Admission::Accepted);
    assert(Claim(1, 42, reg.generation, 2, wire, false).result == Result::Ok);
    assert(PushInput(0, 3, data, false, 3));
    CancelInput(0, 3);
    assert(ReadInput(1, 42, reg.generation, 3, 4, out, end).result == Result::StaleRequest);
    Detach(0, 3);
    assert(Complete(1, 42, reg.generation, 3, 4, completion) == Result::StaleRequest);
    req.sequence = 4;
    assert(Submit(0, req) == Admission::Accepted);
    req.sequence = 5;
    assert(Submit(1, req) == Admission::Accepted);
    req.sequence = 6;
    assert(Submit(2, req) == Admission::Full); // two per controller
    Detach(0, 4);
    assert(Submit(2, req) == Admission::Accepted);
    Detach(1, 5);
    Detach(2, 6);
}
