#include "socket.hpp"

#include <arpa/inet.h>
#include <switch.h>
extern "C" {
#include <switch/services/bsd.h>
}

namespace agw::net {
namespace {

constexpr int SocketNonblocking = 0x20000000; // FreeBSD BSD-service wire value.
constexpr int Interrupted = 4;
constexpr int WouldBlock = 11;
constexpr int OutOfMemory = 12;
constexpr int NoBufferSpace = 105;
constexpr int TooManySystemFiles = 23;
constexpr int TooManyClientFiles = 24;

}

bool RetryableSocketError() {
    return g_bsdErrno == Interrupted || g_bsdErrno == WouldBlock ||
           g_bsdErrno == OutOfMemory || g_bsdErrno == NoBufferSpace;
}

bool DescriptorCapacityError() {
    return g_bsdErrno == TooManyClientFiles || g_bsdErrno == TooManySystemFiles;
}

int BindListener(std::uint32_t address, std::uint16_t port) {
    const auto fd = bsdSocket(AF_INET, SOCK_STREAM | SocketNonblocking, IPPROTO_TCP);
    if (fd < 0) return -1;
    const int reuse = 1;
    sockaddr_in local{};
    local.sin_len = sizeof(local);
    local.sin_family = AF_INET;
    local.sin_port = htons(port);
    local.sin_addr.s_addr = address;
    if (bsdSetSockOpt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0 ||
        bsdBind(fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) < 0 ||
        bsdListen(fd, 32) < 0) {
        const int error = g_bsdErrno;
        Close(fd);
        g_bsdErrno = error;
        return -1;
    }
    return fd;
}

int Accept(int listener) {
    sockaddr_in peer{};
    socklen_t size = sizeof(peer);
    return bsdAccept(listener, reinterpret_cast<sockaddr*>(&peer), &size);
}

int Poll(std::span<pollfd> fds, int timeout_ms) {
    if (fds.empty()) {
        if (timeout_ms > 0) svcSleepThread(static_cast<std::int64_t>(timeout_ms) * 1'000'000);
        return 0;
    }
    return bsdPoll(fds.data(), fds.size(), timeout_ms);
}

void Close(int fd) {
    if (fd >= 0) bsdClose(fd);
}

Transport::~Transport() { Reset(); }

bool Transport::Adopt(int fd, tls::Context* tls) {
    Reset();
    fd_ = fd;
    if (tls) {
        if (!connection_.Setup(*tls, fd)) {
            Reset();
            return false;
        }
        secure_ = true;
    }
    return true;
}

void Transport::Reset() {
    if (secure_) connection_.Reset();
    Close(fd_);
    fd_ = -1;
    secure_ = false;
    pending_write_ = {};
}

State Transport::Handshake() { return secure_ ? connection_.Handshake() : State::Ok; }

IoResult Transport::Read(std::span<std::byte> bytes) {
    if (secure_) return connection_.Read(bytes);
    const auto size = bsdRecv(fd_, bytes.data(), bytes.size(), MSG_DONTWAIT);
    if (size > 0) return {State::Ok, static_cast<std::size_t>(size)};
    if (size == 0) return {State::Eof};
    return {RetryableSocketError() ? State::Read : State::Error};
}

IoResult Transport::Write(std::span<const std::byte> bytes) {
    if (secure_) {
        // Mbed TLS requires the same arguments when retrying a pending write.
        if (!pending_write_.empty()) {
            if (bytes.data() != pending_write_.data() || bytes.size() < pending_write_.size()) return {State::Error};
            bytes = pending_write_;
        }
        const auto result = connection_.Write(bytes);
        pending_write_ = result.state == State::Read || result.state == State::Write ? bytes
                                                                                    : std::span<const std::byte>{};
        return result;
    }
    const auto size = bsdSend(fd_, bytes.data(), bytes.size(), MSG_DONTWAIT);
    if (size > 0) return {State::Ok, static_cast<std::size_t>(size)};
    if (size == 0) return {State::Write};
    return {RetryableSocketError() ? State::Write : State::Error};
}

State Transport::CloseOutput() {
    if (secure_) return connection_.CloseNotify();
    return bsdShutdown(fd_, SHUT_WR) == 0 ? State::Ok : State::Error;
}

}
