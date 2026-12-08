#pragma once
#include "../../bucket/stubs/switch.h"

using u32 = std::uint32_t;
using s64 = std::int64_t;
struct Event {};

inline u64 vm_test_clock = 0;
inline u64 armGetSystemTick() { return vm_test_clock; }
inline u64 armTicksToNs(u64 ticks) { return ticks; }
inline void svcSleepThread(s64 ns) { vm_test_clock += ns; }

#include <mutex>
using Mutex = std::mutex;
inline void mutexLock(Mutex *mutex) { mutex->lock(); }
inline void mutexUnlock(Mutex *mutex) { mutex->unlock(); }
inline bool mutexIsLockedByCurrentThread(Mutex *) { return false; }
