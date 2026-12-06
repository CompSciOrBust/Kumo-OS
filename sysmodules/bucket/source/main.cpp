#include "config.hpp"
#include "gcs_credentials.hpp"
#include "gcs_signer.hpp"
#include "server.hpp"
#include "s3_backend.hpp"
#include <curl/curl.h>
#include <mbedtls/platform_time.h>
#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include <psa/crypto_driver_random.h>
#include <mbedtls/platform.h>
#include <switch.h>
#include <cstdio>
#include <cstring>
#include <memory>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(0x1000) static char heap[48 * 1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    if (R_FAILED(smInitialize()))
        svcExitProcess();
}

void __appExit() {
    smExit();
}

void __libnx_exit(int) {
    svcExitProcess();
}

int mbedtls_platform_get_entropy(psa_driver_get_entropy_flags_t flags, size_t *bits, unsigned char *output,
                                 size_t size) {
    *bits = 0;
    if (flags != PSA_DRIVER_GET_ENTROPY_FLAGS_NONE)
        return PSA_ERROR_NOT_SUPPORTED;
    if (R_FAILED(csrngGetRandomBytes(output, size)))
        return PSA_ERROR_INSUFFICIENT_ENTROPY;
    *bits = size * 8;
    return 0;
}

mbedtls_ms_time_t mbedtls_ms_time() {
    return armTicksToNs(armGetSystemTick()) / 1000000;
}
}

namespace {
void Log(const char *message) {
    svcOutputDebugString(message, std::strlen(message));
}

int InitMutex(Mutex *m) {
    mutexInit(m);
    return 0;
}

void FreeMutex(Mutex *) {}

int LockMutex(Mutex *m) {
    mutexLock(m);
    return 0;
}

int UnlockMutex(Mutex *m) {
    mutexUnlock(m);
    return 0;
}

int InitCondition(CondVar *c) {
    condvarInit(c);
    return 0;
}

void FreeCondition(CondVar *) {}

int SignalCondition(CondVar *c) {
    return condvarWakeOne(c);
}

int BroadcastCondition(CondVar *c) {
    return condvarWakeAll(c);
}

int WaitCondition(CondVar *c, Mutex *m) {
    return condvarWait(c, m);
}

bool ReadFile(const char *path, size_t max, std::string &out) {
    FILE *file = std::fopen(path, "rb");
    if (!file)
        return false;
    bool ok = std::fseek(file, 0, SEEK_END) == 0;
    long size = ok ? std::ftell(file) : -1;
    ok = size > 0 && static_cast<size_t>(size) <= max && std::fseek(file, 0, SEEK_SET) == 0;
    if (ok) {
        out.resize(size);
        ok = std::fread(out.data(), 1, size, file) == static_cast<size_t>(size);
    }
    std::fclose(file);
    return ok;
}
} // namespace

int main() {
    if (R_FAILED(fsInitialize())) {
        Log("[bucket] filesystem initialization failed\n");
        return 1;
    }
    FsFileSystem fs{};
    if (R_FAILED(fsOpenBisFileSystem(&fs, FsBisPartitionId_System, "")) ||
        fsdevMountDevice("system", fs) < 0) {
        Log("[bucket] SYSTEM mount failed\n");
        return 1;
    }
    mbedtls_threading_set_alt(InitMutex, FreeMutex, LockMutex, UnlockMutex, InitCondition, FreeCondition,
                              SignalCondition, BroadcastCondition, WaitCondition);
    if (R_FAILED(csrngInitialize()) || R_FAILED(timeInitialize()) || R_FAILED(socketInitializeDefault()) ||
        psa_crypto_init() != PSA_SUCCESS || curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        Log("[bucket] networking, time or cryptography initialization failed\n");
        return 1;
    }

    std::string text;
    bucket::Runtime runtime;
    const char *error = nullptr;
    if (!ReadFile("system:/bucket/config.json", 65536, text) ||
        !bucket::ParseConfig(text.data(), text.size(), runtime.config, error)) {
        Log("[bucket] configuration unavailable or invalid\n");
        return 1;
    }

    for (auto &c : runtime.config.credentials) {
        auto credential = std::make_unique<bucket::RuntimeCredential>();
        credential->name = c.name;
        if (c.type == "ec2_instance" || c.type == "aws_access_key") {
            std::string region;
            for (const auto &b : runtime.config.buckets)
                if (b.credential == c.name)
                    region = b.region;

            if (c.type == "aws_access_key")
                credential->backend = std::make_unique<bucket::s3::Backend>(region, std::move(c.aws));
            else
                credential->backend = std::make_unique<bucket::s3::Backend>(region);
        } else if (c.type == "gce_instance")
            credential->backend = std::make_unique<bucket::gcs::Backend>();
        else {
            bucket::gcs::ServiceAccount account;
            if (!ReadFile(c.path.c_str(), 32768, text) ||
                !bucket::gcs::ParseServiceAccount(text.data(), text.size(), account)) {
                Log("[bucket] credential unavailable or invalid\n");
                return 1;
            }
            std::string validation;
            if (!bucket::gcs::SignJwt(account.private_key, "validation", validation)) {
                Log("[bucket] credential key validation failed\n");
                return 1;
            }
            credential->backend = std::make_unique<bucket::gcs::Backend>(std::move(account));
        }
        runtime.credentials.push_back(std::move(credential));
    }

    for (volatile char &c : text)
        c = 0;

    static kumo::ipc::ObjectServer server({32, 32, 64});
    const Result rc = server.Register({"bucket", 16, &runtime, [](void *p) {
                                           return bucket::OpenRoot(static_cast<bucket::Runtime *>(p));
                                       }});
    if (R_FAILED(rc)) {
        Log("[bucket] service registration failed\n");
        return 1;
    }
    constexpr char ready[] = "[bucket] serving bucket\n";
    svcOutputDebugString(ready, sizeof(ready) - 1);
    return R_FAILED(server.RunConcurrent({4})) ? 1 : 0;
}
