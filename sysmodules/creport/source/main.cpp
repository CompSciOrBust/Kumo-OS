#include <switch.h>
#include <kumo/cloud_metadata.h>
#include <kumo/log.h>
#include "modules.hpp"

#include <algorithm>
#include <rapidjson/memorystream.h>
#include <rapidjson/prettywriter.h>
#include <string_view>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr u32 NoDebugEvent = KERNELRESULT(OutOfDebugEvents);
constexpr char SystemDevice[] = "system:";
constexpr char ReportDirectory[] = "system:/crash_reports";

struct ReportBuffer {
    using Ch = char;
    char data[64 * 1024];
    size_t size = 0;
    bool overflow = false;

    void Put(char ch) {
        if (size < sizeof(data)) data[size++] = ch;
        else overflow = true;
    }
    void Flush() {}
};

// One crash is processed at a time. Keep the bounded output off the crash worker's stack.
ReportBuffer report_buffer;
using Json = rapidjson::PrettyWriter<ReportBuffer>;

void Text(Json &json, const char *key, std::string_view value) {
    json.Key(key);
    rapidjson::MemoryStream input(value.empty() ? "" : value.data(), value.size());
    while (input.Tell() < value.size()) {
        unsigned codepoint;
        if (!rapidjson::UTF8<>::Decode(input, &codepoint)) {
            json.Null();
            return;
        }
    }
    if (value.empty()) json.Null();
    else json.String(value.data(), value.size());
}

void Hex(Json &json, const char *key, u64 value) {
    char text[19];
    std::snprintf(text, sizeof(text), "0x%" PRIx64, value);
    json.Key(key);
    json.String(text);
}


void LogResult(const char *operation, Result rc) {
    char message[128];
    std::snprintf(message, sizeof(message), "[creport] %s failed (0x%x)\n", operation, rc);
    logWrite(message, std::strlen(message));
}

constexpr size_t MetadataTextCapacity = 1025; // cld:meta's limit plus a terminator.
constexpr size_t InstanceTypeCapacity = 128; // Same short name as vm:use.

struct ReportContext {
    u64 time_tick;
    s64 unix_seconds;
    char instance_id[MetadataTextCapacity];
    char instance_name[MetadataTextCapacity];
    char instance_type[InstanceTypeCapacity];
};

Mutex context_mutex;
ReportContext report_context{};

bool HasService(const char *name) {
    constexpr u32 AtmosphereHasService = 65100;
    u8 present = 0;
    const auto encoded = smEncodeName(name);
    return R_SUCCEEDED(tipcDispatchInOut(smGetServiceSessionTipc(), AtmosphereHasService,
                                        encoded, present)) && present != 0;
}

Result ReadUserClock(s64 &seconds) {
    Service time{}, clock{};
    Result rc = smGetService(&time, "time:u");
    if (R_FAILED(rc)) return rc;

    // Open only the standard user clock and get its current Unix time.
    rc = serviceDispatch(&time, 0, .out_num_objects = 1, .out_objects = &clock);
    if (R_SUCCEEDED(rc)) {
        rc = serviceDispatchOut(&clock, 0, seconds);
        serviceClose(&clock);
    }
    serviceClose(&time);
    return rc;
}

