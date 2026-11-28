#pragma once

#include "socket.hpp"
#include "../dispatch/mailbox.hpp"
#include "../http/http.hpp"
#include "../websocket/websocket.hpp"

#include <array>

namespace agw::net {

using dispatch::Sequence;
using dispatch::Slot;
using dispatch::Tick;

constexpr Tick NoDeadline = 0;
constexpr std::size_t IoBudget = 16 * 1024;
Tick After(Tick now, unsigned seconds);

struct WebSocket {
    websocket::Decoder decoder;
    bool in_use{};
    Tick last_frame{}, partial_deadline{}, pong_deadline{}, write_deadline{}, close_deadline{};
    std::uint64_t ping_sequence{};
    std::array<std::byte, 8> ping{};
    std::array<std::byte, 125> pong{}, close{};
    std::size_t pong_size{}, close_size{};
    bool send_ping{}, send_pong{}, closing{}, sent_close{}, received_close{};
    std::uint16_t peer_code{1006}, local_code{1005};
    std::uint8_t outgoing_opcode{};
    std::size_t outgoing_offset{}, outgoing_end{};
    bool queued_message{};
    short write_interest{}, read_interest{};

    void Reset(Tick now);
};

class Connection {
public:
    bool Start(Slot slot, int fd, const http::Listener& listener, tls::Context* tls,
               Sequence sequence, std::uint64_t nonce, Tick now);
    bool Active() const { return phase_ != Phase::Inactive; }
    bool Handshaking() const { return phase_ == Phase::Handshake; }
    bool Secure() const { return transport_.Secure(); }
    int Fd() const { return transport_.Fd(); }
    bool Pollable() const { return interest_ != 0 || !parked_ || phase_ == Phase::WebSocket; }
    short Interest() const;
    bool Immediate() const;
    void Step(Tick now, short ready, std::span<WebSocket> web_sockets);
    void Drain(Tick now);
    void Shutdown();

private:
    enum class Phase { Inactive, Handshake, Input, Waiting, Header, Body, Stream, WebSocket, Close, Discard };
    enum class ResponseMode { Buffered, Stream, Upgrade };

    void ReadRequest(Tick now, short ready, std::span<WebSocket> web_sockets);
    bool Preflight(Tick now);
    void Submit(Tick now, std::span<WebSocket> web_sockets);
    void ReadReply(Tick now);
    void PrepareReply(Tick now, const http::Response& response, ResponseMode mode);
    void Error(Tick now, unsigned status, const char* code, bool retry = false, std::string_view allow = {});
    void ParserError(Tick now, http::ParseResult result);
    void SendHeader(Tick now, short ready);
    void SendBody(Tick now, short ready);
    void SendStream(Tick now, short ready);
    void FinishOutput(Tick now, short ready);
    void HandleWebSocket(Tick now, short ready);
    void ReadWebSocket(Tick now, short ready);
    void QueueWebSocketOutput(Tick now);
    void WriteWebSocket(Tick now, short ready);
    void CloseWebSocket(Tick now, std::uint16_t code, std::span<const std::byte> reason = {});
    bool Write(std::span<const std::byte> bytes, std::size_t& progress);
    void StartClose(Tick now);

    Phase phase_{Phase::Inactive};
    ResponseMode mode_{ResponseMode::Buffered};
    Transport transport_;
    http::Parser parser_;
    http::Listener listener_{};
    routing::Target target_;
    routing::Registry::Match match_;
    routing::Kind kind_{};
    routing::Method method_{};
    Slot slot_{};
    Sequence sequence_{};
    Tick started_{};
    Tick deadline_{}, initial_deadline_{}, stream_write_deadline_{};
    std::uint64_t received_{}, sent_{};
    unsigned status_{};
    std::array<std::byte, 16> request_id_{};
    std::array<char, 33> request_id_text_{};
    std::array<char, 29> websocket_accept_{};
    std::array<std::byte, IoBudget> input_{};
    std::array<char, 9216> header_{};
    std::array<http::Header, sdk::MaxHeaders> request_headers_{};
    std::array<std::byte, dispatch::ResponseLimit> response_{};
    std::size_t input_offset_{}, input_size_{}, header_size_{}, progress_{}, body_size_{}, discard_left_{};
    short interest_{};
    bool submitted_{}, parked_{}, stream_committed_{}, stream_chunked_{}, stream_final_{}, completed_{};
    bool input_stream_{}, input_blocked_{};
    WebSocket* websocket_{};
};

}
