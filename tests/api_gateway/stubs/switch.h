#pragma once
#include <cstdint>
#include <chrono>
#ifdef AGW_TEST_REAL_THREADS
#include <chrono>
#include <mutex>
#include <thread>
#endif
using Result = std::uint32_t;
#define MAKERESULT(module, description) ((module) | ((description) << 9))
#define R_FAILED(result) ((result) != 0)
#define R_SUCCEEDED(result) ((result) == 0)
#define R_VALUE(result) (result)
#define R_MODULE(result) ((result) & 0x1ff)
constexpr int Module_Kernel = 1, KernelError_TimedOut = 2;
struct Service {};
struct Event {};
#ifdef AGW_TEST_REAL_THREADS
struct Mutex { std::mutex value; };
inline void mutexLock(Mutex *mutex) { mutex->value.lock(); }
inline void mutexUnlock(Mutex *mutex) { mutex->value.unlock(); }
using ThreadFunc = void (*)(void *);
struct Thread { ThreadFunc function{}; void *argument{}; std::thread *thread{}; };
inline bool (*thread_create_failure_hook)(ThreadFunc) = nullptr;
inline bool (*thread_start_failure_hook)(ThreadFunc) = nullptr;
inline Result threadCreate(Thread *thread, ThreadFunc function, void *argument, void *, int, int, int) {
    if (thread_create_failure_hook && thread_create_failure_hook(function)) return 1;
    *thread = {function, argument, nullptr}; return 0;
}
inline Result threadStart(Thread *thread) {
    if (thread_start_failure_hook && thread_start_failure_hook(thread->function)) return 1;
    thread->thread = new std::thread(thread->function, thread->argument); return 0;
}
inline void threadWaitForExit(Thread *thread) { thread->thread->join(); }
inline void threadClose(Thread *thread) { delete thread->thread; thread->thread = nullptr; }
inline void svcSleepThread(std::int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }
#else
struct Mutex {};
inline void mutexLock(Mutex *) {}
inline void mutexUnlock(Mutex *) {}
using ThreadFunc = void (*)(void *);
struct Thread { ThreadFunc function{}; void *argument{}; };
inline bool fail_next_thread_create{}, fail_next_thread_start{};
inline Result threadCreate(Thread *thread, ThreadFunc function, void *argument, void *, int, int, int) {
    if (fail_next_thread_create) { fail_next_thread_create = false; return 1; }
    *thread = {function, argument}; return 0;
}
inline Result threadStart(Thread *thread) {
    if (fail_next_thread_start) { fail_next_thread_start = false; return 1; }
    thread->function(thread->argument); return 0;
}
inline void threadWaitForExit(Thread *) {}
inline void threadClose(Thread *) {}
inline void svcSleepThread(std::int64_t) {}
#endif

inline std::uint64_t armGetSystemTick() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
inline std::uint64_t armNsToTicks(std::uint64_t ns) { return ns; }
