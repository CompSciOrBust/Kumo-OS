#include "config.hpp"
#include "server.hpp"
#include "s3_backend.hpp"
#include <algorithm>
#include <curl/curl.h>
#include <kumo/cloud/credential_secret.hpp>
#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud/google_auth.hpp>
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

    using namespace kumo::cloud;
    std::string text;
    bucket::Runtime runtime;
    auto settings = MakeConfigSettings();
    const char *error = nullptr;
    std::string invalid_alias;
    if (!ReadFile("system:/bucket/config.json", 65536, text) ||
        !bucket::ParseConfig(text.data(), text.size(), runtime.config, error, &invalid_alias, &settings)) {
        if (!settings.Error().empty())
            Log(("[bucket] " + settings.Error() + "\n").c_str());
        else if (invalid_alias.empty())
            Log("[bucket] configuration unavailable or invalid\n");
        else {
            char message[128];
            std::snprintf(message, sizeof(message), "[bucket] configuration invalid for %s\n",
                          invalid_alias.c_str());
            Log(message);
        }
        return 1;
    }

    const auto first = runtime.config.buckets.begin();
    for (auto current = first; current != runtime.config.buckets.end(); ++current) {
        auto &entry = *current;
        const auto &source = entry.credential;
        const auto prior = std::find_if(first, current, [&](const bucket::BucketConfig &other) {
            return other.credential == source && other.region == entry.region;
        });
        if (prior != current) {
            entry.backend = prior->backend;
            continue;
        }

        auto credential = std::make_unique<bucket::RuntimeCredential>();
        switch (source.type) {
        case CredentialType::Ec2Instance:
            credential->backend = std::make_unique<bucket::s3::Backend>(entry.region);
            break;
        case CredentialType::AwsCredentialsFile:
        case CredentialType::AwsSecretRef: {
            AwsCredentials keys;
            const bool loaded = source.type == CredentialType::AwsSecretRef
                ? LoadAwsSecretCredential(source.alias, source.profile, keys)
                : LoadAwsCredentials(source.path, source.profile, keys);
            if (loaded)
                credential->backend = std::make_unique<bucket::s3::Backend>(entry.region, std::move(keys));
            break;
        }
        case CredentialType::GceInstance:
            credential->backend = std::make_unique<bucket::gcs::Backend>();
            break;
        case CredentialType::GcpServiceAccountFile:
        case CredentialType::GcpSecretRef: {
            ServiceAccount account;
            const bool loaded = source.type == CredentialType::GcpSecretRef
                ? LoadGoogleSecretCredential(source.alias, account)
                : LoadGoogleServiceAccount(source.path, account);
            if (loaded)
                credential->backend = std::make_unique<bucket::gcs::Backend>(std::move(account));
            break;
        }
        }
        if (!credential->backend) {
            char message[128];
            std::snprintf(message, sizeof(message), "[bucket] credential unavailable or invalid for %s\n",
                          entry.name.c_str());
            Log(message);
            return 1;
        }
        entry.backend = runtime.credentials.size();
        runtime.credentials.push_back(std::move(credential));
    }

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
