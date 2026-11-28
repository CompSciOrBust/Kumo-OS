#pragma once

#include <cstddef>
#include <span>

#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

namespace agw::tls {

enum class State { Ok, Read, Write, Eof, Error };

struct IoResult {
    State state;
    std::size_t bytes{};
};

class Context {
public:
    Context();
    ~Context();
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    // Certificate and key are paths to bounded PEM files.
    int Initialize(const char* certificate, const char* key);
    bool Ready() const { return ready_; }

private:
    friend class Connection;
    mbedtls_ssl_config config_{};
    mbedtls_x509_crt certificates_{};
    mbedtls_pk_context key_{};
    bool arena_{};
    bool entropy_{};
    bool ready_{};
};

class Connection {
public:
    Connection();
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    bool Setup(Context& context, int fd);
    void Reset();
    State Handshake();
    IoResult Read(std::span<std::byte> bytes);
    IoResult Write(std::span<const std::byte> bytes);
    State CloseNotify();
    bool BufferedInput() const;

private:
    mbedtls_ssl_context ssl_{};
    int fd_{-1};
};

}