void SampleTime(void *) {
    for (;;) {
        s64 seconds = 0;
        if (HasService("time:u") && R_SUCCEEDED(ReadUserClock(seconds))) {
            const u64 tick = svcGetSystemTick();
            mutexLock(&context_mutex);
            report_context.time_tick = tick;
            report_context.unix_seconds = seconds;
            mutexUnlock(&context_mutex);
        }
        svcSleepThread(1'000'000'000);
    }
}

template <size_t Capacity>
bool FetchMetadataField(CloudMetadataField field, char (&destination)[Capacity]) {
    char value[Capacity]{};
    CloudMetadataOutput result{};
    const bool valid =
        R_SUCCEEDED(cloudMetadataGetField(field, value, sizeof(value) - 1, &result)) &&
        result.bytes_written != 0 &&
        std::all_of(value, value + result.bytes_written, [](unsigned char c) {
            return c >= 0x20 && c != 0x7f;
        }) &&
        std::any_of(value, value + result.bytes_written, [](char c) { return c != ' '; });
    const size_t length = valid ? result.bytes_written : 0;
    mutexLock(&context_mutex);
    std::memcpy(destination, value, length);
    destination[length] = '\0';
    mutexUnlock(&context_mutex);
    return valid;
}

void FetchInstanceMetadata(void *) {
    constexpr unsigned MaxDelaySeconds = 60;
    unsigned delay_seconds = 2;
    bool have_id = false;
    bool have_type = false;
    for (;;) {
        bool have_name = false;
        if (HasService("cld:meta")) {
            if (!have_id) have_id = FetchMetadataField(CloudMetadataInstanceId, report_context.instance_id);
            have_name = FetchMetadataField(CloudMetadataInstanceName, report_context.instance_name);
            if (!have_type) have_type = FetchMetadataField(CloudMetadataInstanceType, report_context.instance_type);
        } else {
            mutexLock(&context_mutex);
            report_context.instance_name[0] = '\0';
            mutexUnlock(&context_mutex);
        }
        // EC2's Name tag can appear, change or disappear during the life of the guest.
        const bool complete = have_id && have_name && have_type;
        svcSleepThread(1'000'000'000LL * (complete ? MaxDelaySeconds : delay_seconds));
        delay_seconds = complete ? 2 : std::min(MaxDelaySeconds, delay_seconds * 2);
    }
}

void StartContextWorker(Thread &thread, ThreadFunc entry, const char *name) {
    Result rc = threadCreate(&thread, entry, nullptr, nullptr, 0x4000, 50, -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&thread);
        if (R_FAILED(rc)) threadClose(&thread);
    }
    if (R_FAILED(rc)) LogResult(name, rc);
}

void WriteEnvironment(Json &json, u64 tick, const ReportContext &context) {
    json.Key("environment");
    json.StartObject();
    if (context.time_tick != 0 && tick >= context.time_tick) {
        const u64 elapsed = armTicksToNs(tick - context.time_tick);
        // Avoid extrapolating from an old sample if time:u stops responding.
        const s64 delta = elapsed / 1'000'000'000;
        if (elapsed <= 5'000'000'000 && context.unix_seconds <= INT64_MAX - delta) {
            const time_t seconds = context.unix_seconds + delta;
            std::tm utc{};
            char timestamp[32];
            if (gmtime_r(&seconds, &utc) &&
                std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc))
                Text(json, "system_time_utc", timestamp);
        }
    }
    if (context.instance_id[0]) Text(json, "cloud_instance_id", context.instance_id);
    if (context.instance_name[0]) Text(json, "cloud_instance_name", context.instance_name);
    if (context.instance_type[0]) Text(json, "cloud_instance_type", context.instance_type);
    json.EndObject();
}

constexpr size_t MaxFrames = 24;
constexpr size_t MaxOtherThreads = 16;
constexpr u32 Is64Bit = BIT(0); // CreateProcessFlags

struct ThreadSummary {
    u64 id;
    u64 state;
    creport::Address address;
    bool has_state;
    bool has_pc;
};

struct Crash {
    DebugEventInfo process{};
    DebugEventInfo exception{};
    ThreadContext context{};
    creport::Modules modules;
    creport::Address frames[MaxFrames]{};
    ThreadSummary other_threads[MaxOtherThreads]{};
    const char *unwind_stop = "context_unavailable";
    size_t frame_count = 0;
    size_t other_thread_count = 0;
    Result thread_list_result = 0;
    bool other_threads_truncated = false;
    bool has_process = false;
    bool has_exception = false;
    bool has_context = false;
};

bool IsAArch64(const Crash &crash) {
    return (crash.process.info.create_process.flags & Is64Bit) != 0;
}

u64 ProgramCounter(const Crash &crash, const ThreadContext &context) {
    return IsAArch64(crash) ? context.pc.x : context.pc.r;
}

