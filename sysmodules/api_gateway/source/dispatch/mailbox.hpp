#pragma once

#include "../routing/routing.hpp"
#include <agw/headers.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace agw::dispatch {

using Tick = std::uint64_t;
using Sequence = std::uint64_t;
using Slot = std::size_t; // Stable until Detach; worker ranges are defined in limits.hpp.

constexpr std::size_t ResponseLimit = 128 * 1024;
constexpr std::size_t StreamBlockLimit = 32 * 1024;

using Notify = void (*)(void* context, std::uint64_t session, bool signalled);

void Initialize(Notify notify, void* context, Tick stream_timeout);
void SetServing(bool serving);
bool IsServing();

routing::Registry::Match Lookup(std::string_view path, routing::Method method, routing::Kind kind);

struct Request {
    Sequence sequence;
    Tick deadline;
    std::array<std::byte, 16> request_id;
    routing::Registry::Match route;
    routing::Method method;
    routing::Kind kind;
    bool secure;
    std::string_view path;
    std::string_view query;
    std::span<const sdk::Header> headers;
    std::span<const std::byte> body;
    std::span<std::byte> response;
};

enum class Admission { Accepted, Unavailable, Full };

// Request storage is retained in the worker until Detach. The worker must
// leave those views unchanged during dispatch, including buffered body bytes.
Admission Submit(Slot slot, const Request& request);

enum class ReplyState { Pending, Buffered, Stream, UpgradeAccepted, Failed };
enum class Failure { None, Unavailable, Timeout, InvalidResponse, Rejected };

struct Reply {
    ReplyState state{ReplyState::Pending};
    Failure failure{};
    unsigned status{};
    std::uint64_t length{};
    std::array<std::byte, sdk::MaxHeaderBytes> headers{};
    std::size_t header_count{}, header_bytes{};
    bool chunked{};
};

// Poll advances dispatch expiration. Buffered reply bytes reside in the
// Request::response storage and stay valid until Detach.
Reply Poll(Slot slot, Sequence sequence, Tick now);

// Request stream blocks are copied into gateway-owned bounded storage.
enum class InputState { Ready, Full, Abandoned, Gone };
InputState InputCapacity(Slot slot, Sequence sequence);
// False means a controller response already won the terminal-state race.
bool CancelInput(Slot slot, Sequence sequence);
bool PushInput(Slot slot, Sequence sequence, std::span<const std::byte> bytes, bool end, Tick now);

enum class BlockState { Wait, Data, End, Aborted };
struct Block { BlockState state{}; std::size_t size{}; };

// A Data result copies the front block into the worker's buffer but retains
// its queue slot until ConsumeStreamBlock. The worker holds the copied bytes
// over partial writes.
Block ReadStreamBlock(Slot slot, Sequence sequence, Tick now, std::span<std::byte> destination);
void ConsumeStreamBlock(Slot slot, Sequence sequence, Tick now);
bool CommitStreamHeaders(Slot slot, Sequence sequence, Tick now);

bool OpenWebSocket(Slot slot, Sequence sequence);
enum class Incoming { Accepted, Full, Closed };
Incoming PushWebSocket(Slot slot, Sequence sequence, std::uint8_t opcode, std::span<const std::byte> bytes);
struct WebSocketOutput {
    enum class State { Wait, Message, Close } state{};
    std::uint8_t opcode{};
    std::uint16_t close_code{};
    std::size_t size{};
};
WebSocketOutput ReadWebSocket(Slot slot, Sequence sequence, std::span<std::byte> destination);
void ConsumeWebSocket(Slot slot, Sequence sequence);

void Detach(Slot slot, Sequence sequence, std::uint16_t websocket_result = 1006);

}
