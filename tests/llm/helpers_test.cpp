#include <kumo/llm.hpp>

#include <cassert>
#include <cstring>
#include <vector>

using namespace kumo::llm;

namespace {
constexpr Result TimedOut = MAKERESULT(Module_Kernel, KernelError_TimedOut);
std::vector<std::string> events;
std::string request;
unsigned next_event, opens, waits, closes, operations_closed;
bool pending;

void Reset(std::vector<std::string> input = {}) {
    events = std::move(input);
    next_event = opens = waits = closes = operations_closed = 0;
    pending = true;
    request.clear();
    vm_test_clock = 0;
}
}

Result eventWait(Event *, u64 timeout) {
    ++waits;
    assert(timeout > 0);
    vm_test_clock += 3;
    pending = false;
    return 0;
}

void eventClose(Event *) { ++closes; }

Result llmOpenOperation(const char *, LlmOperation *) { return 0; }
void llmCloseOperation(LlmOperation *) { ++operations_closed; }

Result llmBegin(LlmOperation *, const void *json, size_t size) {
    request.assign(static_cast<const char *>(json), size);
    return 0;
}

Result llmGetEvent(LlmOperation *, Event *) {
    ++opens;
    return 0;
}

Result llmRead(LlmOperation *, void *buffer, size_t capacity, LlmReadResult *out) {
    if (pending) {
        *out = {.status = LlmPending};
        return 0;
    }
    if (next_event == events.size()) {
        *out = {.status = LlmDone, .http_status = 200, .finish_reason = LlmFinishLimit};
        return 0;
    }
    const auto &event = events[next_event];
    const auto size = static_cast<u32>(event.size());
    if (capacity < size) {
        *out = {.status = LlmBufferTooSmall, .bytes = size};
        return 0;
    }
    std::memcpy(buffer, event.data(), size);
    *out = {.status = LlmOk, .bytes = size};
    ++next_event;
    pending = true;
    return 0;
}

Result llmGetUsage(LlmOperation *, LlmUsage *out) {
    *out = {.fields = LlmUsageCacheRead, .cache_read_tokens = 20};
    return 0;
}

int main() {
    const Message messages[] = {{Role::User, "quote \" and newline\n"}};
    TextResult reply;
    const auto large = std::string(5000, 'x');
    Reset({R"({"type":"metadata","data":{}})",
           R"({"type":"delta","text":"H\u00e9","data":{}})",
           R"({"type":"delta","text":")" + large + R"(","data":{}})"});
    assert(GenerateTextByAlias("fast", messages, {.max_output_tokens = 24, .timeout_ns = 30}, reply) == 0);
    assert(request == R"({"max_output_tokens":24,"messages":[{"role":"user","text":"quote \" and newline\n"}]})");
    assert(reply.text == "Hé" + large && reply.terminal.finish_reason == LlmFinishLimit);
    assert(reply.usage.cache_read_tokens == 20 && opens == 1 && closes == 1 && waits == 4);

    Reset({R"({"type":"delta","text":"first","data":{}})"});
    assert(StreamTextByAlias("fast", messages, {}, [](std::string_view) { return false; }, reply) ==
           LLM_RESULT_FROM_STATUS(LlmCancelled));
    assert(reply.terminal.status == LlmCancelled && operations_closed == 1);

    Reset();
    const Message invalid[] = {{Role::User, "\xff"}};
    assert(GenerateTextByAlias("fast", invalid, {}, reply) == LLM_RESULT_FROM_STATUS(LlmInvalidArgument));
    assert(request.empty());

    Reset();
    Operation operation;
    char buffer[32]{};
    LlmReadResult read{};
    assert(operation.ReadAndWait(buffer, sizeof(buffer), 0, read) == TimedOut && read.status == LlmPending);
    assert(operation.ReadAndWait(buffer, sizeof(buffer), 10, read) == 0 && read.status == LlmDone);
    assert(closes == opens);
}
