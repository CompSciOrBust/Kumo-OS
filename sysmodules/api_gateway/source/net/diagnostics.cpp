#include "diagnostics.hpp"

#include <switch.h>

#include <array>
#include <cstdio>
#include <ctime>
#include <limits>
#include <mutex>

namespace agw::net {
namespace {

std::mutex log_mutex;
std::array<Exchange, 64> log_queue;
std::size_t head{}, count{};
std::uint64_t dropped{};
std::mutex clock_mutex;
dispatch::Tick clock_tick{}, next_clock_check{};
std::uint64_t clock_seconds{};
bool clock_available{};

const char* MethodName(routing::Method method) {
    switch (method) {
    case routing::Method::Get: return "GET";
    case routing::Method::Post: return "POST";
    case routing::Method::Put: return "PUT";
    case routing::Method::Patch: return "PATCH";
    case routing::Method::Delete: return "DELETE";
    default: return "OTHER";
    }
}

void Log(const Exchange& record) {
    std::array<char, 400> line;
    const auto length = std::snprintf(line.data(), line.size(),
        "[api_gateway] {\"id\":\"%s\",\"scheme\":\"%s\",\"method\":\"%s\",\"route\":%u,"
        "\"generation\":%llu,\"status\":%u,\"received\":%llu,\"sent\":%llu,"
        "\"duration_ms\":%llu,\"streamed\":%s,\"complete\":%s,\"close_code\":%u}\n",
        record.request_id.data(), record.secure ? "https" : "http", MethodName(record.method), record.route,
        static_cast<unsigned long long>(record.generation), record.status,
        static_cast<unsigned long long>(record.received), static_cast<unsigned long long>(record.sent),
        static_cast<unsigned long long>(armTicksToNs(record.duration) / 1'000'000),
        record.streamed ? "true" : "false", record.completed ? "true" : "false", record.close_code);
    if (length > 0 && static_cast<std::size_t>(length) < line.size()) svcOutputDebugString(line.data(), length);
}

}

void Record(const Exchange& exchange) {
    std::lock_guard lock(log_mutex);
    if (count == log_queue.size()) {
        ++dropped;
        return;
    }
    log_queue[(head + count++) % log_queue.size()] = exchange;
}

void FlushDiagnostics() {
    std::array<Exchange, 8> batch;
    std::size_t size{};
    std::uint64_t overflow{};
    {
        std::lock_guard lock(log_mutex);
        overflow = dropped;
        dropped = 0;
        while (count && size < batch.size()) {
            batch[size++] = log_queue[head];
            head = (head + 1) % log_queue.size();
            --count;
        }
    }
    for (std::size_t i = 0; i < size; ++i) Log(batch[i]);
    if (overflow) {
        std::array<char, 96> line;
        const auto length = std::snprintf(line.data(), line.size(), "[api_gateway] dropped %llu log records\n",
                                          static_cast<unsigned long long>(overflow));
        if (length > 0 && static_cast<std::size_t>(length) < line.size()) svcOutputDebugString(line.data(), length);
    }
}

void UpdateNetworkClock(dispatch::Tick now) {
    if (now < next_clock_check) return;
    next_clock_check = now + armNsToTicks(10'000'000'000);
    // Query SM without blocking on discovery when the optional service is absent.
    const auto name = smEncodeName("time:u");
    bool present{};
    if (R_FAILED(tipcDispatchInOut(smGetServiceSessionTipc(), 65100, name, present)) || !present ||
        R_FAILED(timeInitialize())) return;
    u64 seconds{};
    const auto result = timeGetCurrentTime(TimeType_NetworkSystemClock, &seconds);
    timeExit();
    if (R_FAILED(result)) return;
    std::lock_guard lock(clock_mutex);
    clock_tick = armGetSystemTick();
    clock_seconds = seconds;
    clock_available = true;
}

std::array<char, 30> HttpDate(dispatch::Tick now) {
    std::array<char, 30> output{};
    std::uint64_t seconds;
    {
        std::lock_guard lock(clock_mutex);
        if (!clock_available) return output;
        const auto elapsed = now > clock_tick ? armTicksToNs(now - clock_tick) / 1'000'000'000 : 0;
        if (clock_seconds > static_cast<std::uint64_t>(std::numeric_limits<std::time_t>::max()) - elapsed)
            return output;
        seconds = clock_seconds + elapsed;
    }
    const auto timestamp = static_cast<std::time_t>(seconds);
    std::tm broken{};
    if (gmtime_r(&timestamp, &broken))
        std::strftime(output.data(), output.size(), "%a, %d %b %Y %H:%M:%S GMT", &broken);
    return output;
}

}