const char *ExceptionName(u32 type) {
    switch (type) {
        case DebugException_UndefinedInstruction: return "undefined instruction";
        case DebugException_InstructionAbort: return "instruction abort";
        case DebugException_DataAbort: return "data abort";
        case DebugException_AlignmentFault: return "alignment fault";
        case DebugException_BreakPoint: return "breakpoint";
        case DebugException_UserBreak: return "user break";
        case DebugException_UndefinedSystemCall: return "undefined system call";
        case DebugException_MemorySystemError: return "memory system error";
        default: return "unknown";
    }
}

void WriteException(Json &json, const Crash &crash) {
    json.Key("exception");
    json.StartObject();
    Text(json, "status", crash.has_exception ? "captured" : "unavailable");
    if (crash.has_exception) {
        const auto &event = crash.exception;
        const auto &exception = event.info.exception;
        Hex(json, "thread_id", event.thread_id);
        Text(json, "type", ExceptionName(exception.type));
        json.Key("type_code");
        json.Uint(exception.type);
        Hex(json, "event_address", reinterpret_cast<uintptr_t>(exception.address));
        switch (exception.type) {
            case DebugException_InstructionAbort:
            case DebugException_DataAbort:
            case DebugException_AlignmentFault:
                // Mesosphere puts FAR in the common exception address for these faults.
                Hex(json, "fault_address", reinterpret_cast<uintptr_t>(exception.address));
                break;
            case DebugException_UndefinedInstruction:
                Hex(json, "instruction", exception.specific.undefined_instruction.insn);
                break;
            case DebugException_UndefinedSystemCall:
                Hex(json, "syscall", exception.specific.undefined_system_call.id);
                break;
            case DebugException_UserBreak: {
                const auto &info = exception.specific.user_break;
                Hex(json, "break_reason", info.break_reason);
                Hex(json, "break_buffer", reinterpret_cast<uintptr_t>(info.address));
                Hex(json, "break_size", info.size);
                break;
            }
            case DebugException_BreakPoint:
                json.Key("breakpoint_type");
                json.Uint(exception.specific.break_point.type);
                break;
        }
    }
    json.EndObject();
}

void WriteRegisters(Json &json, const Crash &crash) {
    json.Key("registers");
    json.StartObject();
    if (!crash.has_context) {
        Text(json, "status", "unavailable");
        json.EndObject();
        return;
    }

    const auto &context = crash.context;
    const bool aarch64 = IsAArch64(crash);
    // Only the argument registers are guaranteed in the kernel's user-break SVC context.
    const bool user_break = crash.exception.info.exception.type == DebugException_UserBreak;
    Text(json, "status", user_break ? "partial" : "captured");
    Hex(json, "pc", ProgramCounter(crash, context));
    if (aarch64) {
        Hex(json, "lr", context.lr);
        Hex(json, "sp", context.sp);
        Hex(json, "fp", context.fp);
        Hex(json, "pstate", context.psr);
    } else {
        Hex(json, "lr", context.cpu_gprs[14].r);
        Hex(json, "sp", context.cpu_gprs[13].r);
        Hex(json, "cpsr", context.psr);
    }

    json.Key("general");
    json.StartObject();
    const unsigned count = user_break ? 8 : (aarch64 ? 29 : 13);
    for (unsigned i = 0; i < count; ++i) {
        char reg[4];
        std::snprintf(reg, sizeof(reg), "%c%u", aarch64 ? 'x' : 'r', i);
        Hex(json, reg, aarch64 ? context.cpu_gprs[i].x : context.cpu_gprs[i].r);
    }
    json.EndObject();
    json.EndObject();
}

