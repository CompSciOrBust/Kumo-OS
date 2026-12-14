#include <kumo/llm.hpp>

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <vector>

namespace {
constexpr Result Invalid = LLM_RESULT_FROM_STATUS(LlmInvalidArgument);
constexpr Result BadReply = LLM_RESULT_FROM_STATUS(LlmInvalidResponse);
constexpr Result TimedOut = MAKERESULT(Module_Kernel, KernelError_TimedOut);

u64 Remaining(u64 start, u64 timeout) {
    if (timeout == UINT64_MAX)
        return timeout;
    const auto elapsed = armTicksToNs(armGetSystemTick() - start);
    return elapsed < timeout ? timeout - elapsed : 0;
}

struct ReadEvent {
    Event handle{};
    bool opened = false;

    ~ReadEvent() {
        if (opened)
            eventClose(&handle);
    }
};

template <class Reader, class OpenEvent>
Result WaitForRead(Reader read, OpenEvent open, ReadEvent &event, u64 start, u64 timeout, LlmReadResult &out) {
    for (;;) {
        auto rc = read(out);
        if (R_FAILED(rc) || out.status != LlmPending)
            return rc;
        if (!event.opened) {
            rc = open(event.handle);
            if (R_FAILED(rc))
                return rc;
            event.opened = true;
        }
        const u64 remaining = Remaining(start, timeout);
        if (!remaining)
            return TimedOut;
        rc = eventWait(&event.handle, remaining);
        if (R_FAILED(rc))
            return rc;
    }
}

using namespace kumo::llm;

bool Encode(std::span<const Message> messages, const TextOptions &options, rapidjson::StringBuffer &buffer) {
    if (messages.empty() || options.system.size() > LlmMaxRequestBytes)
        return false;
    using Writer = rapidjson::Writer<rapidjson::StringBuffer, rapidjson::UTF8<>, rapidjson::UTF8<>,
                                     rapidjson::CrtAllocator, rapidjson::kWriteValidateEncodingFlag>;
    Writer writer(buffer);
    writer.StartObject();
    if (!options.system.empty()) {
        writer.Key("system");
        if (!writer.String(options.system.data(), options.system.size()))
            return false;
    }
    if (options.max_output_tokens) {
        writer.Key("max_output_tokens");
        writer.Uint(options.max_output_tokens);
    }
    writer.Key("messages");
    writer.StartArray();
    for (const auto &message : messages) {
        if (message.text.empty() || message.text.size() > LlmMaxRequestBytes ||
            (message.role != Role::User && message.role != Role::Assistant))
            return false;
        writer.StartObject();
        writer.Key("role");
        writer.String(message.role == Role::User ? "user" : "assistant");
        writer.Key("text");
        if (!writer.String(message.text.data(), message.text.size()))
            return false;
        writer.EndObject();
        if (buffer.GetSize() > LlmMaxRequestBytes)
            return false;
    }
    writer.EndArray();
    writer.EndObject();
    return buffer.GetSize() <= LlmMaxRequestBytes;
}
}

Result llmReadAndWait(LlmOperation *operation, void *buffer, size_t capacity, u64 timeout_ns, LlmReadResult *out) {
    if (!out)
        return Invalid;
    ReadEvent event;
    return WaitForRead([&](auto &read) { return llmRead(operation, buffer, capacity, &read); },
                       [&](auto &handle) { return llmGetEvent(operation, &handle); },
                       event, armGetSystemTick(), timeout_ns, *out);
}

namespace kumo::llm {
Result StreamTextByAlias(const char *alias, std::span<const Message> messages, const TextOptions &options,
                         const TextCallback &on_text, TextResult &out) {
    // Message views can refer to the caller's previous result.
    rapidjson::StringBuffer request;
    if (!on_text || !Encode(messages, options, request))
        return Invalid;
    out = {};
    const auto start = armGetSystemTick();
    Operation operation;
    auto rc = operation.Open(alias);
    if (R_SUCCEEDED(rc))
        rc = operation.Begin({request.GetString(), request.GetSize()});
    if (R_FAILED(rc))
        return rc;

    std::vector<char> event_buffer(4096);
    ReadEvent event;
    for (;;) {
        if (options.timeout_ns && !Remaining(start, options.timeout_ns))
            return TimedOut;
        LlmReadResult read{};
        rc = WaitForRead([&](auto &result) { return operation.Read(event_buffer.data(), event_buffer.size(), result); },
                         [&](auto &handle) { return operation.GetEvent(handle); },
                         event, start, options.timeout_ns, read);
        if (R_FAILED(rc))
            return rc;
        if (read.status == LlmBufferTooSmall) {
            if (read.bytes <= event_buffer.size() || read.bytes > LlmMaxEventBytes)
                return BadReply;
            event_buffer.resize(read.bytes);
            continue;
        }
        if (read.status != LlmOk) {
            if (read.status > LlmInvalidResponse)
                return BadReply;
            out.terminal = read;
            rc = operation.GetUsage(out.usage);
            return read.status == LlmDone ? rc : LLM_RESULT_FROM_STATUS(read.status);
        }
        if (!read.bytes || read.bytes > event_buffer.size())
            return BadReply;
        rapidjson::Document payload;
        payload.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
            event_buffer.data(), read.bytes);
        if (payload.HasParseError() || !payload.IsObject() || !payload.HasMember("data"))
            return BadReply;
        if (!payload.HasMember("text"))
            continue;
        const auto &text = payload["text"];
        if (!text.IsString())
            return BadReply;
        if (text.GetStringLength() && !on_text({text.GetString(), text.GetStringLength()})) {
            out.terminal.status = LlmCancelled;
            return LLM_RESULT_FROM_STATUS(LlmCancelled);
        }
    }
}

Result GenerateTextByAlias(const char *alias, std::span<const Message> messages, const TextOptions &options,
                           TextResult &out) {
    std::string text;
    const auto rc = StreamTextByAlias(alias, messages, options, [&](std::string_view chunk) {
        text.append(chunk);
        return true;
    }, out);
    out.text = std::move(text);
    return rc;
}
}
