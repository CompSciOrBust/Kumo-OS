#pragma once
#include <kumo/llm.h>
#include <kumo/detail_handle.hpp>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace kumo::llm {
class Operation : public detail::OwnedHandle<LlmOperation, llmCloseOperation> {
public:
    Result Open(const char *alias) { return llmOpenOperation(alias, &handle_); }
    Result GetModelInfo(LlmModelInfo &info) { return llmGetModelInfo(&handle_, &info, nullptr); }
    Result GetModelInfo(LlmModelInfo &info, char (&model)[LlmMaxModelBytes + 1]) {
        return llmGetModelInfo(&handle_, &info, model);
    }
    Result GetUsage(LlmUsage &usage) { return llmGetUsage(&handle_, &usage); }
    Result Begin(std::string_view json) { return llmBegin(&handle_, json.data(), json.size()); }
    Result BeginNative(std::string_view json) {
        return llmBeginNative(&handle_, json.data(), json.size());
    }
    Result GetEvent(Event &event) { return llmGetEvent(&handle_, &event); }
    Result Read(void *buffer, size_t capacity, LlmReadResult &out) {
        return llmRead(&handle_, buffer, capacity, &out);
    }
    Result ReadAndWait(void *buffer, size_t capacity, u64 timeout_ns, LlmReadResult &out) {
        return llmReadAndWait(&handle_, buffer, capacity, timeout_ns, &out);
    }
    Result Cancel() { return llmCancel(&handle_); }

};

enum class Role { User, Assistant };

struct Message {
    Role role;
    std::string_view text;
};

struct TextOptions {
    std::string_view system;
    u32 max_output_tokens = 0; // Zero uses the alias limit.
    u64 timeout_ns = 100'000'000'000; // One timeout for the whole operation.
};

struct TextResult {
    std::string text; // Collected by GenerateTextByAlias, including any partial output.
    LlmReadResult terminal{.status = LlmPending};
    LlmUsage usage{};
};

// The view is valid for the duration of the callback. Return false to cancel.
using TextCallback = std::function<bool(std::string_view)>;

// A completed generation returns success. Inspect terminal.finish_reason for blocks or truncation.
Result StreamTextByAlias(const char *alias, std::span<const Message> messages, const TextOptions &options,
                         const TextCallback &on_text, TextResult &out);
Result GenerateTextByAlias(const char *alias, std::span<const Message> messages, const TextOptions &options,
                           TextResult &out);
}
