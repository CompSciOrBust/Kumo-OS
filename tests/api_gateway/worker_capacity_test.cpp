#include "../../sysmodules/api_gateway/source/dispatch/controller.hpp"
#include "../../sysmodules/api_gateway/source/limits.hpp"
#include <array>
#include <cassert>
using namespace agw;
using namespace agw::dispatch;
int main() {
    Initialize(nullptr, nullptr, 10);
    SetServing(true);
    constexpr std::array<std::string_view, 3> paths{"/api/v1/a", "/api/v1/b", "/api/v1/c"};
    std::array<routing::Registry::Match, 3> matches{};
    for (std::size_t i = 0; i < paths.size(); ++i) {
        routing::Route route{1, Method::Get, routing::Kind::WebSocket, paths[i], 0};
        assert(Register(i + 1, i + 1, std::span(&route, 1)).result == Result::Ok);
        matches[i] = Lookup(paths[i], Method::Get, routing::Kind::WebSocket);
    }
    static std::array<std::byte, ResponseLimit> response{};
    Request r{.deadline = 1000, .method = Method::Get, .kind = routing::Kind::WebSocket,
              .response = response};
    // Slots 0, 16, 32 and 63 are all owned by the same worker. Two sessions
    // use two channels each; a third must not exceed its four-channel quota.
    constexpr std::array<std::size_t, 4> first_worker{0, 16, 32, limits::ConnectionsPerWorker - 1};
    for (std::size_t i = 0; i < first_worker.size(); ++i) {
        r.sequence = i + 1; r.route = matches[i / 2]; r.path = paths[i / 2];
        assert(Submit(first_worker[i], r) == Admission::Accepted);
    }
    r.sequence = 5; r.route = matches[2]; r.path = paths[2];
    assert(Submit(48, r) == Admission::Full);
    // The first and last slots of the second worker are independently usable.
    assert(Submit(limits::ConnectionsPerWorker, r) == Admission::Accepted);
    r.sequence = 6;
    assert(Submit(limits::MaxConnections - 1, r) == Admission::Accepted);
    r.sequence = 7;
    assert(Submit(limits::MaxConnections, r) == Admission::Unavailable);
    for (std::size_t i = 1; i <= paths.size(); ++i) Withdraw(i);
}
