#include "connection.hpp"
#include "diagnostics.hpp"

#include <switch.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace agw::net {
namespace {

using http::ParseResult;
using routing::Method;

bool Equal(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return false;
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
    return std::equal(left.begin(), left.end(), right.begin(), [&](char a, char b) { return lower(a) == lower(b); });
}

std::string_view Trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == text.npos) return {};
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

bool HasToken(const http::Request& request, std::string_view header, std::string_view token) {
    for (const auto& field : std::span(request.headers).first(request.header_count)) {
        if (!Equal(header, field.name)) continue;
        auto rest = field.value;
        while (!rest.empty()) {
            const auto comma = rest.find(',');
            if (Equal(Trim(rest.substr(0, comma)), token)) return true;
            if (comma == rest.npos) break;
            rest.remove_prefix(comma + 1);
        }
    }
    return false;
}

bool AttemptedUpgrade(const http::Request& request) {
    if (HasToken(request, "Upgrade", "websocket")) return true;
    constexpr auto prefix = std::string_view("Sec-WebSocket-");
    for (const auto& field : std::span(request.headers).first(request.header_count)) {
        if (Equal(field.name.substr(0, prefix.size()), prefix)) return true;
    }
    return false;
}

Method RequestMethod(std::string_view method) {
    if (method == "GET") return Method::Get;
    if (method == "POST") return Method::Post;
    if (method == "PUT") return Method::Put;
    if (method == "PATCH") return Method::Patch;
    if (method == "DELETE") return Method::Delete;
    return Method::Unknown;
}

short InterestFor(State state) {
    if (state == State::Read) return POLLIN;
    if (state == State::Write) return POLLOUT;
    return 0;
}

bool Ready(short flags, short interest) {
    return (flags & (interest | POLLHUP)) != 0;
}

void EncodeId(std::span<const std::byte> id, std::span<char> out) {
    constexpr auto digits = std::string_view("0123456789abcdef");
    std::size_t offset = 0;
    for (const auto value : id) {
        const auto n = std::to_integer<unsigned>(value);
        out[offset++] = digits[n >> 4];
        out[offset++] = digits[n & 15];
    }
}

}

