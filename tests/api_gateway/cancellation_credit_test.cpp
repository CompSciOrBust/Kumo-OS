#include "../../sysmodules/api_gateway/source/dispatch/controller.hpp"
#include <array>
#include <cassert>
using namespace agw;
using namespace agw::dispatch;

static void put16(std::byte *p, unsigned n) { p[0] = std::byte(n); p[1] = std::byte(n >> 8); }
static void put64(std::byte *p, std::uint64_t n) { for (int i = 0; i < 8; ++i) p[i] = std::byte(n >> (8 * i)); }

int main() {
    Initialize(nullptr, nullptr, 100);
    SetServing(true);
    routing::Route route{1, Method::Get, routing::Kind::Http, "/api/v1/cancel", 0};
    auto reg = Register(1, 2, std::span(&route, 1));
    assert(reg.result == Result::Ok);
    auto match = Lookup(route.path, route.method, route.kind);
    static std::array<std::array<std::byte, ResponseLimit>, MaxClaimsPerController + 1> responses{};
    static std::array<std::byte, 74 * 1024> wire{};
    Request req{.deadline=500, .route=match, .method=Method::Get, .kind=routing::Kind::Http, .path=route.path};
    auto fill = [&](std::uint64_t base, Tick first_deadline) {
        for (std::size_t i = 0; i <= MaxClaimsPerController; ++i) {
            req.sequence = base + i; req.deadline = i == 0 ? first_deadline : 500;
            req.response = responses[i];
            assert(Submit(i, req) == Admission::Accepted);
        }
        for (std::size_t i = 0; i < MaxClaimsPerController; ++i)
            assert(Claim(1, 2, reg.generation, 1, wire, false).result == Result::Ok);
        assert(Claim(1, 2, reg.generation, 1, wire, false).result == Result::WouldBlock);
    };
    auto clear = [&](std::uint64_t base) {
        for (std::size_t i = 0; i <= MaxClaimsPerController; ++i) Detach(i, base + i);
        Withdraw(1);
    };

    // A timed-out buffered claim retains its credit until Complete acknowledges it.
    fill(1, 20);
    bool cancelled = false;
    assert(CheckClaim(1, 2, reg.generation, 1, 20, cancelled) == Result::Ok && cancelled);
    Detach(0, 1);
    assert(Claim(1, 2, reg.generation, 21, wire, false).result == Result::WouldBlock);
    assert(Complete(1, 2, reg.generation, 1, 21, {}) == Result::StaleRequest);
    assert(CheckClaim(1, 2, reg.generation, 1, 21, cancelled) == Result::StaleRequest);
    assert(Complete(1, 2, reg.generation, 1, 21, {}) == Result::StaleRequest);
    assert(Claim(1, 2, reg.generation, 21, wire, false).result == Result::Ok);
    assert(Claim(1, 2, reg.generation, 21, wire, false).result == Result::WouldBlock);
    clear(1);

    // Starting a stream after cancellation acknowledges the buffered claim.
    // The SDK treats this stale result as finished and sends no later Complete.
    reg = Register(1, 2, std::span(&route, 1)); assert(reg.result == Result::Ok);
    req.route = Lookup(route.path, route.method, route.kind);
    fill(400, 20);
    Detach(0, 400);
    assert(Claim(1, 2, reg.generation, 21, wire, false).result == Result::WouldBlock);
    assert(BeginStream(1, 2, reg.generation, 400, 21, {}) == Result::StaleRequest);
    assert(CheckClaim(1, 2, reg.generation, 400, 21, cancelled) == Result::StaleRequest);
    assert(BeginStream(1, 2, reg.generation, 400, 21, {}) == Result::StaleRequest);
    assert(Claim(1, 2, reg.generation, 21, wire, false).result == Result::Ok);
    assert(Claim(1, 2, reg.generation, 21, wire, false).result == Result::WouldBlock);
    clear(400);

    // The same acknowledgement works when BeginStream itself observes expiry,
    // before the network side detaches the request slot.
    reg = Register(1, 2, std::span(&route, 1)); assert(reg.result == Result::Ok);
    req.route = Lookup(route.path, route.method, route.kind);
    fill(500, 20);
    assert(BeginStream(1, 2, reg.generation, 500, 20, {}) == Result::StaleRequest);
    assert(Claim(1, 2, reg.generation, 21, wire, false).result == Result::Ok);
    clear(500);

    // An expired stream is acknowledged by EndStream, not by a failed write.
    reg = Register(1, 2, std::span(&route, 1)); assert(reg.result == Result::Ok);
    req.route = Lookup(route.path, route.method, route.kind);
    fill(100, 20);
    std::array<std::byte, 128> descriptor{};
    put64(descriptor.data(), 4); put16(descriptor.data() + 8, 200);
    sdk::Header type{"content-type", "text/plain"}; std::size_t size = 0;
    assert(sdk::EncodeHeaders(std::span(&type, 1), std::span(descriptor).subspan(16), size));
    put16(descriptor.data() + 12, 1); put16(descriptor.data() + 14, size);
    assert(BeginStream(1, 2, reg.generation, 100, 2, std::span(descriptor).first(16 + size)) == Result::Ok);
    // Stream producer expiry, rather than the original dispatch deadline, cancels it.
    assert(Poll(0, 100, 102).failure == Failure::Timeout);
    Detach(0, 100);
    std::array<std::byte, 1> block{};
    assert(WriteStream(1, 2, reg.generation, 100, 103, block) == Result::StaleRequest);
    assert(Claim(1, 2, reg.generation, 103, wire, false).result == Result::WouldBlock);
    assert(EndStream(1, 2, reg.generation, 100, 103, true) == Result::StaleRequest);
    assert(CheckClaim(1, 2, reg.generation, 100, 103, cancelled) == Result::StaleRequest);
    assert(EndStream(1, 2, reg.generation, 100, 103, true) == Result::StaleRequest);
    assert(Claim(1, 2, reg.generation, 103, wire, false).result == Result::Ok);
    assert(Claim(1, 2, reg.generation, 103, wire, false).result == Result::WouldBlock);
    clear(100);

    // Withdrawing a session releases retained claims; the old generation
    // cannot acknowledge work or consume credits from its replacement.
    reg = Register(1, 2, std::span(&route, 1)); assert(reg.result == Result::Ok);
    req.route = Lookup(route.path, route.method, route.kind);
    fill(200, 20);
    assert(CheckClaim(1, 2, reg.generation, 200, 20, cancelled) == Result::Ok && cancelled);
    auto old_generation = reg.generation;
    Withdraw(1);
    assert(Complete(1, 2, old_generation, 200, 21, {}) == Result::NotRegistered);
    for (std::size_t i = 0; i <= MaxClaimsPerController; ++i) Detach(i, 200 + i);
    reg = Register(1, 2, std::span(&route, 1));
    assert(reg.result == Result::Ok && reg.generation != old_generation);
    assert(Complete(1, 2, old_generation, 200, 21, {}) == Result::NotRegistered);
    req.route = Lookup(route.path, route.method, route.kind);
    fill(300, 500);
    clear(300);
}
