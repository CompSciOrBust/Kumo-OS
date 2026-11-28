#pragma once

#include <cstdint>
#include <span>

#include <poll.h>
#include <sys/socket.h>

#include "../tls/server_tls.hpp"

namespace agw::net {

using tls::IoResult;
using tls::State;

int BindListener(std::uint32_t address, std::uint16_t port);
int Accept(int listener);
int Poll(std::span<pollfd> fds, int timeout_ms);
bool RetryableSocketError();
bool DescriptorCapacityError();
void Close(int fd);

class Transport {
public:
    ~Transport();
    Transport() = default;
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;

    // Takes ownership of the descriptor, including on setup failure.
    bool Adopt(int fd, tls::Context* tls);
    void Reset();
    int Fd() const { return fd_; }
    bool Secure() const { return secure_; }
    bool PendingWrite() const { return !pending_write_.empty(); }
    bool BufferedInput() const { return secure_ && connection_.BufferedInput(); }
    State Handshake();
    IoResult Read(std::span<std::byte> bytes);
    IoResult Write(std::span<const std::byte> bytes);
    State CloseOutput();

private:
    tls::Connection connection_;
    int fd_{-1};
    bool secure_{};
    std::span<const std::byte> pending_write_;
};

}
