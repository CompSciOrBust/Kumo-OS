#pragma once

#include <agw/headers.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace agw::http {
constexpr std::size_t HeaderLimit = 8192, BodyLimit = 65536, TargetLimit = 1024;
using Header = sdk::Header;
enum class ParseResult {
    NeedMore,
    Headers,
    Complete,
    BadRequest,
    TargetTooLong,
    HeadersTooLarge,
    BodyTooLarge,
    Unsupported,
    VersionUnsupported
};
enum class Framing { None, Length, Chunked };
struct Request {
    std::string_view method, target;
    std::array<Header, 32> headers{};
    std::size_t header_count{};
    Framing framing{};
    std::uint64_t content_length{};
    std::span<const std::byte> body{};
    std::string_view header(std::string_view name) const;
    std::size_t header_count_named(std::string_view name) const;
};
// feed() consumes only bytes belonging to this request. At Headers, call
// begin_body() after routing, then feed the remaining input. Views remain valid
// until this parser is reset or destroyed. EOF is signalled with eof().
class Parser {
  public:
    void reset();
    ParseResult feed(std::span<const std::byte> input, std::size_t &consumed);
    ParseResult begin_body(std::size_t limit);
    // Streaming emits decoded bytes into caller-owned storage and may stop
    // before consuming input when that storage is full.
    ParseResult begin_stream(std::uint64_t limit);
    ParseResult feed_stream(std::span<const std::byte> input, std::size_t &consumed,
                            std::span<std::byte> output, std::size_t &written);
    ParseResult eof() const;
    const Request &request() const { return request_; }

  private:
    ParseResult parse_headers();
    ParseResult feed_impl(std::span<const std::byte>, std::size_t &, std::span<std::byte>, std::size_t &);
    ParseResult begin(std::uint64_t limit, bool streaming);
    ParseResult fail(ParseResult r) {
        state_ = State::Failed;
        return result_ = r;
    }
    enum class State {
        Headers,
        AwaitBody,
        Length,
        ChunkLine,
        ChunkData,
        ChunkCr,
        ChunkLf,
        TrailerCr,
        TrailerLf,
        Done,
        Failed
    };
    State state_{State::Headers};
    ParseResult result_{ParseResult::NeedMore};
    std::array<char, HeaderLimit> headers_{};
    std::size_t header_size_{};
    std::array<std::byte, BodyLimit> body_{};
    std::uint64_t body_size_{}, body_limit_{};
    bool streaming_{};
    std::array<char, HeaderLimit> line_{};
    std::size_t line_size_{}, framing_bytes_{}, chunks_{};
    std::uint64_t remaining_{};
    Request request_{};
};
struct Listener {
    std::string_view scheme, host;
    std::uint16_t port;
};
bool valid_host(std::string_view host);
bool valid_media_type(std::string_view value);
bool authority_matches(std::string_view authority, const Listener &listener);
bool origin_matches(std::string_view origin, std::string_view request_authority, const Listener &listener);
std::string_view reason_phrase(unsigned status);
// Caller owns output and must retain it during partial writes. Returns zero on
// invalid metadata or insufficient capacity. body bytes are sent separately.
struct Response {
    unsigned status;
    std::string_view request_id;
    std::string_view content_type, allow, date, filename;
    std::uint64_t length;
    bool head{}, chunked{}, retry_after{}, advertise_websocket_version{};
    std::span<const Header> headers{};
};
std::size_t serialize_headers(const Response &, std::span<char> out);
std::size_t chunk_prefix(std::size_t length, std::span<char> out);
constexpr std::string_view ChunkSuffix = "\r\n", FinalChunk = "0\r\n\r\n";
} // namespace agw::http