const char *Unwind(Handle debug, Crash &crash) {
    const auto &context = crash.context;
    const u64 pc = ProgramCounter(crash, context);
    crash.frames[crash.frame_count++] = {.pc = pc, .module = crash.modules.Find(debug, pc), .symbol_offset = 0, .symbol = {}};

    if (!IsAArch64(crash)) return "unsupported_architecture";
    if (context.fp == 0) return "end_of_chain";

    MemoryInfo stack{};
    u32 page_info = 0;
    if (R_FAILED(svcQueryDebugProcessMemory(&stack, &page_info, debug, context.sp)) ||
        (stack.perm & Perm_R) == 0) return "stack_mapping_unavailable";

    struct FrameRecord { u64 previous_fp; u64 return_address; };
    const u64 stack_end = stack.addr + stack.size;
    u64 fp = context.fp;
    while (crash.frame_count < MaxFrames) {
        if ((fp & 15) != 0) return "misaligned_frame_pointer";
        if (fp < context.sp || fp >= stack_end || stack_end - fp < sizeof(FrameRecord))
            return "frame_outside_stack";

        FrameRecord record{};
        if (R_FAILED(svcReadDebugProcessMemory(&record, debug, fp, sizeof(record))))
            return "frame_unreadable";
        if (record.previous_fp == 0 && record.return_address == 0) return "end_of_chain";
        if (record.return_address < 4 || (record.return_address & 3) != 0)
            return "invalid_return_address";

        // AArch64 BL/BLR saves the following instruction. Symbolize the call site.
        const u64 address = record.return_address - 4;
        const auto *code = crash.modules.Find(debug, address);
        if (!code) return "return_address_not_resolved";
        crash.frames[crash.frame_count++] = {.pc = address, .module = code, .symbol_offset = 0, .symbol = {}};

        if (record.previous_fp == 0) return "end_of_chain";
        if (record.previous_fp <= fp) return "non_increasing_frame_pointer";
        fp = record.previous_fp;
    }
    return "frame_limit";
}

void CaptureOtherThreads(Handle debug, Crash &crash) {
    constexpr s32 MaxIds = MaxOtherThreads + 1; // Allow room for the faulting thread.
    u64 ids[MaxIds];
    s32 total = 0;
    crash.thread_list_result = svcGetThreadList(&total, ids, MaxIds, debug);
    if (R_FAILED(crash.thread_list_result)) return;

    const s32 copied = std::min(total, MaxIds);
    crash.other_threads_truncated = total > copied;
    for (s32 i = 0; i < copied; ++i) {
        if (ids[i] == crash.exception.thread_id) continue;
        if (crash.other_thread_count == MaxOtherThreads) {
            crash.other_threads_truncated = true;
            break;
        }

        auto &thread = crash.other_threads[crash.other_thread_count++];
        thread.id = ids[i];
        u32 suspend_flags = 0;
        // State is the 64-bit reply. The 32-bit reply contains suspend flags.
        thread.has_state = R_SUCCEEDED(svcGetDebugThreadParam(
            &thread.state, &suspend_flags, debug, thread.id, DebugThreadParam_State));
        ThreadContext context{};
        thread.has_pc = R_SUCCEEDED(svcGetDebugThreadContext(
            &context, debug, thread.id, RegisterGroup_CpuSprs));
        if (thread.has_pc) {
            thread.address.pc = ProgramCounter(crash, context);
            thread.address.module = crash.modules.Find(debug, thread.address.pc);
        }
    }
}

Result Capture(Handle debug, Crash &crash) {
    // An attach queues process/thread metadata and the saved exception.
    for (unsigned i = 0; i < 128; ++i) {
        DebugEventInfo event{};
        const Result rc = svcGetDebugEvent(&event, debug);
        if (R_FAILED(rc)) {
            return rc;
        }
        if (event.type == DebugEventType_CreateProcess) {
            crash.process = event;
            crash.has_process = true;
        } else if (event.type == DebugEventType_Exception && event.thread_id != 0 &&
                   event.info.exception.type != DebugException_DebuggerAttached &&
                   event.info.exception.type != DebugException_DebuggerBreak) {
            crash.exception = event;
            crash.has_exception = true;
            break;
        }
    }
    if (!crash.has_process || !crash.has_exception) return NoDebugEvent;

    const Result rc = svcGetDebugThreadContext(&crash.context, debug, crash.exception.thread_id,
                                               RegisterGroup_CpuAll);
    if (R_SUCCEEDED(rc)) {
        crash.has_context = true;
        crash.unwind_stop = Unwind(debug, crash);
    }
    CaptureOtherThreads(debug, crash);
    creport::Address *addresses[MaxFrames + MaxOtherThreads];
    size_t count = 0;
    for (size_t i = 0; i < crash.frame_count; ++i) addresses[count++] = &crash.frames[i];
    for (size_t i = 0; i < crash.other_thread_count; ++i) {
        auto &thread = crash.other_threads[i];
        if (thread.has_pc) addresses[count++] = &thread.address;
    }
    crash.modules.Capture(debug, IsAArch64(crash), {addresses, count});
    return rc;
}

