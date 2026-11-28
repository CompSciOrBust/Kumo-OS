#include "server_tls.hpp"

#include <mbedtls/memory_buffer_alloc.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/platform.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include <psa/crypto_extra.h>
#include <switch.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <sys/socket.h>

extern "C" {
#include <switch/services/bsd.h>
}

namespace {

alignas(std::max_align_t) std::array<unsigned char, 8 * 1024 * 1024> tls_arena;
Mutex entropy_mutex;

int InitMutex(Mutex* mutex) { mutexInit(mutex); return 0; }
void FreeMutex(Mutex*) {}
int LockMutex(Mutex* mutex) { mutexLock(mutex); return 0; }
int UnlockMutex(Mutex* mutex) { mutexUnlock(mutex); return 0; }
int InitCondition(CondVar* condition) { condvarInit(condition); return 0; }
void FreeCondition(CondVar*) {}
int SignalCondition(CondVar* condition) { return condvarWakeOne(condition); }
int BroadcastCondition(CondVar* condition) { return condvarWakeAll(condition); }
int WaitCondition(CondVar* condition, Mutex* mutex) { return condvarWait(condition, mutex); }

constexpr auto PemLimit = 32 * 1024;
constexpr int BsdInterrupted = 4;
constexpr int BsdWouldBlock = 11;
constexpr int BsdConnectionReset = 104;
const char* HttpAlpn[] = {"http/1.1", nullptr};

std::size_t ReadPem(const char* path, unsigned char* buffer) {
    auto* file = std::fopen(path, "rb");
    if (!file) return 0;
    const auto size = std::fread(buffer, 1, PemLimit + 1, file);
    const bool complete = std::feof(file) && !std::ferror(file);
    const bool closed = std::fclose(file) == 0;
    if (!complete || !closed || size == 0 || size > PemLimit || std::memchr(buffer, 0, size)) return 0;
    buffer[size] = 0;
    return size + 1;
}

int Send(void* context, const unsigned char* data, std::size_t size) {
    const auto result = bsdSend(*static_cast<int*>(context), data, size, MSG_DONTWAIT);
    if (result >= 0) return result;
    if (g_bsdErrno == BsdWouldBlock || g_bsdErrno == BsdInterrupted) return MBEDTLS_ERR_SSL_WANT_WRITE;
    return g_bsdErrno == BsdConnectionReset ? MBEDTLS_ERR_NET_CONN_RESET : MBEDTLS_ERR_NET_SEND_FAILED;
}

int Receive(void* context, unsigned char* data, std::size_t size) {
    const auto result = bsdRecv(*static_cast<int*>(context), data, size, MSG_DONTWAIT);
    if (result >= 0) return result;
    if (g_bsdErrno == BsdWouldBlock || g_bsdErrno == BsdInterrupted) return MBEDTLS_ERR_SSL_WANT_READ;
    return g_bsdErrno == BsdConnectionReset ? MBEDTLS_ERR_NET_CONN_RESET : MBEDTLS_ERR_NET_RECV_FAILED;
}

agw::tls::State Status(int result) {
    using agw::tls::State;
    if (result >= 0) return State::Ok;
    if (result == MBEDTLS_ERR_SSL_WANT_READ) return State::Read;
    if (result == MBEDTLS_ERR_SSL_WANT_WRITE) return State::Write;
    if (result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || result == MBEDTLS_ERR_SSL_CONN_EOF) return State::Eof;
    return State::Error;
}

}

