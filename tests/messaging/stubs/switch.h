#pragma once
#include "../../bucket/stubs/switch.h"
using u32 = std::uint32_t;
using u8 = std::uint8_t;
#define R_SUCCEEDED(x) ((x) == 0)

inline auto smEncodeName(const char *) {
    return 0;
}

inline auto smGetServiceSessionTipc() {
    return 0;
}

template <class T> int tipcDispatchInOut(int, u32, T, u8 &present) {
    present = 1;
    return 0;
}

inline void svcOutputDebugString(const char *, size_t) {}

#include <mutex>
using Mutex = std::mutex;

struct CondVar {};

struct Thread {};

inline void mutexLock(Mutex *mutex) {
    mutex->lock();
}

inline void mutexUnlock(Mutex *mutex) {
    mutex->unlock();
}

inline bool mutexIsLockedByCurrentThread(Mutex *) {
    return false;
}

inline u64 armGetSystemTick() {
    return 100'000'000'000;
}

inline u64 armTicksToNs(u64 ticks) {
    return ticks;
}
