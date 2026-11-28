#include "server.hpp"
#include "../dispatch/controller.hpp"
#include <array>
#include <atomic>
#include <cstring>
#include <kumo/ipc/process.hpp>
#include <mutex>
#include <switch.h>

namespace agw::ipc {
namespace {
using namespace kumo::ipc;
struct Client {
    Handle handle{INVALID_HANDLE};
    Event event{};
    std::uint64_t id{}, pid{}, generation{}, accepted{};
    bool registered{};
};
std::array<Client, 24> clients;
Handle port = INVALID_HANDLE;
Thread thread{};
std::atomic<bool> stopping{}, failed{};
std::uint64_t next_id{};
std::mutex event_mutex;
::Result result(dispatch::Result r) {
    return r == dispatch::Result::Ok ? 0 : MAKERESULT(490, static_cast<unsigned>(r));
}
std::uint16_t u16(const unsigned char *p) { return p[0] | (unsigned(p[1]) << 8); }
std::uint32_t u32(const unsigned char *p) {
    std::uint32_t x = 0;
    for (int i = 3; i >= 0; i--)
        x = (x << 8) | p[i];
    return x;
}
std::uint64_t u64(const unsigned char *p) {
    std::uint64_t x = 0;
    for (int i = 7; i >= 0; i--)
        x = (x << 8) | p[i];
    return x;
}
void Notify(void *, std::uint64_t id, bool ready) {
    std::lock_guard lock(event_mutex);
    for (auto &c : clients)
        if (c.id == id && eventActive(&c.event)) {
            if (ready)
                eventFire(&c.event);
            else
                eventClear(&c.event);
            break;
        }
}
void close_client(Client &c) {
    if (c.registered)
        dispatch::Withdraw(c.id);
    {
        std::lock_guard lock(event_mutex);
        if (eventActive(&c.event))
            eventClose(&c.event);
        if (c.handle != INVALID_HANDLE)
            svcCloseHandle(c.handle);
        c = {};
        c.handle = INVALID_HANDLE;
    }
}
bool Dispatch(void *context, ConcurrentRequest &req, ConcurrentReply &reply) {
    auto &c = *static_cast<Client *>(context);
    auto &meta = req.input.hipc.meta;
    const auto cmd = req.input.header.command_id;
    if (!meta.send_pid || req.copy_count || req.move_count || meta.num_send_statics ||
        meta.num_recv_statics || meta.num_exch_buffers || req.input.domain)
        return false;
    if (c.pid && req.input.hipc.pid != c.pid) {
        reply.result = result(dispatch::Result::PermissionDenied);
        return true;
    }
    const unsigned sizes[] = {0, 8, 8, 16, 16, 8, 16, 24, 24, 24, 16, 16, 24, 16, 16};
    if (cmd > 14) {
        reply.result = MAKERESULT(Module_Kernel, KernelError_NotImplemented);
        return true;
    }
    if (req.input.data_size < sizes[cmd] || meta.num_data_words != (32 + sizes[cmd] + 3) / 4)
        return false;
    unsigned ins = (cmd == 1 || cmd == 3 || cmd == 8 || cmd == 9 || cmd == 10 || cmd == 11) ? 1 : 0;
    unsigned outs = (cmd == 2 || cmd == 6 || cmd == 13) ? 1 : 0;
    // Empty WebSocket message/reason has no descriptor.
    if ((cmd == 8 || cmd == 9) && meta.num_send_buffers == 0)
        ins = 0;
    if (meta.num_send_buffers != ins || meta.num_recv_buffers != outs)
        return false;
    std::span<const std::byte> input;
    std::span<std::byte> output;
    if (ins) {
        auto &d = req.input.hipc.data.send_buffers[0];
        if (d.mode != HipcBufferMode_Normal)
            return false;
        input = {static_cast<const std::byte *>(hipcGetBufferAddress(&d)), hipcGetBufferSize(&d)};
    }
    if (outs) {
        auto &d = req.input.hipc.data.recv_buffers[0];
        if (d.mode != HipcBufferMode_Normal)
            return false;
        output = {static_cast<std::byte *>(hipcGetBufferAddress(&d)), hipcGetBufferSize(&d)};
    }
    auto *p = req.data;
    auto now = armGetSystemTick();
    auto pid = req.input.hipc.pid;
    auto gen = cmd >= 2 ? u64(p) : 0;
    dispatch::Result r = dispatch::Result::Ok;
    switch (cmd) {
    case 0: {
        std::uint32_t version = 1;
        reply.Write(version);
        return true;
    }
    case 1: {
        if (c.registered) {
            r = dispatch::Result::AlreadyRegistered;
            break;
        }
        if (u16(p) != 1 || u16(p + 2) != 0) {
            r = dispatch::Result::UnsupportedVersion;
            break;
        }
        auto count = u16(p + 4);
        if (u16(p + 6) || !count || count > MaxRoutesPerController || input.size() != count * 144u) {
            r = dispatch::Result::InvalidArgument;
            break;
        }
        std::array<routing::Route, MaxRoutesPerController> routes{};
        bool valid = true;
        for (unsigned i = 0; i < count; i++) {
            auto *b = reinterpret_cast<const unsigned char *>(input.data() + i * 144);
            auto size = b[5];
            if (!size || size > 128 || b[7] > 1) {
                valid = false;
                break;
            }
            for (unsigned j = size; j < 128; j++)
                if (b[8 + j])
                    valid = false;
            routes[i] = {u32(b),
                         static_cast<routing::Method>(b[4]),
                         static_cast<routing::Kind>(b[6]),
                         {reinterpret_cast<const char *>(b + 8), size},
                         u64(b + 136), b[7] == 1};
        }
        if (!valid) {
            r = dispatch::Result::InvalidArgument;
            break;
        }
        if (R_FAILED([&] {
                std::lock_guard lock(event_mutex);
                return eventCreate(&c.event, false);
            }())) {
            r = dispatch::Result::Unavailable;
            break;
        }
        auto reg = dispatch::Register(c.id, pid, {routes.data(), count});
        r = reg.result;
        if (r == dispatch::Result::Ok) {
            c.pid = pid;
            c.generation = reg.generation;
            c.registered = true;
            reply.Write(reg.generation);
            reply.copy_handle = c.event.revent;
        } else {
            std::lock_guard lock(event_mutex);
            eventClose(&c.event);
        }
        break;
    }
    case 2:
    case 6: {
        if (output.size() < (cmd == 2 ? 74 * 1024 : 17 * 1024)) {
            r = dispatch::Result::InvalidArgument;
            break;
        }
        auto cr = dispatch::Claim(c.id, pid, gen, now, output, cmd == 6, cmd == 6 ? u64(p + 8) : 0);
        r = cr.result;
        if (r == dispatch::Result::Ok) {
            auto bytes = static_cast<std::uint32_t>(cr.bytes);
            reply.Write(bytes);
        }
        break;
    }
    case 3:
        r = dispatch::Complete(c.id, pid, gen, u64(p + 8), now, input);
        break;
    case 4: {
        bool cancelled = false;
        r = dispatch::CheckClaim(c.id, pid, gen, u64(p + 8), now, cancelled);
        if (r == dispatch::Result::Ok) {
            std::uint32_t state = cancelled;
            reply.Write(state);
        }
        break;
    }
    case 5:
        r = dispatch::Unregister(c.id, pid, gen);
        if (r == dispatch::Result::Ok) {
            c.registered = false;
            std::lock_guard lock(event_mutex);
            eventClose(&c.event);
        }
        break;
    case 7:
        if (u32(p + 20) || u32(p + 16) > 1)
            r = dispatch::Result::InvalidArgument;
        else
            r = dispatch::ResolveWebSocket(c.id, pid, gen, u64(p + 8), now, u32(p + 16) == 0);
        break;
    case 8:
        if (p[17] || p[18] || p[19] || u32(p + 20) != input.size() || (input.empty() && ins))
            r = dispatch::Result::InvalidArgument;
        else
            r = dispatch::SendWebSocket(c.id, pid, gen, u64(p + 8), p[16], input);
        break;
    case 9:
        if (u32(p + 20) || u16(p + 18) != input.size() || (input.empty() && ins))
            r = dispatch::Result::InvalidArgument;
        else
            r = dispatch::CloseWebSocket(c.id, pid, gen, u64(p + 8), u16(p + 16), input);
        break;
    case 10:
        r = dispatch::BeginStream(c.id, pid, gen, u64(p + 8), now, input);
        break;
    case 11:
        r = dispatch::WriteStream(c.id, pid, gen, u64(p + 8), now, input);
        break;
    case 14:
        r = dispatch::AbandonInput(c.id, pid, gen, u64(p + 8), now);
        break;
    case 13: {
        bool end = false;
        auto cr = dispatch::ReadInput(c.id, pid, gen, u64(p + 8), now, output, end);
        r = cr.result;
        if (r == dispatch::Result::Ok) {
            struct { std::uint32_t size, end; } out{static_cast<std::uint32_t>(cr.bytes), end};
            reply.Write(out);
        }
        break;
    }
    case 12:
        if (u32(p + 20) || u32(p + 16) > 1)
            r = dispatch::Result::InvalidArgument;
        else
            r = dispatch::EndStream(c.id, pid, gen, u64(p + 8), now, u32(p + 16) == 1);
        break;
    }
    reply.result = result(r);
    return true;
}
void Run(void *) {
    Handle reply = INVALID_HANDLE;
    for (;;) {
        if (stopping.load())
            break;
        std::array<Handle, 25> handles{};
        std::array<Client *, 25> mapping{};
        handles[0] = port;
        int count = 1;
        for (auto &c : clients)
            if (c.handle != INVALID_HANDLE) {
                handles[count] = c.handle;
                mapping[count++] = &c;
            }
        s32 selected = -1;
        auto target = reply;
        Result rc = svcReplyAndReceive(&selected, handles.data(), count, target, 10'000'000);
        reply = INVALID_HANDLE;
        if (R_FAILED(rc) && selected < 0 && target != INVALID_HANDLE &&
            R_VALUE(rc) != MAKERESULT(Module_Kernel, KernelError_TimedOut)) {
            for (auto &c : clients)
                if (c.handle == target) {
                    close_client(c);
                    break;
                }
        }
        if (R_SUCCEEDED(rc) && selected == 0) {
            Handle h = INVALID_HANDLE;
            if (R_SUCCEEDED(svcAcceptSession(&h, port))) {
                Client *free = nullptr;
                for (auto &c : clients)
                    if (c.handle == INVALID_HANDLE) {
                        free = &c;
                        break;
                    }
                if (!free)
                    svcCloseHandle(h);
                else {
                    if (next_id == UINT64_MAX)
                        __builtin_trap();
                    free->handle = h;
                    {
                        std::lock_guard lock(event_mutex);
                        free->id = ++next_id;
                    }
                    free->accepted = armGetSystemTick();
                }
            }
        } else if (selected > 0 && selected < count) {
            auto &c = *mapping[selected];
            if (R_FAILED(rc))
                close_client(c);
            else {
                Handle moved = INVALID_HANDLE;
                if (ProcessMessage(
                        &c, Dispatch,
                        [](Handle *) -> Result {
                            return MAKERESULT(Module_Kernel, KernelError_NotImplemented);
                        },
                        moved))
                    reply = c.handle;
                else
                    close_client(c);
            }
        } else if (R_FAILED(rc) && R_VALUE(rc) != MAKERESULT(Module_Kernel, KernelError_TimedOut) &&
                   target == INVALID_HANDLE) {
            failed.store(true);
            break;
        }
        auto now = armGetSystemTick();
        for (auto &c : clients)
            if (c.handle != INVALID_HANDLE && !c.registered &&
                now - c.accepted >= armNsToTicks(5'000'000'000ULL))
                close_client(c);
    }
    for (auto &c : clients)
        if (c.handle != INVALID_HANDLE)
            close_client(c);
}
} // namespace
bool Start() {
    stopping.store(false);
    failed.store(false);
    next_id = 0;
    for (auto &c : clients) {
        c = {};
        c.handle = INVALID_HANDLE;
    }
    if (R_FAILED(smRegisterService(&port, smEncodeName("agw:ctl"), false, 24)))
        return false;
    dispatch::Initialize(Notify, nullptr, armNsToTicks(10'000'000'000ULL));
    if (R_FAILED(threadCreate(&thread, Run, nullptr, nullptr, 0x10000, 45, -2))) {
        smUnregisterService(smEncodeName("agw:ctl"));
        svcCloseHandle(port);
        port = INVALID_HANDLE;
        return false;
    }
    if (R_FAILED(threadStart(&thread))) {
        threadClose(&thread);
        smUnregisterService(smEncodeName("agw:ctl"));
        svcCloseHandle(port);
        port = INVALID_HANDLE;
        return false;
    }
    return true;
}
bool Failed() { return failed.load(); }
void Stop() {
    stopping.store(true);
    if (port == INVALID_HANDLE)
        return;
    threadWaitForExit(&thread);
    threadClose(&thread);
    smUnregisterService(smEncodeName("agw:ctl"));
    svcCloseHandle(port);
    port = INVALID_HANDLE;
}
} // namespace agw::ipc
