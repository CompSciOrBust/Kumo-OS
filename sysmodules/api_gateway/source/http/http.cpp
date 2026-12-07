#include "http.hpp"
#include <algorithm>
#include <charconv>
#include <limits>

namespace agw::http {
namespace {
bool eq(std::string_view a, std::string_view b) {
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return false;
    }
    return true;
}
bool token(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}
std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.remove_suffix(1);
    return s;
}
bool decimal(std::string_view s, std::uint64_t &n) {
    if (s.empty())
        return false;
    n = 0;
    for (char c : s) {
        if (c < '0' || c > '9' || n > (UINT64_MAX - (c - '0')) / 10)
            return false;
        n = n * 10 + (c - '0');
    }
    return true;
}
bool clean(std::string_view s) {
    for (unsigned char c : s)
        if (c < 32 || c == 127)
            return false;
    return true;
}
} // namespace
std::string_view Request::header(std::string_view n) const {
    for (std::size_t i = 0; i < header_count; i++)
        if (eq(headers[i].name, n))
            return headers[i].value;
    return {};
}
std::size_t Request::header_count_named(std::string_view n) const {
    std::size_t k = 0;
    for (std::size_t i = 0; i < header_count; i++)
        if (eq(headers[i].name, n))
            k++;
    return k;
}
void Parser::reset() {
    state_ = State::Headers;
    result_ = ParseResult::NeedMore;
    header_size_ = body_size_ = body_limit_ = line_size_ = framing_bytes_ = chunks_ = 0;
    remaining_ = 0;
    streaming_ = false;
    request_ = {};
}
ParseResult Parser::parse_headers() {
    std::string_view all(headers_.data(), header_size_);
    auto end = all.find("\r\n");
    if (end == all.npos)
        return fail(ParseResult::BadRequest);
    auto line = all.substr(0, end);
    auto a = line.find(' '), b = a == line.npos ? line.npos : line.find(' ', a + 1);
    if (a == line.npos || b == line.npos || a == 0 || b == a + 1 ||
        line.find(' ', b + 1) != line.npos)
        return fail(ParseResult::BadRequest);
    request_.method = line.substr(0, a);
    request_.target = line.substr(a + 1, b - a - 1);
    for (char c : request_.method)
        if (!token(c))
            return fail(ParseResult::BadRequest);
    if (request_.target.size() > TargetLimit)
        return fail(ParseResult::TargetTooLong);
    auto version = line.substr(b + 1);
    if (version != "HTTP/1.1") {
        bool recognizable = version.size() == 8 && version.substr(0, 5) == "HTTP/" &&
                            version[5] >= '0' && version[5] <= '9' && version[6] == '.' &&
                            version[7] >= '0' && version[7] <= '9';
        return fail(recognizable ? ParseResult::VersionUnsupported : ParseResult::BadRequest);
    }
    std::size_t pos = end + 2;
    while (pos + 2 < header_size_) {
        end = all.find("\r\n", pos);
        if (end == all.npos)
            return fail(ParseResult::BadRequest);
        if (end == pos)
            break;
        if (request_.header_count == 32)
            return fail(ParseResult::HeadersTooLarge);
        line = all.substr(pos, end - pos);
        auto colon = line.find(':');
        if (colon == line.npos || !colon)
            return fail(ParseResult::BadRequest);
        auto n = line.substr(0, colon), v = trim(line.substr(colon + 1));
        for (char c : n)
            if (!token(c))
                return fail(ParseResult::BadRequest);
        for (unsigned char c : v)
            if ((c < 32 && c != '\t') || c == 127)
                return fail(ParseResult::BadRequest);
        request_.headers[request_.header_count++] = {n, v};
        pos = end + 2;
    }
    if (request_.header_count_named("host") != 1 || request_.header("host").empty() ||
        request_.header_count_named("content-length") > 1)
        return fail(ParseResult::BadRequest);
    auto cl = request_.header("content-length");
    bool hascl = request_.header_count_named("content-length") != 0;
    if (hascl && !decimal(cl, request_.content_length))
        return fail(ParseResult::BadRequest);
    if (request_.header_count_named("transfer-encoding")) {
        if (hascl)
            return fail(ParseResult::BadRequest);
        // Multiple fields are a single coding list, but no preceding coding is supported.
        std::size_t count = 0;
        bool last_chunked = false, seen_chunked = false;
        for (std::size_t i = 0; i < request_.header_count; i++)
            if (eq(request_.headers[i].name, "transfer-encoding")) {
                auto s = request_.headers[i].value;
                do {
                    auto comma = s.find(',');
                    auto part = trim(s.substr(0, comma));
                    if (part.empty())
                        return fail(ParseResult::BadRequest);
                    for (char c : part)
                        if (!token(c))
                            return fail(ParseResult::BadRequest);
                    if (seen_chunked)
                        return fail(ParseResult::BadRequest);
                    last_chunked = eq(part, "chunked");
                    seen_chunked |= last_chunked;
                    count++;
                    if (comma == s.npos)
                        break;
                    s.remove_prefix(comma + 1);
                } while (true);
            }
        if (!last_chunked)
            return fail(ParseResult::BadRequest);
        if (count != 1)
            return fail(ParseResult::Unsupported);
        request_.framing = Framing::Chunked;
    } else if (hascl)
        request_.framing = Framing::Length;
    state_ = State::AwaitBody;
    return result_ = ParseResult::Headers;
}
ParseResult Parser::begin_body(std::size_t limit) { return begin(std::min(limit, BodyLimit), false); }
ParseResult Parser::begin_stream(std::uint64_t limit) { return begin(limit, true); }
ParseResult Parser::begin(std::uint64_t limit, bool streaming) {
    if (state_ != State::AwaitBody)
        return result_;
    body_limit_ = limit;
    streaming_ = streaming;
    if (request_.framing == Framing::Length) {
        if (request_.content_length > body_limit_)
            return fail(ParseResult::BodyTooLarge);
        remaining_ = request_.content_length;
        state_ = remaining_ ? State::Length : State::Done;
    } else
        state_ = request_.framing == Framing::Chunked ? State::ChunkLine : State::Done;
    if (state_ == State::Done) {
        request_.body = streaming_ ? std::span<const std::byte>{}
                                   : std::span<const std::byte>{body_.data(), static_cast<std::size_t>(body_size_)};
        return result_ = ParseResult::Complete;
    }
    return result_ = ParseResult::NeedMore;
}
ParseResult Parser::feed(std::span<const std::byte> input, std::size_t &consumed) {
    std::size_t written{};
    return feed_impl(input, consumed, {}, written);
}
ParseResult Parser::feed_stream(std::span<const std::byte> input, std::size_t &consumed,
                                std::span<std::byte> output, std::size_t &written) {
    return feed_impl(input, consumed, output, written);
}
ParseResult Parser::feed_impl(std::span<const std::byte> input, std::size_t &consumed,
                              std::span<std::byte> output, std::size_t &written) {
    consumed = written = 0;
    if (state_ == State::AwaitBody || state_ == State::Done || state_ == State::Failed)
        return result_;
    while (consumed < input.size()) {
        char c = static_cast<char>(input[consumed]);
        if (state_ == State::Headers) {
            if (header_size_ == HeaderLimit)
                return fail(ParseResult::HeadersTooLarge);
            const bool after_cr = header_size_ != 0 && headers_[header_size_ - 1] == '\r';
            if ((c == '\n') != after_cr)
                return fail(ParseResult::BadRequest);
            headers_[header_size_++] = c;
            consumed++;
            if (header_size_ >= 4 &&
                std::string_view(headers_.data() + header_size_ - 4, 4) == "\r\n\r\n")
                return parse_headers();
            continue;
        }
        if (state_ == State::Length || state_ == State::ChunkData) {
            auto n = std::min<std::size_t>(input.size() - consumed,
                                           static_cast<std::size_t>(remaining_));
            if (streaming_) {
                n = std::min(n, output.size() - written);
                if (!n) break;
                std::copy_n(input.data() + consumed, n, output.data() + written);
                written += n;
            } else {
                std::copy_n(input.data() + consumed, n, body_.data() + body_size_);
            }
            body_size_ += n;
            consumed += n;
            remaining_ -= n;
            if (!remaining_) {
                if (state_ == State::Length)
                    state_ = State::Done;
                else
                    state_ = State::ChunkCr;
            }
        } else {
            consumed++;
            if (++framing_bytes_ > 8192)
                return fail(ParseResult::BodyTooLarge);
            if (state_ == State::ChunkCr) {
                if (c != '\r')
                    return fail(ParseResult::BadRequest);
                state_ = State::ChunkLf;
            } else if (state_ == State::ChunkLf) {
                if (c != '\n')
                    return fail(ParseResult::BadRequest);
                state_ = State::ChunkLine;
            } else if (state_ == State::TrailerCr) {
                if (c != '\r')
                    return fail(ParseResult::BadRequest);
                state_ = State::TrailerLf;
            } else if (state_ == State::TrailerLf) {
                if (c != '\n')
                    return fail(ParseResult::BadRequest);
                state_ = State::Done;
            } else if (state_ == State::ChunkLine) {
                if (c == '\n') {
                    if (!line_size_ || line_[line_size_ - 1] != '\r')
                        return fail(ParseResult::BadRequest);
                    std::string_view s(line_.data(), --line_size_);
                    auto semi = s.find(';');
                    auto size = s.substr(0, semi);
                    if (size.empty())
                        return fail(ParseResult::BadRequest);
                    std::uint64_t n = 0;
                    for (char x : size) {
                        unsigned d = x >= '0' && x <= '9'   ? x - '0'
                                     : x >= 'a' && x <= 'f' ? x - 'a' + 10
                                     : x >= 'A' && x <= 'F' ? x - 'A' + 10
                                                            : 16;
                        if (d == 16 || n > (UINT64_MAX - d) / 16)
                            return fail(ParseResult::BadRequest);
                        n = n * 16 + d;
                    }
                    if (semi != s.npos) {
                        auto ext = s.substr(semi);
                        std::size_t p = 0;
                        while (p < ext.size()) {
                            if (ext[p++] != ';')
                                return fail(ParseResult::BadRequest);
                            auto start = p;
                            while (p < ext.size() && token(ext[p]))
                                p++;
                            if (p == start)
                                return fail(ParseResult::BadRequest);
                            if (p < ext.size() && ext[p] == '=') {
                                p++;
                                if (p < ext.size() && ext[p] == '"') {
                                    p++;
                                    bool closed = false;
                                    while (p < ext.size()) {
                                        unsigned char x = ext[p++];
                                        if (x == '"') {
                                            closed = true;
                                            break;
                                        }
                                        if (x == '\\') {
                                            if (p == ext.size())
                                                return fail(ParseResult::BadRequest);
                                            x = ext[p++];
                                        }
                                        if (x < 32 || x == 127)
                                            return fail(ParseResult::BadRequest);
                                    }
                                    if (!closed)
                                        return fail(ParseResult::BadRequest);
                                } else {
                                    start = p;
                                    while (p < ext.size() && token(ext[p]))
                                        p++;
                                    if (p == start)
                                        return fail(ParseResult::BadRequest);
                                }
                            }
                        }
                    }
                    line_size_ = 0;
                    if (n == 0)
                        state_ = State::TrailerCr;
                    else {
                        if (++chunks_ > 1024)
                            return fail(ParseResult::BodyTooLarge);
                        if (n > body_limit_ - body_size_)
                            return fail(ParseResult::BodyTooLarge);
                        remaining_ = n;
                        state_ = State::ChunkData;
                    }
                } else {
                    if (line_size_ == line_.size())
                        return fail(ParseResult::BadRequest);
                    line_[line_size_++] = c;
                }
            }
        }
        if (state_ == State::Done) {
            request_.body = streaming_ ? std::span<const std::byte>{}
                                   : std::span<const std::byte>{body_.data(), static_cast<std::size_t>(body_size_)};
            return result_ = ParseResult::Complete;
        }
    }
    return result_ = ParseResult::NeedMore;
}
ParseResult Parser::eof() const {
    return state_ == State::Done     ? ParseResult::Complete
           : state_ == State::Failed ? result_
                                     : ParseResult::BadRequest;
}
bool valid_host(std::string_view s) {
    if (s.empty() || s.size() > 253)
        return false;
    bool numeric = true;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || c == '.'))
            numeric = false;
    if (numeric) {
        int parts = 0;
        while (!s.empty()) {
            auto dot = s.find('.');
            auto part = s.substr(0, dot);
            std::uint64_t n;
            if (part.empty() || part.size() > 3 || (part.size() > 1 && part[0] == '0') ||
                !decimal(part, n) || n > 255)
                return false;
            parts++;
            if (dot == s.npos)
                break;
            s.remove_prefix(dot + 1);
            if (s.empty())
                return false;
        }
        return parts == 4;
    }
    while (!s.empty()) {
        auto dot = s.find('.');
        auto part = s.substr(0, dot);
        if (part.empty() || part.size() > 63 || part.front() == '-' || part.back() == '-')
            return false;
        for (char c : part)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-'))
                return false;
        if (dot == s.npos)
            break;
        s.remove_prefix(dot + 1);
        if (s.empty())
            return false;
    }
    return true;
}
bool valid_media_type(std::string_view value) {
    if (value.empty() || value.size() > 128)
        return false;
    std::size_t p = 0;
    auto read_token = [&]() {
        auto start = p;
        while (p < value.size() && token(value[p]))
            ++p;
        return p != start;
    };
    if (!read_token() || p == value.size() || value[p++] != '/' || !read_token())
        return false;
    while (p < value.size()) {
        while (p < value.size() && value[p] == ' ')
            ++p;
        if (p == value.size() || value[p++] != ';')
            return false;
        while (p < value.size() && value[p] == ' ')
            ++p;
        if (!read_token() || p == value.size() || value[p++] != '=')
            return false;
        if (p < value.size() && value[p] == '"') {
            ++p;
            bool closed = false;
            while (p < value.size()) {
                unsigned char c = value[p++];
                if (c == '"') {
                    closed = true;
                    break;
                }
                if (c == '\\') {
                    if (p == value.size())
                        return false;
                    c = value[p++];
                }
                if (c < 32 || c > 126)
                    return false;
            }
            if (!closed)
                return false;
        } else if (!read_token())
            return false;
    }
    return true;
}
bool authority_matches(std::string_view a, const Listener &l) {
    auto colon = a.find(':');
    auto host = a.substr(0, colon);
    if (!valid_host(host) || (l.host != "*" && !eq(host, l.host)))
        return false;
    std::uint64_t port = eq(l.scheme, "https") ? 443 : 80;
    if (!eq(l.scheme, "http") && !eq(l.scheme, "https"))
        return false;
    if (colon != a.npos && (!decimal(a.substr(colon + 1), port) || port == 0 || port > 65535))
        return false;
    return port == l.port;
}
bool origin_matches(std::string_view o, std::string_view request_authority, const Listener &l) {
    auto sep = o.find("://");
    if (sep == o.npos || !eq(o.substr(0, sep), l.scheme))
        return false;
    const auto request_host = request_authority.substr(0, request_authority.find(':'));
    return valid_host(request_host) &&
           authority_matches(o.substr(sep + 3), {l.scheme, request_host, l.port});
}
std::string_view reason_phrase(unsigned s) {
    switch (s) {
    case 200:
        return "OK";
    case 201:
        return "Created";
    case 202:
        return "Accepted";
    case 204:
        return "No Content";
    case 205:
        return "Reset Content";
    case 206:
        return "Partial Content";
    case 301:
        return "Moved Permanently";
    case 302:
        return "Found";
    case 304:
        return "Not Modified";
    case 400:
        return "Bad Request";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 408:
        return "Request Timeout";
    case 413:
        return "Content Too Large";
    case 414:
        return "URI Too Long";
    case 415:
        return "Unsupported Media Type";
    case 417:
        return "Expectation Failed";
    case 426:
        return "Upgrade Required";
    case 431:
        return "Request Header Fields Too Large";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
    case 502:
        return "Bad Gateway";
    case 503:
        return "Service Unavailable";
    case 504:
        return "Gateway Timeout";
    case 505:
        return "HTTP Version Not Supported";
    default:
        return "Response";
    }
}
namespace {
struct Writer {
    std::span<char> out;
    std::size_t n{};
    bool ok = true;
    void put(std::string_view s) {
        if (s.size() > out.size() - n) {
            ok = false;
            return;
        }
        std::copy(s.begin(), s.end(), out.begin() + n);
        n += s.size();
    }
    void number(std::uint64_t v, int base = 10) {
        char b[32];
        auto r = std::to_chars(b, b + sizeof b, v, base);
        put({b, static_cast<std::size_t>(r.ptr - b)});
    }
};
} // namespace
std::size_t serialize_headers(const Response &r, std::span<char> out) {
    if (((r.status == 204 || r.status == 205 || r.status == 304) &&
         (r.length || !r.content_type.empty())) ||
        (!r.content_type.empty() && !valid_media_type(r.content_type)) || r.status < 200 ||
        r.status > 599 || r.request_id.empty() || !clean(r.request_id) || !clean(r.content_type) ||
        !clean(r.allow) || !clean(r.date) || !clean(r.filename) ||
        (r.chunked && (r.head || r.status == 204 || r.status == 304)))
        return 0;
    for (char c : r.filename)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return 0;
    if (r.filename.size() > 96 || r.filename == "." || r.filename == "..")
        return 0;
    Writer w{out};
    w.put("HTTP/1.1 ");
    w.number(r.status);
    w.put(" ");
    w.put(reason_phrase(r.status));
    w.put(r.advertise_websocket_version
              ? "\r\nConnection: close, Upgrade\r\nUpgrade: websocket\r\nCache-Control: "
                "no-store\r\nX-Request-Id: "
              : "\r\nConnection: close\r\nCache-Control: no-store\r\nX-Request-Id: ");
    w.put(r.request_id);
    w.put("\r\n");
    if (!r.date.empty()) {
        w.put("Date: ");
        w.put(r.date);
        w.put("\r\n");
    }
    if (!r.content_type.empty()) {
        w.put("Content-Type: ");
        w.put(r.content_type);
        w.put("\r\n");
    }
    for (const auto &h : r.headers) {
        if (!sdk::HeaderToken(h.name) || !sdk::HeaderValue(h.value)) return 0;
        w.put(h.name); w.put(": "); w.put(h.value); w.put("\r\n");
    }
    if (!r.allow.empty()) {
        w.put("Allow: ");
        w.put(r.allow);
        w.put("\r\n");
    }
    if (r.retry_after)
        w.put("Retry-After: 1\r\n");
    if (r.advertise_websocket_version)
        w.put("Sec-WebSocket-Version: 13\r\n");
    if (!r.filename.empty()) {
        w.put("Content-Disposition: attachment; filename=\"");
        w.put(r.filename);
        w.put("\"\r\n");
    }
    if (!r.head && r.status != 204 && r.status != 304) {
        if (r.chunked)
            w.put("Transfer-Encoding: chunked\r\n");
        else {
            w.put("Content-Length: ");
            w.number(r.length);
            w.put("\r\n");
        }
    }
    w.put("\r\n");
    return w.ok ? w.n : 0;
}
std::size_t chunk_prefix(std::size_t length, std::span<char> out) {
    if (!length)
        return 0;
    Writer w{out};
    w.number(length, 16);
    w.put("\r\n");
    return w.ok ? w.n : 0;
}
} // namespace agw::http
