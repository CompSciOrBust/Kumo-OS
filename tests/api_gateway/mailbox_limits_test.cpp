#include "../../sysmodules/api_gateway/source/dispatch/controller.hpp"
#include "../../sysmodules/api_gateway/source/limits.hpp"
#include <agw/limits.hpp>
#include <array>
#include <cassert>

using namespace agw;
using namespace agw::dispatch;

int main() {
    Initialize(nullptr, nullptr, 10);
    SetServing(true);
    routing::Route first{1, Method::Get, routing::Kind::Http, "/api/v1/first", 0};
    routing::Route second{1, Method::Get, routing::Kind::Http, "/api/v1/second", 0};
    auto a = Register(1, 101, std::span(&first, 1));
    auto b = Register(2, 102, std::span(&second, 1));
    assert(a.result == Result::Ok && b.result == Result::Ok);
    auto first_target = Lookup(first.path, first.method, first.kind);
    auto second_target = Lookup(second.path, second.method, second.kind);
    static std::array<std::byte, ResponseLimit> response{};
    static std::array<std::byte, 74 * 1024> wire{};
    Request request{.deadline = 1000,
                    .route = first_target,
                    .method = Method::Get,
                    .kind = routing::Kind::Http,
                    .path = first.path,
                    .response = response};

    // One controller can own up to 64 slots. Another controller can still
    // use the remaining global capacity.
    for (std::size_t i = 0; i < MaxRequestsPerController; ++i) {
        request.sequence = i + 1;
        assert(Submit(i, request) == Admission::Accepted);
    }
    request.sequence = 100;
    assert(Submit(MaxRequestsPerController, request) == Admission::Full);
    request.route = second_target;
    request.path = second.path;
    assert(Submit(MaxRequestsPerController, request) == Admission::Accepted);

    // Moving 32 of the first controller's queued requests into claims does
    // not bypass its overall limit. A 33rd claim must wait.
    for (std::size_t i = 0; i < MaxClaimsPerController; ++i)
        assert(Claim(1, 101, a.generation, 1, wire, false).result == Result::Ok);
    assert(Claim(1, 101, a.generation, 1, wire, false).result == Result::WouldBlock);
    request.route = first_target;
    request.path = first.path;
    request.sequence = 101;
    assert(Submit(MaxRequestsPerController + 1, request) == Admission::Full);

    // A completed response still owns its connection slot until detached.
    const std::array<std::byte, 12> response_200{std::byte{200}};
    assert(Complete(1, 101, a.generation, 1, 2, response_200) == Result::Ok);
    assert(Claim(1, 101, a.generation, 2, wire, false).result == Result::Ok);
    assert(Submit(MaxRequestsPerController + 1, request) == Admission::Full);
    Detach(0, 1);
    assert(Submit(MaxRequestsPerController + 1, request) == Admission::Accepted);

    // Expiry does not immediately free a claimed worker's credit: cancellation
    // stays observable and the controller must acknowledge it or disconnect.
    assert(Poll(1, 2, 1000).failure == Failure::Timeout);
    Detach(1, 2);
    assert(Claim(1, 101, a.generation, 1000, wire, false).result == Result::WouldBlock);
    bool cancelled = false;
    assert(CheckClaim(1, 101, a.generation, 2, 1000, cancelled) == Result::Ok && cancelled);
    assert(Complete(1, 101, a.generation, 2, 1000, {}) == Result::StaleRequest);
    Withdraw(1);
    Withdraw(2);
}
