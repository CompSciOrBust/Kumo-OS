#pragma once
#include "client.hpp"
#include <utility>

namespace agw::sdk {
// Serialize short, synchronous calls made by controller worker threads.
// Do not hold the lock over sleeps, event waits, or application handlers.
// The owner must join all callers before destroying this object.
class LockedClient {
  public:
    LockedClient() = default;
    LockedClient(const LockedClient &) = delete;
    LockedClient &operator=(const LockedClient &) = delete;
    template <class Function> auto Call(Function &&function) {
        mutexLock(&mutex_);
        struct Unlock {
            Mutex *mutex;
            ~Unlock() { mutexUnlock(mutex); }
        } unlock{&mutex_};
        return std::forward<Function>(function)(client_);
    }

  private:
    Mutex mutex_{};
    Client client_{};
};
} // namespace agw::sdk
