#include "connection.hpp"

#include <algorithm>
#include <cstring>

namespace agw::net {
namespace {

using websocket::Event;

short InterestFor(State state) {
    if (state == State::Read) return POLLIN;
    if (state == State::Write) return POLLOUT;
    return 0;
}

bool Ready(short flags, short interest) {
    return interest && (flags & (interest | POLLHUP));
}

}

void WebSocket::Reset(Tick now) {
    decoder.Reset();
    in_use = true;
    last_frame = now;
    partial_deadline = pong_deadline = write_deadline = close_deadline = 0;
    ping_sequence = 0;
    pong_size = close_size = 0;
    send_ping = send_pong = closing = sent_close = received_close = false;
    peer_code = 1006;
    local_code = 1005;
    outgoing_opcode = 0;
    outgoing_offset = outgoing_end = 0;
    queued_message = false;
    write_interest = 0;
    read_interest = POLLIN;
}

void Connection::HandleWebSocket(Tick now, short ready) {
    auto& ws = *websocket_;
    if ((ws.close_deadline && now >= ws.close_deadline) ||
        (ws.write_deadline && now >= ws.write_deadline)) {
        Shutdown();
        return;
    }
    if (ws.partial_deadline && now >= ws.partial_deadline) {
        ws.read_interest = 0;
        CloseWebSocket(now, 1002);
    }
    if (ws.pong_deadline && now >= ws.pong_deadline) CloseWebSocket(now, 1001);
    if (!ws.closing && !ws.send_ping && !ws.pong_deadline &&
        ws.outgoing_opcode != 9 && now >= After(ws.last_frame, 30)) {
        ++ws.ping_sequence;
        std::memcpy(ws.ping.data(), &ws.ping_sequence, ws.ping.size());
        ws.send_ping = true;
    }
    if (!transport_.PendingWrite()) ReadWebSocket(now, ready);
    if (phase_ != Phase::WebSocket) return;
    QueueWebSocketOutput(now);
    if (phase_ != Phase::WebSocket) return;
    if (!Secure() || ws.read_interest != POLLOUT || transport_.PendingWrite())
        WriteWebSocket(now, ready);
    if (phase_ == Phase::WebSocket && ws.sent_close && ws.received_close) StartClose(now);
}

void Connection::ReadWebSocket(Tick now, short ready) {
    auto& ws = *websocket_;
    if (!ws.read_interest || ws.received_close) return;
    if (input_offset_ == input_size_) {
        if (!Ready(ready, ws.read_interest) && !transport_.BufferedInput()) return;
        const auto result = transport_.Read(input_);
        if (result.state != State::Ok) {
            ws.read_interest = InterestFor(result.state);
            if (ws.read_interest == 0) Shutdown();
            return;
        }
        ws.read_interest = POLLIN;
        input_offset_ = 0;
        input_size_ = result.bytes;
        received_ += result.bytes;
    }

    for (unsigned count = 0; count < 64 && input_offset_ < input_size_; ++count) {
        const auto input = std::span(input_).subspan(input_offset_, input_size_ - input_offset_);
        std::size_t used{};
        const auto event = ws.decoder.Feed(input, used);
        input_offset_ += used;
        const bool pending = ws.decoder.InFrame() || ws.decoder.Fragmented();
        if (!pending) ws.partial_deadline = 0;
        else if (!ws.partial_deadline) ws.partial_deadline = After(now, 5);
        if (event.event != Event::NeedMore) ws.last_frame = now;

        switch (event.event) {
        case Event::Error:
            ws.read_interest = 0;
            CloseWebSocket(now, event.close_code);
            return;
        case Event::Close:
            ws.received_close = true;
            ws.peer_code = event.close_code;
            ws.read_interest = 0;
            CloseWebSocket(now, event.close_code,
                           event.payload.empty() ? event.payload : event.payload.subspan(2));
            return;
        case Event::Message:
            if (!ws.closing) {
                const auto outcome = dispatch::PushWebSocket(slot_, sequence_, event.opcode, event.payload);
                if (outcome == dispatch::Incoming::Full) CloseWebSocket(now, 1013);
                else if (outcome == dispatch::Incoming::Closed) CloseWebSocket(now, 1011);
            }
            break;
        case Event::Ping:
            if (!ws.closing) {
                std::copy(event.payload.begin(), event.payload.end(), ws.pong.begin());
                ws.pong_size = event.payload.size();
                ws.send_pong = true;
            }
            break;
        case Event::Pong:
            if (ws.pong_deadline && std::ranges::equal(event.payload, ws.ping)) ws.pong_deadline = 0;
            break;
        case Event::Fragment: break;
        case Event::NeedMore: return;
        }
    }
}

void Connection::QueueWebSocketOutput(Tick now) {
    auto& ws = *websocket_;
    if (ws.outgoing_end != ws.outgoing_offset || ws.sent_close) return;
    constexpr std::size_t header_reserve = 4;
    auto destination = std::span(response_).subspan(header_reserve, websocket::MessageLimit);
    std::uint8_t opcode{};
    std::span<const std::byte> payload;
    ws.queued_message = false;

    if (!ws.closing && !ws.send_pong && !ws.send_ping) {
        const auto output = dispatch::ReadWebSocket(slot_, sequence_, destination);
        if (output.state == dispatch::WebSocketOutput::State::Message) {
            opcode = output.opcode;
            payload = destination.first(output.size);
            ws.queued_message = true;
        } else if (output.state == dispatch::WebSocketOutput::State::Close) {
            CloseWebSocket(now, output.close_code, destination.first(output.size));
        }
    }
    if (ws.closing) {
        opcode = 8;
        payload = std::span(ws.close).first(ws.close_size);
    } else if (ws.send_pong) {
        opcode = 10;
        payload = std::span(ws.pong).first(ws.pong_size);
        ws.send_pong = false;
    } else if (ws.send_ping) {
        opcode = 9;
        payload = ws.ping;
        ws.send_ping = false;
    }
    if (opcode == 0) return;

    std::array<std::byte, header_reserve> header;
    const auto size = websocket::EncodeHeader(opcode, payload.size(), header);
    if (size == 0) {
        Shutdown();
        return;
    }
    if (!ws.queued_message) std::copy(payload.begin(), payload.end(), destination.begin());
    std::copy_n(header.begin(), size, response_.begin() + header_reserve - size);
    ws.outgoing_offset = header_reserve - size;
    ws.outgoing_end = header_reserve + payload.size();
    ws.outgoing_opcode = opcode;
    ws.write_interest = POLLOUT;
    ws.write_deadline = After(now, 3);
}

void Connection::WriteWebSocket(Tick now, short ready) {
    auto& ws = *websocket_;
    if (ws.outgoing_offset == ws.outgoing_end || !Ready(ready, ws.write_interest)) return;
    const auto bytes = std::span(response_).first(ws.outgoing_end);
    const auto remaining = bytes.subspan(ws.outgoing_offset);
    const auto result = transport_.Write(remaining.first(std::min(remaining.size(), IoBudget)));
    if (result.state != State::Ok) {
        ws.write_interest = InterestFor(result.state);
        if (ws.write_interest == 0) Shutdown();
        return;
    }
    ws.outgoing_offset += result.bytes;
    sent_ += result.bytes;
    if (ws.outgoing_offset != ws.outgoing_end) return;

    if (ws.queued_message) dispatch::ConsumeWebSocket(slot_, sequence_);
    if (ws.outgoing_opcode == 9) ws.pong_deadline = After(now, 10);
    if (ws.outgoing_opcode == 8) ws.sent_close = true;
    ws.outgoing_opcode = 0;
    ws.write_interest = 0;
    ws.write_deadline = 0;
}

void Connection::CloseWebSocket(Tick now, std::uint16_t code, std::span<const std::byte> reason) {
    auto& ws = *websocket_;
    if (ws.closing) return;
    ws.closing = true;
    ws.local_code = code;
    ws.close_deadline = After(now, 2);
    ws.close_size = 0;
    if (code == 1005) return;
    ws.close[0] = std::byte(code >> 8);
    ws.close[1] = std::byte(code & 0xff);
    const auto size = std::min(reason.size(), ws.close.size() - 2);
    std::copy_n(reason.begin(), size, ws.close.begin() + 2);
    ws.close_size = size + 2;
}

}
