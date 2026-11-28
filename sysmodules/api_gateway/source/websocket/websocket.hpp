#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace agw::websocket {

constexpr std::size_t MessageLimit = 16 * 1024;

bool AcceptKey(std::string_view client_key, std::array<char, 29>& accept);
bool ValidUtf8(std::span<const std::byte> bytes);
bool ValidCloseCode(std::uint16_t code);
std::size_t EncodeHeader(std::uint8_t opcode, std::size_t size, std::span<std::byte> output);

enum class Event { NeedMore, Fragment, Message, Ping, Pong, Close, Error };

struct DecodeResult {
    Event event{Event::NeedMore};
    std::uint8_t opcode{};
    std::uint16_t close_code{};
    std::span<const std::byte> payload{};
};

// Payload views stay valid until the next Feed or Reset on this decoder.
class Decoder {
public:
    DecodeResult Feed(std::span<const std::byte> input, std::size_t& consumed);
    bool InFrame() const { return head_size_ != 0; }
    bool Fragmented() const { return message_opcode_ != 0; }
    void Reset();

private:
    std::uint16_t StartFrame();
    DecodeResult FinishFrame();

    std::array<std::byte, 14> head_{};
    std::array<std::byte, 125> control_{};
    std::array<std::byte, MessageLimit> message_{};
    std::size_t head_size_{};
    std::size_t head_needed_{2};
    std::size_t frame_size_{};
    std::size_t frame_offset_{};
    std::size_t message_size_{};
    std::uint16_t fragments_{};
    std::uint8_t opcode_{};
    std::uint8_t message_opcode_{};
    bool fin_{};
};

}