namespace agw::tls {

Context::Context() {
    mbedtls_ssl_config_init(&config_);
    mbedtls_x509_crt_init(&certificates_);
    mbedtls_pk_init(&key_);
}

Context::~Context() {
    mbedtls_ssl_config_free(&config_);
    mbedtls_x509_crt_free(&certificates_);
    mbedtls_pk_free(&key_);
    if (arena_) {
        mbedtls_psa_crypto_free();
        mbedtls_memory_buffer_alloc_free();
        mbedtls_threading_free_alt();
    }
    if (entropy_) csrngExit();
}

int Context::Initialize(const char* certificate, const char* key) {
    if (arena_) return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
    if (R_FAILED(csrngInitialize())) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    entropy_ = true;
    mutexInit(&entropy_mutex);
    mbedtls_threading_set_alt(InitMutex, FreeMutex, LockMutex, UnlockMutex,
                              InitCondition, FreeCondition, SignalCondition, BroadcastCondition, WaitCondition);
    mbedtls_memory_buffer_alloc_init(tls_arena.data(), tls_arena.size());
    arena_ = true;
    if (psa_crypto_init() != PSA_SUCCESS) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;

    auto bytes = std::unique_ptr<unsigned char[]>(new (std::nothrow) unsigned char[PemLimit + 1]);
    if (!bytes) return MBEDTLS_ERR_SSL_ALLOC_FAILED;
    const auto cert_size = ReadPem(certificate, bytes.get());
    if (!cert_size) return MBEDTLS_ERR_X509_BAD_INPUT_DATA;
    auto result = mbedtls_x509_crt_parse(&certificates_, bytes.get(), cert_size);
    if (result) return result;
    const auto key_size = ReadPem(key, bytes.get());
    result = key_size ? mbedtls_pk_parse_key(&key_, bytes.get(), key_size, nullptr, 0) : MBEDTLS_ERR_PK_BAD_INPUT_DATA;
    mbedtls_platform_zeroize(bytes.get(), PemLimit + 1);
    if (result) return result;
    result = mbedtls_pk_check_pair(&certificates_.pk, &key_);
    if (result) return result;

    result = mbedtls_ssl_config_defaults(&config_, MBEDTLS_SSL_IS_SERVER,
                                        MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (result) return result;
    mbedtls_ssl_conf_min_tls_version(&config_, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_max_tls_version(&config_, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_authmode(&config_, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_tls13_key_exchange_modes(&config_, MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL);
    result = mbedtls_ssl_conf_alpn_protocols(&config_, HttpAlpn);
    if (result) return result;
    result = mbedtls_ssl_conf_own_cert(&config_, &certificates_, &key_);
    ready_ = result == 0;
    return result;
}

Connection::Connection() { mbedtls_ssl_init(&ssl_); }
Connection::~Connection() { mbedtls_ssl_free(&ssl_); }

bool Connection::Setup(Context& context, int fd) {
    Reset();
    if (!context.Ready()) return false;
    if (mbedtls_ssl_setup(&ssl_, &context.config_) != 0) {
        Reset();
        return false;
    }
    fd_ = fd;
    mbedtls_ssl_set_bio(&ssl_, &fd_, Send, Receive, nullptr);
    return true;
}

void Connection::Reset() {
    mbedtls_ssl_free(&ssl_);
    mbedtls_ssl_init(&ssl_);
    fd_ = -1;
}

State Connection::Handshake() { return Status(mbedtls_ssl_handshake(&ssl_)); }

IoResult Connection::Read(std::span<std::byte> bytes) {
    const auto result = mbedtls_ssl_read(&ssl_, reinterpret_cast<unsigned char*>(bytes.data()), bytes.size());
    return {result == 0 ? State::Eof : Status(result), result > 0 ? static_cast<std::size_t>(result) : 0};
}

IoResult Connection::Write(std::span<const std::byte> bytes) {
    const auto result = mbedtls_ssl_write(&ssl_, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
    return {Status(result), result > 0 ? static_cast<std::size_t>(result) : 0};
}

State Connection::CloseNotify() { return Status(mbedtls_ssl_close_notify(&ssl_)); }
bool Connection::BufferedInput() const { return mbedtls_ssl_check_pending(&ssl_) != 0; }

}

extern "C" int mbedtls_platform_get_entropy(psa_driver_get_entropy_flags_t flags, std::size_t* estimate_bits,
                                            unsigned char* output, std::size_t size) {
    *estimate_bits = 0;
    if (flags != PSA_DRIVER_GET_ENTROPY_FLAGS_NONE) return PSA_ERROR_NOT_SUPPORTED;
    mutexLock(&entropy_mutex);
    const auto result = size ? csrngGetRandomBytes(output, size) : 0;
    mutexUnlock(&entropy_mutex);
    if (R_FAILED(result)) return PSA_ERROR_INSUFFICIENT_ENTROPY;
    *estimate_bits = size * 8;
    return 0;
}

extern "C" mbedtls_ms_time_t mbedtls_ms_time(void) {
    return armTicksToNs(armGetSystemTick()) / 1000000;
}