const char *ThreadStateName(u64 state) {
    // DebugThreadParam_State values defined by Mesosphere's ThreadState ABI.
    switch (state) {
        case 0: return "waiting";
        case 1: return "runnable";
        case 4: return "terminated";
        case 5: return "initializing";
        default: return "unknown";
    }
}

void WriteAddress(Json &json, const creport::Address &address) {
    json.StartObject();
    Hex(json, "pc", address.pc);
    if (address.module) {
        const auto &module = *address.module;
        Hex(json, "module_base", module.base);
        Hex(json, "module_offset", address.pc - module.base);
        Text(json, "build_id", module.build_id);
        Text(json, "module_name", module.name);
    }
    if (address.symbol[0]) {
        Text(json, "symbol", address.symbol);
        Hex(json, "symbol_offset", address.symbol_offset);
    }
    json.EndObject();
}

void WriteUnwind(Json &json, const Crash &crash) {
    json.Key("unwind");
    json.StartObject();
    const std::string_view reason(crash.unwind_stop);
    const char *status = "partial";
    if (!crash.has_context) status = "unavailable";
    else if (!IsAArch64(crash)) status = "unsupported";
    else if (reason == "end_of_chain") status = "captured";
    else if (reason == "frame_limit") status = "truncated";
    Text(json, "status", status);
    Text(json, "stop_reason", reason);
    json.Key("frames");
    json.StartArray();
    for (size_t i = 0; i < crash.frame_count; ++i) WriteAddress(json, crash.frames[i]);
    json.EndArray();
    json.EndObject();
}

void WriteModules(Json &json, const Crash &crash) {
    json.Key("modules");
    json.StartObject();
    const auto modules = crash.modules.Get();
    const bool inspected = crash.has_process && crash.has_exception;
    const bool incomplete = crash.modules.IsIncomplete();
    Text(json, "status", !inspected || (incomplete && modules.empty()) ? "unavailable" :
                         incomplete ? "partial" : "captured");
    Text(json, "metadata", !inspected ? "unavailable" : IsAArch64(crash) ? "aarch64" : "unsupported");
    json.Key("items");
    json.StartArray();
    for (const auto &module : modules) {
        json.StartObject();
        Hex(json, "base", module.base);
        Hex(json, "size", module.size);
        Text(json, "name", module.name);
        Text(json, "build_id", module.build_id);
        json.EndObject();
    }
    json.EndArray();
    json.EndObject();
}

void WriteOtherThreads(Json &json, const Crash &crash) {
    json.Key("other_threads");
    json.StartObject();
    const bool inspected = crash.has_exception && crash.has_process;
    const bool available = inspected && R_SUCCEEDED(crash.thread_list_result);
    const auto end = crash.other_threads + crash.other_thread_count;
    const bool partial = std::any_of(crash.other_threads, end, [](const ThreadSummary &thread) {
        return !thread.has_pc || !thread.has_state;
    });
    Text(json, "status", !available ? "unavailable" :
                         crash.other_threads_truncated ? "truncated" : partial ? "partial" : "captured");
    if (inspected) Hex(json, "list_result", crash.thread_list_result);
    json.Key("items");
    json.StartArray();
    for (auto thread = crash.other_threads; thread != end; ++thread) {
        json.StartObject();
        Hex(json, "thread_id", thread->id);
        Text(json, "state", thread->has_state ? ThreadStateName(thread->state) : "");
        json.Key("address");
        if (thread->has_pc) WriteAddress(json, thread->address);
        else json.Null();
        json.EndObject();
    }
    json.EndArray();
    json.EndObject();
}

