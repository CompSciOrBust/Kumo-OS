#include "server.hpp"
#include "../limits.hpp"

#include "connection.hpp"
#include "diagnostics.hpp"
#include "../ipc/server.hpp"

#include <arpa/inet.h>
#include <switch.h>

#include <array>
#include <atomic>
#include <cstring>
#include <limits>

namespace agw::net {
namespace {

using limits::ConnectionsPerWorker;
using limits::WorkerCount;
constexpr unsigned TlsHandshakesPerWorker = 4;

void Log(const char* text) {
    svcOutputDebugString(text, std::strlen(text));
}

struct Handoff {
    int fd{-1};
    http::Listener listener;
    tls::Context* tls{};
    Sequence sequence{};
    Tick accepted{};
};

class Worker {
public:
    bool Start(std::size_t index, std::uint64_t nonce);
    bool Submit(const Handoff& connection);
    void Drain(Tick deadline);
    void Join();
    bool Failed() const { return failed_.load(std::memory_order_relaxed); }

private:
    enum class State { Free, Assigned, Active };
    struct Entry {
        std::atomic<State> state{State::Free};
        Handoff pending;
        Connection connection;
    };
    static void EntryPoint(void* context);
    void Run();
    void Activate();
    void ForceClose();

    std::array<Entry, ConnectionsPerWorker> entries_;
    std::array<WebSocket, 4> web_sockets_;
    std::atomic<unsigned> handshakes_{};
    std::atomic<Tick> stop_at_{};
    std::atomic<bool> failed_{};
    std::size_t index_{};
    std::uint64_t nonce_{};
    Thread thread_{};
    bool running_{};
};

bool Worker::Start(std::size_t index, std::uint64_t nonce) {
    index_ = index;
    nonce_ = nonce;
    constexpr std::size_t stack_size = 64 * 1024;
    if (R_FAILED(threadCreate(&thread_, EntryPoint, this, nullptr, stack_size, 48, -2))) return false;
    if (R_FAILED(threadStart(&thread_))) {
        threadClose(&thread_);
        return false;
    }
    running_ = true;
    return true;
}

bool Worker::Submit(const Handoff& connection) {
    if (connection.tls && handshakes_.load(std::memory_order_relaxed) >= TlsHandshakesPerWorker) return false;
    for (auto& entry : entries_) {
        if (entry.state.load(std::memory_order_acquire) != State::Free) continue;
        if (connection.tls) handshakes_.fetch_add(1, std::memory_order_relaxed);
        entry.pending = connection;
        entry.state.store(State::Assigned, std::memory_order_release);
        return true;
    }
    return false;
}

void Worker::Drain(Tick deadline) {
    stop_at_.store(deadline, std::memory_order_release);
}

void Worker::Join() {
    if (!running_) return;
    threadWaitForExit(&thread_);
    threadClose(&thread_);
    running_ = false;
}

void Worker::EntryPoint(void* context) { static_cast<Worker*>(context)->Run(); }

void Worker::Activate() {
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        auto& entry = entries_[i];
        if (entry.state.load(std::memory_order_acquire) != State::Assigned) continue;
        const auto handoff = entry.pending;
        if (entry.connection.Start(index_ * ConnectionsPerWorker + i, handoff.fd, handoff.listener,
                                   handoff.tls, handoff.sequence, nonce_, handoff.accepted)) {
            entry.state.store(State::Active, std::memory_order_relaxed);
        } else {
            if (handoff.tls) handshakes_.fetch_sub(1, std::memory_order_relaxed);
            entry.state.store(State::Free, std::memory_order_release);
        }
    }
}

void Worker::ForceClose() {
    for (auto& entry : entries_) {
        switch (entry.state.load(std::memory_order_acquire)) {
        case State::Free: continue;
        case State::Assigned: Close(entry.pending.fd); break;
        case State::Active: entry.connection.Shutdown(); break;
        }
        entry.state.store(State::Free, std::memory_order_release);
    }
}

void Worker::Run() {
    std::size_t offset = 0;
    for (;;) {
        const auto stop = stop_at_.load(std::memory_order_acquire);
        if (stop && armGetSystemTick() >= stop) break;
        Activate();
        std::array<pollfd, ConnectionsPerWorker> fds{};
        std::array<std::size_t, ConnectionsPerWorker> active{};
        std::size_t count = 0;
        auto timeout = 10;
        for (std::size_t step = 0; step < entries_.size(); ++step) {
            const auto i = (offset + step) % entries_.size();
            auto& connection = entries_[i].connection;
            if (!connection.Active()) continue;
            if (stop) connection.Drain(armGetSystemTick());
            if (!connection.Active()) {
                entries_[i].state.store(State::Free, std::memory_order_release);
                continue;
            }
            active[count] = i;
            fds[count++] = {connection.Pollable() ? connection.Fd() : -1, connection.Interest(), 0};
            if (connection.Immediate()) timeout = 0;
        }
        if (stop && count == 0) break;
        const auto result = Poll(std::span(fds).first(count), timeout);
        if (result < 0) {
            if (RetryableSocketError()) continue;
            failed_.store(true, std::memory_order_relaxed);
            // Keep ownership until the acceptor has stopped submitting entries.
            while (!stop_at_.load(std::memory_order_acquire)) svcSleepThread(10'000'000);
            break;
        }
        const auto now = armGetSystemTick();
        for (std::size_t i = 0; i < count; ++i) {
            auto& entry = entries_[active[i]];
            auto& connection = entry.connection;
            const auto handshaking = connection.Handshaking();
            connection.Step(now, fds[i].revents, web_sockets_);
            if (handshaking && !connection.Handshaking()) handshakes_.fetch_sub(1, std::memory_order_relaxed);
            if (!connection.Active()) entry.state.store(State::Free, std::memory_order_release);
        }
        offset = (offset + 1) % entries_.size();
    }
    ForceClose();
}

struct Listener {
    http::Listener endpoint;
    int fd{-1};
    tls::Context* tls{};
    bool primary{};
};

bool Open(Listener& listener, const ListenerConfig& config, tls::Context* tls) {
    if (!config.enabled) return true;
    listener.endpoint = {tls ? "https" : "http", config.host.view(), config.port};
    listener.tls = tls;
    listener.primary = config.primary;
    if (listener.primary) return true;
    listener.fd = BindListener(htonl(INADDR_LOOPBACK), config.port);
    return listener.fd >= 0;
}

void RefreshPrimaryListeners(std::array<Listener, 2>& listeners, std::uint32_t previous,
                             std::uint32_t address) {
    for (auto& listener : listeners) {
        if (!listener.primary) continue;
        if (previous != address) {
            Close(listener.fd);
            listener.fd = -1;
        }
        if (address != 0 && listener.fd < 0) {
            listener.fd = BindListener(address, listener.endpoint.port);
        }
    }
}

std::array<Worker, WorkerCount> workers;

bool AcceptReady(const Listener& listener, Sequence& sequence, std::size_t& next_worker) {
    for (unsigned accepted = 0; accepted < 8; ++accepted) {
        const int fd = Accept(listener.fd);
        if (fd < 0) {
            if (DescriptorCapacityError()) {
                // The BSD client shares 128 descriptors between listeners and
                // connections. Its accept queue stays readable at exhaustion;
                // back off until a worker closes a connection.
                svcSleepThread(10'000'000);
                return true;
            }
            return RetryableSocketError();
        }
        if (sequence == std::numeric_limits<Sequence>::max()) {
            Close(fd);
            return false;
        }
        const Handoff connection{fd, listener.endpoint, listener.tls, ++sequence, armGetSystemTick()};
        bool assigned = false;
        for (std::size_t i = 0; i < workers.size(); ++i) {
            const auto index = (next_worker + i) % workers.size();
            if (!workers[index].Submit(connection)) continue;
            next_worker = (index + 1) % workers.size();
            assigned = true;
            break;
        }
        if (!assigned) Close(fd);
    }
    return true;
}

void StopWorkers() {
    const auto deadline = After(armGetSystemTick(), 5);
    for (auto& worker : workers) worker.Drain(deadline);
    for (auto& worker : workers) worker.Join();
}

}

