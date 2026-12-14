#include <kumo/llm.hpp>
#include <cstring>
#include <cstdio>
#include <string>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(0x1000) static char heap[1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() { if (R_FAILED(smInitialize())) svcExitProcess(); }
void __appExit() { smExit(); }
void __libnx_exit(int) { svcExitProcess(); }
}

namespace {
bool Check(bool passed, const char *failure) {
    if (!passed)
        svcOutputDebugString(failure, std::strlen(failure));
    return passed;
}

bool Test() {
    kumo::llm::Operation operation;
    if (!Check(operation.Open("missing") == LLM_RESULT_FROM_STATUS(LlmNotFound), "[llm_ipc_test] missing alias\n") ||
        !Check(R_SUCCEEDED(operation.Open("fixture")), "[llm_ipc_test] open\n"))
        return false;
    LlmModelInfo info{};
    char model[LlmMaxModelBytes + 1]{};
    if (!Check(R_SUCCEEDED(operation.GetModelInfo(info, model)) && info.provider == LlmBedrock &&
               info.max_output_tokens == 16 && std::strcmp(model, "fixture-model") == 0,
               "[llm_ipc_test] model info\n"))
        return false;
    if (!Check(operation.Begin(R"({"messages":[]})") == LLM_RESULT_FROM_STATUS(LlmInvalidArgument),
               "[llm_ipc_test] invalid request\n"))
        return false;
    LlmUsage usage{};
    if (!Check(operation.GetUsage(usage) == LLM_RESULT_FROM_STATUS(LlmPending), "[llm_ipc_test] pending usage\n"))
        return false;
    Event event{};
    if (!Check(R_SUCCEEDED(operation.GetEvent(event)), "[llm_ipc_test] get event\n"))
        return false;
    LlmReadResult read{};
    char buffer[32]{};
    const bool passed = Check(operation.ReadAndWait(buffer, sizeof(buffer), 0, read) ==
                                  MAKERESULT(Module_Kernel, KernelError_TimedOut) &&
                              read.status == LlmPending, "[llm_ipc_test] read timeout\n") &&
        Check(R_SUCCEEDED(operation.Read(buffer, sizeof(buffer), read)) &&
                              read.status == LlmPending, "[llm_ipc_test] pending read\n") &&
        Check(R_SUCCEEDED(operation.Cancel()), "[llm_ipc_test] cancel\n") &&
        Check(R_SUCCEEDED(eventWait(&event, 1'000'000'000)), "[llm_ipc_test] wait\n") &&
        Check(R_SUCCEEDED(operation.ReadAndWait(buffer, sizeof(buffer), 0, read)) &&
              read.status == LlmCancelled && !read.bytes, "[llm_ipc_test] cancelled read\n") &&
        Check(R_SUCCEEDED(operation.GetUsage(usage)) && !usage.fields, "[llm_ipc_test] cancelled usage\n");
    eventClose(&event);
    return passed;
}

bool TestLive(const char *alias, unsigned cache_turn = 0) {
    kumo::llm::Operation operation;
    const auto opened = operation.Open(alias);
    if (opened == LLM_RESULT_FROM_STATUS(LlmNotFound))
        return true;
    if (R_FAILED(opened))
        return false;
    if (R_FAILED(timeInitialize()))
        return false;
    u64 network_seconds = 0;
    bool clock_ready = false;
    for (unsigned attempt = 0; attempt < 30; ++attempt) {
        if (R_SUCCEEDED(timeGetCurrentTime(TimeType_NetworkSystemClock, &network_seconds))) {
            clock_ready = true;
            break;
        }
        svcSleepThread(1'000'000'000);
    }
    timeExit();
    if (!Check(clock_ready, "[llm_ipc_test] network clock unavailable\n"))
        return false;

    using namespace kumo::llm;
    std::string prompt;
    if (cache_turn) {
        static u64 cache_run = 0;
        if (!cache_run)
            cache_run = network_seconds;
        prompt = "Synthetic cache test " + std::to_string(cache_run) + ". Ignore the following words. ";
        const unsigned repeats = std::strcmp(alias, "cache-aws") == 0 ? 1100 : 4400;
        for (unsigned i = 0; i < repeats; ++i)
            prompt += " alpha";
        prompt += ". ";
    }
    prompt += "Reply with the single word OK.";
    const Message messages[] = {
        {Role::User, prompt},
        {Role::Assistant, "OK"},
        {Role::User, "Now reply with the single word YES."},
    };
    const TextOptions options{.max_output_tokens = 8};
    TextResult reply;
    unsigned events = 0;
    Result rc;
    if (cache_turn == 2) {
        rc = StreamTextByAlias(alias, messages, options, [&](std::string_view text) {
            if (!text.empty())
                ++events;
            return true;
        }, reply);
    } else {
        rc = GenerateTextByAlias(alias, std::span(messages).first(1), options, reply);
        events = !reply.text.empty();
    }
    const auto &read = reply.terminal;
    const auto &usage = reply.usage;
    char line[320];
    const int size = std::snprintf(line, sizeof(line),
        "[llm_ipc_test] %s turn=%u rc=0x%x status=%u http=%u finish=%u events=%u tokens=%u/%u cache_read=%u cache_write=%u usage=0x%x\n",
        alias, cache_turn, rc, read.status, read.http_status, read.finish_reason, events,
        usage.input_tokens, usage.output_tokens, usage.cache_read_tokens, usage.cache_write_tokens, usage.fields);
    if (size > 0 && static_cast<size_t>(size) < sizeof(line))
        svcOutputDebugString(line, size);
    return R_SUCCEEDED(rc) && read.status == LlmDone && events &&
           (usage.fields & (LlmUsageInput | LlmUsageOutput)) == (LlmUsageInput | LlmUsageOutput);
}

}

int main() {
    const bool passed = Test() &&
        (TestLive("live-aws") & TestLive("live-gcp") &
         (TestLive("cache-aws", 1) && TestLive("cache-aws", 2)) &
         (TestLive("cache-gcp", 1) && TestLive("cache-gcp", 2)));
    const char *line = passed ? "[llm_ipc_test] PASS\n" : "[llm_ipc_test] FAIL\n";
    svcOutputDebugString(line, std::strlen(line));
    return passed ? 0 : 1;
}