Tick After(Tick now, unsigned seconds) {
    return now + armNsToTicks(static_cast<std::uint64_t>(seconds) * 1'000'000'000);
}

bool Connection::Start(Slot slot, int fd, const http::Listener& listener, tls::Context* tls,
                       Sequence sequence, std::uint64_t nonce, Tick now) {
    if (!transport_.Adopt(fd, tls)) return false;
    slot_ = slot;
    listener_ = listener;
    sequence_ = sequence;
    started_ = now;
    phase_ = tls ? Phase::Handshake : Phase::Input;
    interest_ = POLLIN;
    input_offset_ = input_size_ = 0;
    initial_deadline_ = After(now, 20);
    deadline_ = After(now, 3);
    submitted_ = parked_ = stream_committed_ = completed_ = false;
    input_stream_ = input_blocked_ = false;
    received_ = sent_ = status_ = 0;
    method_ = {};
    match_ = {};
    mode_ = ResponseMode::Buffered;
    parser_.reset();
    std::memcpy(request_id_.data(), &nonce, sizeof(nonce));
    std::memcpy(request_id_.data() + sizeof(nonce), &sequence, sizeof(sequence));
    EncodeId(request_id_, request_id_text_);
    return true;
}

short Connection::Interest() const {
    if (phase_ == Phase::WebSocket) {
        const auto& ws = *websocket_;
        // An in-progress TLS write has to be retried with its original buffer.
        if (transport_.PendingWrite())
            return ws.write_interest;
        if (Secure() && ws.read_interest == POLLOUT) return POLLOUT;
        return ws.read_interest | ws.write_interest;
    }
    return interest_;
}

bool Connection::Immediate() const {
    if (phase_ == Phase::Input || phase_ == Phase::Discard)
        return !input_blocked_ && (input_offset_ < input_size_ || transport_.BufferedInput());
    if (phase_ == Phase::WebSocket && websocket_->read_interest != 0 &&
        !transport_.PendingWrite())
        return input_offset_ < input_size_ || transport_.BufferedInput();
    return false;
}

void Connection::Shutdown() {
    if (!Active()) return;
    std::uint16_t outcome = websocket_ ? 1006 : 0;
    if (websocket_ && websocket_->sent_close && websocket_->received_close)
        outcome = websocket_->peer_code == 1005 ? websocket_->local_code : websocket_->peer_code;
    if (submitted_) {
        dispatch::Detach(slot_, sequence_, outcome);
    }
    Record({request_id_text_, match_.id, match_.generation, received_, sent_,
            armGetSystemTick() - started_, method_, status_, outcome, Secure(),
            stream_committed_, completed_});
    if (websocket_) {
        websocket_->in_use = false;
        websocket_ = nullptr;
    }
    submitted_ = false;
    transport_.Reset();
    phase_ = Phase::Inactive;
}

void Connection::Drain(Tick now) {
    if (phase_ == Phase::WebSocket) {
        CloseWebSocket(now, 1001);
    } else if (submitted_ && websocket_ &&
               (phase_ == Phase::Waiting || (phase_ == Phase::Header && progress_ == 0))) {
        dispatch::Detach(slot_, sequence_);
        submitted_ = false;
        Error(now, 503, "draining");
    }
}

void Connection::Step(Tick now, short ready, std::span<WebSocket> web_sockets) {
    if (ready & (POLLERR | POLLNVAL)) {
        Shutdown();
        return;
    }
    switch (phase_) {
    case Phase::Inactive: break;
    case Phase::Handshake:
        if (now >= deadline_) {
            Shutdown();
        } else if (Ready(ready, interest_)) {
            const auto state = transport_.Handshake();
            if (state == State::Ok) {
                phase_ = Phase::Input;
                interest_ = POLLIN;
                deadline_ = After(now, 3);
            } else if (const auto interest = InterestFor(state)) {
                interest_ = interest;
            } else {
                Shutdown();
            }
        }
        break;
    case Phase::Input: ReadRequest(now, ready, web_sockets); break;
    case Phase::Waiting:
        if (ready & POLLHUP) parked_ = true;
        ReadReply(now);
        break;
    case Phase::Header: SendHeader(now, ready); break;
    case Phase::Body: SendBody(now, ready); break;
    case Phase::Stream: SendStream(now, ready); break;
    case Phase::WebSocket: HandleWebSocket(now, ready); break;
    case Phase::Close:
    case Phase::Discard: FinishOutput(now, ready); break;
    }
}

void Connection::ReadRequest(Tick now, short ready, std::span<WebSocket> web_sockets) {
    if (input_stream_ && submitted_) {
        const auto reply = dispatch::Poll(slot_, sequence_, now);
        if (reply.state != dispatch::ReplyState::Pending) { ReadReply(now); return; }
        const auto capacity = dispatch::InputCapacity(slot_, sequence_);
        if (capacity == dispatch::InputState::Gone) { Error(now, 503, "controller_unavailable"); return; }
        if (capacity == dispatch::InputState::Abandoned) {
            phase_ = Phase::Waiting; interest_ = 0; ReadReply(now); return;
        }
        const bool blocked = capacity == dispatch::InputState::Full;
        if (blocked != input_blocked_) {
            input_blocked_ = blocked;
            deadline_ = After(now, 10);
            interest_ = blocked ? 0 : POLLIN;
        }
        if (now >= deadline_) { Error(now, 408, "request_timeout"); return; }
        if (blocked) return;
    }
    if (now >= std::min(deadline_, initial_deadline_)) {
        Error(now, 408, "request_timeout");
        return;
    }
    if (input_offset_ == input_size_) {
        if (!Ready(ready, interest_) && !transport_.BufferedInput()) return;
        const auto result = transport_.Read(input_);
        if (result.state == State::Eof) {
            ParserError(now, parser_.eof());
            return;
        }
        if (result.state != State::Ok) {
            interest_ = InterestFor(result.state);
            if (!interest_) Shutdown();
            return;
        }
        interest_ = POLLIN;
        input_offset_ = 0;
        input_size_ = result.bytes;
        received_ += result.bytes;
    }
    std::array<std::byte, IoBudget> decoded{};
    while (input_offset_ < input_size_ && phase_ == Phase::Input) {
        std::size_t consumed{};
        std::size_t produced{};
        auto bytes = std::span(input_).subspan(input_offset_, input_size_ - input_offset_);
        auto result = input_stream_ ? parser_.feed_stream(bytes, consumed, decoded, produced)
                                    : parser_.feed(bytes, consumed);
        input_offset_ += consumed;
        if (input_stream_ && consumed) deadline_ = After(now, 10);
        if (result == ParseResult::Headers) {
            if (!Preflight(now)) return;
            input_stream_ = match_.streaming;
            result = input_stream_ ? parser_.begin_stream(match_.max_body) : parser_.begin_body(match_.max_body);
            deadline_ = After(now, input_stream_ ? 10 : 5);
            if (input_stream_ && (result == ParseResult::NeedMore || result == ParseResult::Complete)) {
                Submit(now, web_sockets);
                if (!submitted_) return;
                initial_deadline_ = UINT64_MAX;
                phase_ = Phase::Input;
                interest_ = POLLIN;
            }
        }
        if (input_stream_ && (produced || result == ParseResult::Complete)) {
            if (!dispatch::PushInput(slot_, sequence_, std::span(decoded).first(produced),
                                     result == ParseResult::Complete, now)) {
                if (dispatch::InputCapacity(slot_, sequence_) == dispatch::InputState::Abandoned) {
                    phase_ = Phase::Waiting; interest_ = 0; ReadReply(now); return;
                }
                Error(now, 503, "controller_unavailable"); return;
            }
        }
        if (result == ParseResult::Complete) {
            if (input_stream_) { phase_ = Phase::Waiting; interest_ = 0; }
            else Submit(now, web_sockets);
            return;
        }
        if (input_stream_ && produced && dispatch::InputCapacity(slot_, sequence_) == dispatch::InputState::Full) {
            input_blocked_ = true; deadline_ = After(now, 10); interest_ = 0; return;
        }
        if (result != ParseResult::NeedMore) {
            ParserError(now, result);
            return;
        }
        if (!consumed) break;
    }
}

bool Connection::Preflight(Tick now) {
    const auto& request = parser_.request();
    const auto authority = request.header("Host");
    if (!http::authority_matches(authority, listener_) ||
        !routing::parse_target(request.target, target_)) {
        Error(now, 400, "invalid_request");
        return false;
    }
    const auto origins = request.header_count_named("Origin");
    if (origins && (origins != 1 || !http::origin_matches(request.header("Origin"), authority, listener_))) {
        Error(now, 403, "origin_denied");
        return false;
    }
    const auto codings = request.header_count_named("Content-Encoding");
    if (codings && (codings != 1 || !Equal(request.header("Content-Encoding"), "identity"))) {
        Error(now, 415, "unsupported_media_type");
        return false;
    }
    for (const auto &h : std::span(request.headers).first(request.header_count)) {
        if (!Equal(h.name, "connection")) continue;
        auto rest = h.value;
        do {
            auto comma = rest.find(',');
            if (!sdk::HeaderToken(Trim(rest.substr(0, comma)))) { Error(now, 400, "invalid_request"); return false; }
            if (comma == rest.npos) break;
            rest.remove_prefix(comma + 1);
            if (rest.empty()) { Error(now, 400, "invalid_request"); return false; }
        } while (true);
    }
    const auto content_types = request.header_count_named("Content-Type");
    if (content_types && (content_types != 1 || !http::valid_media_type(request.header("Content-Type")))) {
        Error(now, 400, "invalid_request");
        return false;
    }
    if (request.header_count_named("Expect")) {
        Error(now, 417, "expectation_failed");
        return false;
    }
    method_ = RequestMethod(request.method);
    kind_ = AttemptedUpgrade(request) ? routing::Kind::WebSocket : routing::Kind::Http;
    if (kind_ == routing::Kind::WebSocket) {
        if (method_ != Method::Get || !HasToken(request, "Upgrade", "websocket") ||
            !HasToken(request, "Connection", "upgrade") ||
            request.header_count_named("Sec-WebSocket-Version") != 1 ||
            request.header_count_named("Sec-WebSocket-Key") != 1 ||
            !websocket::AcceptKey(request.header("Sec-WebSocket-Key"), websocket_accept_) ||
            request.framing == http::Framing::Chunked || request.content_length != 0) {
            Error(now, 400, "invalid_request");
            return false;
        }
        const auto version = request.header("Sec-WebSocket-Version");
        if (version != "13") {
            const bool numeric = !version.empty() && version.size() <= 3 &&
                (version.size() == 1 || version.front() != '0') &&
                std::all_of(version.begin(), version.end(), [](char c) { return c >= '0' && c <= '9'; });
            Error(now, numeric ? 426 : 400, numeric ? "websocket_version_unsupported" : "invalid_request");
            return false;
        }
    }
    if (kind_ == routing::Kind::Http && (target_.path == "/healthz" || target_.path == "/readyz")) {
        if (method_ != Method::Get) {
            Error(now, 405, "method_not_allowed", false, "GET");
            return false;
        }
        match_ = {};
        return true;
    }
    match_ = dispatch::Lookup(target_.path, method_, kind_);
    using Match = routing::Registry::Match;
    if (match_.result == Match::Result::NotFound) {
        Error(now, 404, "not_found");
        return false;
    }
    if (match_.result == Match::Result::MethodNotAllowed) {
        Error(now, 405, "method_not_allowed", false, {match_.allow.data(), match_.allow_size});
        return false;
    }
    return true;
}

void Connection::Submit(Tick now, std::span<WebSocket> web_sockets) {
    if (match_.id == 0) {
        const bool available = target_.path == "/healthz" || dispatch::IsServing();
        const std::string_view body = available ? R"({"status":"ok"})" : R"({"status":"unavailable"})";
        std::memcpy(response_.data(), body.data(), body.size());
        PrepareReply(now, {available ? 200u : 503u, request_id_text_.data(), "application/json",
                           {}, {}, {}, body.size()}, ResponseMode::Buffered);
        return;
    }
    if (kind_ == routing::Kind::WebSocket) {
        for (auto& channel : web_sockets) {
            if (channel.in_use) continue;
            channel.Reset(now);
            websocket_ = &channel;
            break;
        }
        if (!websocket_) {
            Error(now, 503, "overloaded", true);
            return;
        }
    }
    const auto& request = parser_.request();
    std::size_t count = 0, header_bytes = 0;
    for (const auto &h : std::span(request.headers).first(request.header_count)) {
        if (Equal(h.name, "connection") || HasToken(request, "connection", h.name) ||
            Equal(h.name, "keep-alive") || Equal(h.name, "proxy-connection") ||
            Equal(h.name, "transfer-encoding") || Equal(h.name, "te") || Equal(h.name, "trailer") ||
            Equal(h.name, "upgrade") || Equal(h.name, "proxy-authorization")) continue;
        header_bytes += 4 + h.name.size() + h.value.size();
        if (header_bytes > sdk::MaxHeaderBytes) { Error(now, 431, "headers_too_large"); return; }
        request_headers_[count++] = h;
    }
    const auto admission = dispatch::Submit(slot_,
        {sequence_, std::min(initial_deadline_, After(now, 5)), request_id_, match_, method_, kind_,
         Secure(), target_.path, target_.query, std::span(request_headers_).first(count), request.body, response_});
    if (admission != dispatch::Admission::Accepted) {
        if (websocket_) {
            websocket_->in_use = false;
            websocket_ = nullptr;
        }
        Error(now, 503, admission == dispatch::Admission::Full ? "overloaded" :
                        dispatch::IsServing() ? "controller_unavailable" : "draining",
              admission == dispatch::Admission::Full);
        return;
    }
    submitted_ = true;
    phase_ = Phase::Waiting;
    interest_ = 0;
}

void Connection::ReadReply(Tick now) {
    const auto reply = dispatch::Poll(slot_, sequence_, now);
    switch (reply.state) {
    case dispatch::ReplyState::Pending: return;
    case dispatch::ReplyState::Failed:
        switch (reply.failure) {
        case dispatch::Failure::Timeout: Error(now, 504, "controller_timeout"); break;
        case dispatch::Failure::Rejected: Error(now, 403, "websocket_rejected"); break;
        case dispatch::Failure::InvalidResponse: Error(now, 502, "invalid_controller_response"); break;
        default: Error(now, 503, "controller_unavailable"); break;
        }
        return;
    case dispatch::ReplyState::UpgradeAccepted:
        header_size_ = static_cast<std::size_t>(std::snprintf(header_.data(), header_.size(),
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Accept: %s\r\nX-Request-Id: %s\r\n\r\n",
            websocket_accept_.data(), request_id_text_.data()));
        phase_ = Phase::Header;
        status_ = 101;
        mode_ = ResponseMode::Upgrade;
        progress_ = 0;
        deadline_ = std::min(initial_deadline_, After(now, 3));
        interest_ = POLLOUT;
        return;
    case dispatch::ReplyState::Buffered:
    case dispatch::ReplyState::Stream:
        const bool streaming = reply.state == dispatch::ReplyState::Stream;
        if (!streaming && reply.length > response_.size()) {
            Error(now, 502, "invalid_controller_response");
            return;
        }
        std::array<http::Header, sdk::MaxHeaders> headers{};
        if (!sdk::DecodeHeaders(std::span(reply.headers).first(reply.header_bytes), reply.header_count, headers)) {
            Error(now, 502, "invalid_controller_response"); return;
        }
        http::Response metadata{reply.status, request_id_text_.data(), {}, {}, {}, {}, reply.length};
        metadata.headers = std::span(headers).first(reply.header_count);
        metadata.chunked = reply.chunked;
        PrepareReply(now, metadata, streaming ? ResponseMode::Stream : ResponseMode::Buffered);
        return;
    }
}

void Connection::PrepareReply(Tick now, const http::Response& response, ResponseMode mode) {
    const auto date = HttpDate(now);
    auto metadata = response;
    metadata.date = date.data();
    header_size_ = http::serialize_headers(metadata, header_);
    if (header_size_ == 0) {
        Shutdown();
        return;
    }
    phase_ = Phase::Header;
    status_ = response.status;
    mode_ = mode;
    interest_ = POLLOUT;
    progress_ = 0;
    body_size_ = mode == ResponseMode::Buffered && !response.head ? static_cast<std::size_t>(response.length) : 0;
    deadline_ = mode == ResponseMode::Stream ? After(now, 10) : std::min(initial_deadline_, After(now, 3));
    stream_chunked_ = response.chunked;
    stream_final_ = false;
}

void Connection::Error(Tick now, unsigned status, const char* code, bool retry, std::string_view allow) {
    if (input_stream_ && submitted_ && phase_ == Phase::Input &&
        !dispatch::CancelInput(slot_, sequence_)) {
        ReadReply(now);
        return;
    }
    const auto title = http::reason_phrase(status);
    const auto length = std::snprintf(reinterpret_cast<char*>(response_.data()), response_.size(),
        "{\"type\":\"about:blank\",\"title\":\"%.*s\",\"status\":%u,\"code\":\"%s\",\"request_id\":\"%s\"}",
        static_cast<int>(title.size()), title.data(), status, code, request_id_text_.data());
    http::Response metadata{status, request_id_text_.data(), "application/problem+json", allow,
                            {}, {}, static_cast<std::size_t>(length)};
    metadata.head = parser_.request().method == "HEAD";
    metadata.retry_after = retry;
    metadata.advertise_websocket_version = status == 426;
    PrepareReply(now, metadata, ResponseMode::Buffered);
}

void Connection::ParserError(Tick now, ParseResult result) {
    switch (result) {
    case ParseResult::TargetTooLong: Error(now, 414, "target_too_long"); break;
    case ParseResult::HeadersTooLarge: Error(now, 431, "headers_too_large"); break;
    case ParseResult::BodyTooLarge: Error(now, 413, "body_too_large"); break;
    case ParseResult::Unsupported: Error(now, 501, "unsupported_transfer_coding"); break;
    case ParseResult::VersionUnsupported: Error(now, 505, "http_version_unsupported"); break;
    default: Error(now, 400, "invalid_request"); break;
    }
}

bool Connection::Write(std::span<const std::byte> bytes, std::size_t& progress) {
    if (progress == bytes.size()) return true;
    const auto pending = bytes.subspan(progress);
    const auto result = transport_.Write(pending.first(std::min(IoBudget, pending.size())));
    if (result.state == State::Ok) {
        interest_ = POLLOUT;
        progress += result.bytes;
        sent_ += result.bytes;
        return progress == bytes.size();
    }
    interest_ = InterestFor(result.state);
    if (!interest_) Shutdown();
    return false;
}

void Connection::SendHeader(Tick now, short ready) {
    if (now >= deadline_) {
        Shutdown();
        return;
    }
    if (mode_ == ResponseMode::Stream) {
        const auto reply = dispatch::Poll(slot_, sequence_, now);
        if (reply.state == dispatch::ReplyState::Failed) {
            if (stream_committed_) Shutdown();
            else ReadReply(now);
            return;
        }
    } else if (mode_ == ResponseMode::Upgrade &&
               dispatch::Poll(slot_, sequence_, now).state == dispatch::ReplyState::Failed) {
        if (progress_ || transport_.PendingWrite()) Shutdown();
        else ReadReply(now);
        return;
    }
    if (!Ready(ready, interest_)) return;
    if (mode_ == ResponseMode::Stream && !stream_committed_) {
        if (!dispatch::CommitStreamHeaders(slot_, sequence_, now)) {
            ReadReply(now);
            return;
        }
        stream_committed_ = true;
    }
    if (!Write(std::as_bytes(std::span(header_)).first(header_size_), progress_)) return;
    progress_ = 0;
    switch (mode_) {
    case ResponseMode::Buffered:
        if (body_size_) phase_ = Phase::Body;
        else StartClose(now);
        break;
    case ResponseMode::Stream:
        phase_ = Phase::Stream;
        stream_write_deadline_ = NoDeadline;
        interest_ = 0;
        break;
    case ResponseMode::Upgrade:
        if (!dispatch::OpenWebSocket(slot_, sequence_)) {
            Shutdown();
            break;
        }
        phase_ = Phase::WebSocket;
        websocket_->last_frame = now;
        break;
    }
}

void Connection::SendBody(Tick now, short ready) {
    if (now >= deadline_) {
        Shutdown();
    } else if (Ready(ready, interest_) && Write(std::span(response_).first(body_size_), progress_)) {
        StartClose(now);
    }
}

void Connection::SendStream(Tick now, short ready) {
    if (dispatch::Poll(slot_, sequence_, now).state == dispatch::ReplyState::Failed ||
        (stream_write_deadline_ && now >= stream_write_deadline_)) {
        Shutdown();
        return;
    }
    if (body_size_ == 0) {
        if (ready & POLLHUP) parked_ = true;
        constexpr std::size_t reserve = 8;
        auto dest = std::span(response_).subspan(reserve, dispatch::StreamBlockLimit);
        const auto block = dispatch::ReadStreamBlock(slot_, sequence_, now, dest);
        switch (block.state) {
        case dispatch::BlockState::Wait: return;
        case dispatch::BlockState::Aborted: Shutdown(); return;
        case dispatch::BlockState::End:
            if (!stream_chunked_) {
                StartClose(now);
                return;
            }
            stream_final_ = true;
            body_size_ = http::FinalChunk.size();
            std::memcpy(response_.data(), http::FinalChunk.data(), body_size_);
            break;
        case dispatch::BlockState::Data:
            if (stream_chunked_) {
                const auto prefix = http::chunk_prefix(block.size, std::span(header_).first(reserve));
                // Move once into the existing worker buffer. Its address is stable while TLS retries.
                std::memmove(response_.data() + prefix, dest.data(), block.size);
                std::memcpy(response_.data(), header_.data(), prefix);
                std::memcpy(response_.data() + prefix + block.size, http::ChunkSuffix.data(), http::ChunkSuffix.size());
                body_size_ = prefix + block.size + http::ChunkSuffix.size();
            } else {
                std::memmove(response_.data(), dest.data(), block.size);
                body_size_ = block.size;
            }
            break;
        }
        progress_ = 0;
        stream_write_deadline_ = After(now, 10);
        interest_ = POLLOUT;
    }
    if (!Ready(ready, interest_) || !Write(std::span(response_).first(body_size_), progress_)) return;
    if (stream_final_) {
        StartClose(now);
        return;
    }
    dispatch::ConsumeStreamBlock(slot_, sequence_, now);
    body_size_ = 0;
    stream_write_deadline_ = NoDeadline;
    interest_ = 0;
}

void Connection::StartClose(Tick now) {
    completed_ = true;
    phase_ = Phase::Close;
    deadline_ = mode_ == ResponseMode::Buffered ? std::min(initial_deadline_, After(now, 3))
                                                : After(now, 3);
    interest_ = POLLOUT;
    discard_left_ = 8192 - std::min<std::size_t>(8192, input_size_ - input_offset_);
    input_offset_ = input_size_;
}

void Connection::FinishOutput(Tick now, short ready) {
    if (now >= deadline_) {
        Shutdown();
        return;
    }
    if (!Ready(ready, interest_)) return;
    if (phase_ == Phase::Close) {
        const auto state = transport_.CloseOutput();
        if (state == State::Ok && !Secure() && discard_left_) {
            phase_ = Phase::Discard;
            interest_ = POLLIN;
        } else {
            interest_ = InterestFor(state);
            if (!interest_) Shutdown();
        }
        return;
    }
    const auto result = transport_.Read(std::span(input_).first(discard_left_));
    if (result.state == State::Ok) {
        discard_left_ -= result.bytes;
        if (!discard_left_) Shutdown();
    } else {
        interest_ = InterestFor(result.state);
        if (!interest_) Shutdown();
    }
}

}