void WriteReport(const char *id, u64 pid, u64 tick, const ReportContext &context, const Crash &crash,
                 Result attached, Result captured, Result terminated) {
    report_buffer.size = 0;
    report_buffer.overflow = false;
    Json json(report_buffer);
    json.SetIndent(' ', 2);
    json.StartObject();
    json.Key("schema_version");
    json.Uint(1);
    Text(json, "report_id", id);
    Hex(json, "tick", tick);
    json.Key("process");
    json.StartObject();
    Text(json, "status", crash.has_process ? "captured" : "unavailable");
    Hex(json, "pid", pid);
    if (crash.has_process) {
        const auto &process = crash.process.info.create_process;
        Hex(json, "program_id", process.program_id);
        Text(json, "name", {process.name, strnlen(process.name, sizeof(process.name))});
        Text(json, "architecture", IsAArch64(crash) ? "aarch64" : "aarch32");
    }
    json.EndObject();
    json.Key("results");
    json.StartObject();
    Hex(json, "attach", attached);
    Hex(json, "capture", captured);
    Hex(json, "terminate", terminated);
    json.EndObject();
    WriteEnvironment(json, tick, context);
    WriteException(json, crash);
    WriteRegisters(json, crash);
    WriteUnwind(json, crash);
    WriteModules(json, crash);
    WriteOtherThreads(json, crash);
    json.EndObject();
    report_buffer.Put('\n');
}

bool WriteAll(int fd, const char *data, size_t size) {
    while (size != 0) {
        const ssize_t count = write(fd, data, size);
        if (count < 0 && errno == EINTR) continue;
        if (count == 0) errno = EIO;
        if (count <= 0) return false;
        data += count;
        size -= count;
    }
    return true;
}

void SaveReport(u64 pid, u64 tick, const ReportContext &context, const Crash &crash,
                Result attached, Result captured, Result terminated) {
    if (mkdir(ReportDirectory, 0755) < 0 && errno != EEXIST) {
        LogResult("create report directory (errno)", errno);
        return;
    }
    FsFileSystem *system = fsdevGetDeviceFileSystem("system");
    if (!system) {
        constexpr char message[] = "[creport] SYSTEM mount unavailable when saving report\n";
        logWrite(message, sizeof(message) - 1);
        return;
    }

    for (unsigned suffix = 0; suffix < 100; ++suffix) {
        char id[40];
        std::snprintf(id, sizeof(id), "%016" PRIx64 "-%016" PRIx64 "-%02u", tick, pid, suffix);
        char path[128], temporary[128];
        std::snprintf(path, sizeof(path), "%s/%s.json", ReportDirectory, id);
        std::snprintf(temporary, sizeof(temporary), "%s/%s.tmp", ReportDirectory, id);
        struct stat existing{};
        if (stat(path, &existing) == 0) continue;
        if (errno != ENOENT) {
            LogResult("check report path (errno)", errno);
            return;
        }

        WriteReport(id, pid, tick, context, crash, attached, captured, terminated);
        if (report_buffer.overflow) {
            constexpr char message[] = "[creport] JSON report exceeded its size limit\n";
            logWrite(message, sizeof(message) - 1);
            return;
        }
        const int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            LogResult("open temporary report (errno)", errno);
            return;
        }

        int io_error = 0;
        if (!WriteAll(fd, report_buffer.data, report_buffer.size) || fsync(fd) < 0)
            io_error = errno;
        if (close(fd) < 0 && io_error == 0) io_error = errno;
        if (io_error) {
            unlink(temporary);
            LogResult("write, flush or close temporary report (errno)", io_error);
            return;
        }

        // Use FS rename directly so an existing destination cannot be replaced.
        const Result rc = fsFsRenameFile(system, temporary + sizeof(SystemDevice) - 1,
                                        path + sizeof(SystemDevice) - 1);
        if (R_FAILED(rc)) {
            unlink(temporary);
            if (rc == MAKERESULT(2, 2)) continue; // PathAlreadyExists
            LogResult("publish JSON report", rc);
            return;
        }

        char notice[256];
        std::snprintf(notice, sizeof(notice), "[creport] pid=%" PRIu64 " program=%016" PRIx64
                      " exception=%s report=%s\n", pid, crash.process.info.create_process.program_id,
                      crash.has_exception ? ExceptionName(crash.exception.info.exception.type) : "unavailable",
                      path);
        logWrite(notice, std::strlen(notice));
        return;
    }
    constexpr char message[] = "[creport] no unused report filename\n";
    logWrite(message, sizeof(message) - 1);
}

