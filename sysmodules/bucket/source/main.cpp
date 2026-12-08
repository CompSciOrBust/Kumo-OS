#include "config.hpp"
#include "server.hpp"
#include <curl/curl.h>
#include <mbedtls/platform_time.h>
#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include <psa/crypto_driver_random.h>
#include <mbedtls/platform.h>
#include <switch.h>
#include <cstring>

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

    bucket::Runtime runtime;
    std::string diagnostic;
    if (!bucket::InitializeRuntime(runtime, diagnostic)) {
        Log(("[bucket] " + diagnostic + "\n").c_str());
        return 1;
    }

    static kumo::ipc::ObjectServer server({32, 32, 64});
    const Result rc = server.Register({bucket::wire::DataService, 16, &runtime, [](void *p) {
                                           return bucket::OpenRoot(static_cast<bucket::Runtime *>(p));
                                       }});
    const Result config = server.Register({bucket::wire::ConfigService, 1, &runtime, [](void *p) {
                                               return bucket::OpenConfigRoot(static_cast<bucket::Runtime *>(p));
                                           }});
    if (R_FAILED(rc) || R_FAILED(config)) {
        Log("[bucket] service registration failed\n");
        return 1;
    }
    constexpr char ready[] = "[bucket] serving bkt:use and bkt:cfg\n";
    svcOutputDebugString(ready, sizeof(ready) - 1);
    return R_FAILED(server.RunConcurrent({4})) ? 1 : 0;
}
