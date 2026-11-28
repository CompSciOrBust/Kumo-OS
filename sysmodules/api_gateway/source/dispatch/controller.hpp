#pragma once
#include "mailbox.hpp"
namespace agw::dispatch {
enum class Result : unsigned {
    Ok,
    InvalidArgument,
    UnsupportedVersion,
    PermissionDenied,
    AlreadyRegistered,
    NotRegistered,
    WouldBlock,
    StaleRequest,
    Unavailable,
    RouteConflict
};
struct Registration {
    Result result;
    std::uint64_t generation;
};
Registration Register(std::uint64_t session, std::uint64_t pid,
                      std::span<const routing::Route> routes);
void Withdraw(std::uint64_t session);
Result Unregister(std::uint64_t session, std::uint64_t pid, std::uint64_t generation);
struct ClaimResult {
    Result result;
    std::size_t bytes;
};
ClaimResult Claim(std::uint64_t session, std::uint64_t pid, std::uint64_t generation, Tick now,
                  std::span<std::byte> output, bool websocket, Sequence excluded_channel = 0);
ClaimResult ReadInput(std::uint64_t session, std::uint64_t pid, std::uint64_t generation,
                      Sequence sequence, Tick now, std::span<std::byte> output, bool &end);
Result AbandonInput(std::uint64_t session, std::uint64_t pid, std::uint64_t generation,
                    Sequence sequence, Tick now);
Result Complete(std::uint64_t session, std::uint64_t pid, std::uint64_t generation,
                Sequence sequence, Tick now, std::span<const std::byte> envelope);
Result CheckClaim(std::uint64_t session, std::uint64_t pid, std::uint64_t generation,
                  Sequence sequence, Tick now, bool &cancelled);
Result BeginStream(std::uint64_t session, std::uint64_t pid, std::uint64_t generation,
                   Sequence sequence, Tick now, std::span<const std::byte> envelope);
Result WriteStream(std::uint64_t session, std::uint64_t pid, std::uint64_t generation,
                   Sequence sequence, Tick now, std::span<const std::byte> bytes);
Result EndStream(std::uint64_t session, std::uint64_t pid, std::uint64_t generation,
                 Sequence sequence, Tick now, bool abort);
Result ResolveWebSocket(std::uint64_t session, std::uint64_t pid, std::uint64_t generation,
                        Sequence sequence, Tick now, bool accept);
Result SendWebSocket(std::uint64_t session, std::uint64_t pid, std::uint64_t generation,
                     Sequence sequence, std::uint8_t opcode, std::span<const std::byte> bytes);
Result CloseWebSocket(std::uint64_t session, std::uint64_t pid, std::uint64_t generation,
                      Sequence sequence, std::uint16_t code, std::span<const std::byte> reason);
} // namespace agw::dispatch