void ReportCrash(u64 pid, bool system_mounted) {
    mutexLock(&context_mutex);
    const u64 tick = svcGetSystemTick();
    const ReportContext context = report_context;
    mutexUnlock(&context_mutex);
    Crash crash{};
    Handle debug = INVALID_HANDLE;
    const Result attached = svcDebugActiveProcess(&debug, pid);
    Result captured = attached;
    if (R_SUCCEEDED(attached)) {
        captured = Capture(debug, crash);
        svcCloseHandle(debug);
    }

    // Release the target before saving or logging the report.
    const Result terminated = pmshellTerminateProcess(pid);
    if (system_mounted) {
        SaveReport(pid, tick, context, crash, attached, captured, terminated);
    } else {
        char message[160];
        std::snprintf(message, sizeof(message), "[creport] pid=%" PRIu64
                      " report unavailable: SYSTEM is not mounted (capture=0x%x terminate=0x%x)\n",
                      pid, captured, terminated);
        logWrite(message, std::strlen(message));
    }
}
}

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(0x1000) static char heap[256 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    SecmonArgs config{{0xC3000002, 65011}};
    svcCallSecureMonitor(&config);
    if (config.X[0] == 0 && config.X[1]) hosversionSet(BIT(31) | static_cast<u32>(config.X[1] >> 8));
}

void __appExit() {}
void __libnx_exit(int) { svcExitProcess(); }
}

int main() {
    Result rc = smInitialize();
    if (R_FAILED(rc)) {
        LogResult("initialize SM", rc);
        return 1;
    }
    logInit();

    Event event{};
    rc = pmshellInitialize();
    if (R_SUCCEEDED(rc)) rc = pmshellGetProcessEventHandle(&event);
    if (R_FAILED(rc)) {
        LogResult("open PM event stream", rc);
        return 1;
    }

    bool system_mounted = false;
    if (HasService("fsp-srv") && R_SUCCEEDED(fsInitialize())) {
        FsFileSystem system{};
        rc = fsOpenBisFileSystem(&system, FsBisPartitionId_System, "");
        if (R_SUCCEEDED(rc)) system_mounted = fsdevMountDevice("system", system) >= 0;
    }
    constexpr char ready[] = "[creport] watching PM crash events\n";
    constexpr char log_only[] = "[creport] SYSTEM mount unavailable, reports cannot be saved\n";
    if (!system_mounted) logWrite(log_only, sizeof(log_only) - 1);
    logWrite(ready, sizeof(ready) - 1);

    Thread time_worker{}, metadata_worker{};
    StartContextWorker(time_worker, SampleTime, "start time sampler");
    StartContextWorker(metadata_worker, FetchInstanceMetadata, "start metadata lookup");

    for (;;) {
        PmProcessEventInfo info{};
        while (R_SUCCEEDED(rc = pmshellGetProcessEventInfo(&info)) &&
               info.event != PmProcessEvent_None) {
            if (info.event == PmProcessEvent_Crash) ReportCrash(info.process_id, system_mounted);
        }
        if (R_FAILED(rc)) {
            LogResult("read PM event", rc);
            svcSleepThread(1'000'000'000);
            continue;
        }
        rc = eventWait(&event, UINT64_MAX);
        if (R_FAILED(rc)) {
            LogResult("wait for PM event", rc);
            svcSleepThread(1'000'000'000);
        }
    }
}