int Run(const Config& config, tls::Context& tls, std::uint64_t nonce) {
    std::array<Listener, 2> listeners{};
    if (!Open(listeners[0], config.http, nullptr) ||
        !Open(listeners[1], config.https, &tls)) {
        for (const auto& listener : listeners) Close(listener.fd);
        Log("[api_gateway] listener bind failed\n");
        return 1;
    }
    for (std::size_t i = 0; i < workers.size(); ++i) {
        if (workers[i].Start(i, nonce)) continue;
        for (const auto& listener : listeners) Close(listener.fd);
        StopWorkers();
        Log("[api_gateway] worker start failed\n");
        return 1;
    }
    if (!ipc::Start()) {
        for (const auto& listener : listeners) Close(listener.fd);
        StopWorkers();
        Log("[api_gateway] could not start agw:ctl\n");
        return 1;
    }

    dispatch::SetServing(true);
    Log("[api_gateway] ready\n");
    Sequence sequence = 0;
    std::size_t next_worker = 0;
    std::size_t listener_offset = 0;
    bool serving = true;
    const bool needs_primary = listeners[0].primary || listeners[1].primary;
    bool nifm_initialized = false;
    std::uint32_t primary_address{};
    Tick next_address_check{};
    while (serving && !ipc::Failed() && !workers[0].Failed() && !workers[1].Failed()) {
        FlushDiagnostics();
        const auto now = armGetSystemTick();
        UpdateNetworkClock(now);
        if (needs_primary && now >= next_address_check) {
            next_address_check = After(now, 1);
            if (!nifm_initialized) {
                nifm_initialized = R_SUCCEEDED(nifmInitialize(NifmServiceType_User));
            }
            std::uint32_t address{};
            if (nifm_initialized && R_FAILED(nifmGetCurrentIpAddress(&address))) address = 0;
            RefreshPrimaryListeners(listeners, primary_address, address);
            primary_address = address;
        }
        std::array<pollfd, 2> fds{};
        for (std::size_t i = 0; i < fds.size(); ++i) fds[i] = {listeners[i].fd, POLLIN, 0};
        const auto result = Poll(fds, 10);
        if (result < 0) {
            if (RetryableSocketError()) continue;
            break;
        }
        for (std::size_t i = 0; i < listeners.size(); ++i) {
            const auto index = (listener_offset + i) % listeners.size();
            const auto ready = fds[index].revents;
            auto& listener = listeners[index];
            if (listener.primary && (ready & (POLLERR | POLLNVAL | POLLHUP))) {
                Close(listener.fd);
                listener.fd = -1;
                continue;
            }
            if ((ready & (POLLERR | POLLNVAL | POLLHUP)) ||
                ((ready & POLLIN) && !AcceptReady(listener, sequence, next_worker))) {
                serving = false;
                break;
            }
        }
        listener_offset = (listener_offset + 1) % listeners.size();
    }

    if (nifm_initialized) nifmExit();
    dispatch::SetServing(false);
    for (const auto& listener : listeners) Close(listener.fd);
    StopWorkers();
    ipc::Stop();
    for (int i = 0; i < 8; ++i) FlushDiagnostics();
    return 1;
}

}
