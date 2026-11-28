#include "websocket.hpp"

#include <algorithm>

namespace agw::websocket {
namespace {

unsigned Byte(std::byte value) { return std::to_integer<unsigned>(value); }

}

bool ValidUtf8(std::span<const std::byte> bytes) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto lead = Byte(bytes[offset++]);
        if (lead < 0x80) continue;
        unsigned count;
        unsigned lower = 0x80;
        unsigned upper = 0xbf;
        if (lead >= 0xc2 && lead <= 0xdf) {
            count = 1;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            count = 2;
            if (lead == 0xe0) lower = 0xa0;
            if (lead == 0xed) upper = 0x9f;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            count = 3;
            if (lead == 0xf0) lower = 0x90;
            if (lead == 0xf4) upper = 0x8f;
        } else {
            return false;
        }
        if (count > bytes.size() - offset) return false;
        const auto next = Byte(bytes[offset++]);
        if (next < lower || next > upper) return false;
        while (--count) {
            const auto continuation = Byte(bytes[offset++]);
            if (continuation < 0x80 || continuation > 0xbf) return false;
        }
    }
    return true;
}

bool ValidCloseCode(std::uint16_t code) {
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) ||
           (code >= 3000 && code <= 4999);
}

std::size_t EncodeHeader(std::uint8_t opcode, std::size_t size, std::span<std::byte> output) {
    const std::size_t header = size < 126 ? 2 : 4;
    if (size > MessageLimit || output.size() < header) return 0;
    if ((opcode & 0xf0) || (opcode >= 8 && size > 125)) return 0;
    output[0] = std::byte(0x80 | opcode);
    output[1] = std::byte(header == 2 ? size : 126);
    if (header == 4) {
        output[2] = std::byte(size >> 8);
        output[3] = std::byte(size & 0xff);
    }
    return header;
}

void Decoder::Reset() {
    head_size_ = 0;
    head_needed_ = 2;
    frame_size_ = 0;
    frame_offset_ = 0;
    message_size_ = 0;
    fragments_ = 0;
    opcode_ = 0;
    message_opcode_ = 0;
    fin_ = false;
}

std::uint16_t Decoder::StartFrame() {
    const auto first = Byte(head_[0]);
    const auto second = Byte(head_[1]);
    fin_ = (first & 0x80) != 0;
    opcode_ = first & 0x0f;
    if ((first & 0x70) || !(second & 0x80) || (opcode_ > 2 && (opcode_ < 8 || opcode_ > 10))) return 1002;

    const auto marker = second & 0x7f;
    std::uint64_t size = marker;
    if (marker >= 126) {
        size = 0;
        const auto length_bytes = marker == 126 ? 2 : 8;
        for (int i = 0; i < length_bytes; ++i) size = (size << 8) | Byte(head_[2 + i]);
        if ((marker == 126 && size < 126) || (marker == 127 && (size < 65536 || (size >> 63)))) return 1002;
    }
    if (opcode_ >= 8) {
        if (!fin_ || marker > 125 || (opcode_ == 8 && size == 1)) return 1002;
    } else {
        if ((opcode_ == 0) != (message_opcode_ != 0)) return 1002;
        if (opcode_ != 0) {
            message_opcode_ = opcode_;
            message_size_ = 0;
            fragments_ = 0;
        }
        if (++fragments_ > 256 || size > MessageLimit - message_size_) return 1009;
    }
    frame_size_ = static_cast<std::size_t>(size);
    frame_offset_ = 0;
    return 0;
}

DecodeResult Decoder::FinishFrame() {
    head_size_ = 0;
    head_needed_ = 2;
    if (opcode_ >= 8) {
        const auto bytes = std::span(control_).first(frame_size_);
        if (opcode_ == 9) return {Event::Ping, opcode_, 0, bytes};
        if (opcode_ == 10) return {Event::Pong, opcode_, 0, bytes};
        if (bytes.empty()) return {Event::Close, opcode_, 1005, bytes};
        const auto code = static_cast<std::uint16_t>((Byte(bytes[0]) << 8) | Byte(bytes[1]));
        if (!ValidCloseCode(code)) return {Event::Error, 0, 1002};
        if (!ValidUtf8(bytes.subspan(2))) return {Event::Error, 0, 1007};
        return {Event::Close, opcode_, code, bytes};
    }

    message_size_ += frame_size_;
    if (!fin_) return {Event::Fragment};
    const auto mode = message_opcode_;
    message_opcode_ = 0;
    const auto bytes = std::span(message_).first(message_size_);
    if (mode == 1 && !ValidUtf8(bytes)) return {Event::Error, 0, 1007};
    return {Event::Message, mode, 0, bytes};
}

DecodeResult Decoder::Feed(std::span<const std::byte> input, std::size_t& consumed) {
    consumed = 0;
    while (head_size_ < head_needed_ && consumed < input.size()) {
        head_[head_size_++] = input[consumed++];
        if (head_size_ == 2) {
            if (!(Byte(head_[1]) & 0x80)) return {Event::Error, 0, 1002};
            const auto marker = Byte(head_[1]) & 0x7f;
            head_needed_ = marker < 126 ? 6 : (marker == 126 ? 8 : 14);
        }
        if (head_size_ == head_needed_) {
            if (const auto error = StartFrame()) return {Event::Error, 0, error};
        }
    }
    if (head_size_ < head_needed_) return {};
    const auto count = std::min(frame_size_ - frame_offset_, input.size() - consumed);
    const auto mask = std::span(head_).subspan(head_needed_ - 4, 4);
    auto* output = opcode_ >= 8 ? control_.data() : message_.data() + message_size_;
    for (std::size_t i = 0; i < count; ++i) {
        const auto offset = frame_offset_ + i;
        output[offset] = input[consumed + i] ^ mask[offset % 4];
    }
    consumed += count;
    frame_offset_ += count;
    return frame_offset_ == frame_size_ ? FinishFrame() : DecodeResult{};
}

}
