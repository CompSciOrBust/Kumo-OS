#include "stream.hpp"
#include <rapidjson/document.h>
#include <zlib.h>
#include <algorithm>

namespace kumo::llm {
namespace {
std::string_view StringField(const rapidjson::Value &value, const char *name) {
    if (!value.IsObject() || !value.HasMember(name) || !value[name].IsString())
        return {};
    const auto &text = value[name];
    return {text.GetString(), text.GetStringLength()};
}

LlmFinishReason Finish(std::string_view reason) {
    if (reason == "end_turn" || reason == "stop_sequence" || reason == "STOP")
        return LlmFinishStop;
    if (reason == "max_tokens" || reason == "model_context_window_exceeded" || reason == "MAX_TOKENS")
        return LlmFinishLimit;
    if (reason == "tool_use")
        return LlmFinishTool;
    if (reason == "guardrail_intervened" || reason == "content_filtered" || reason == "SAFETY" ||
        reason == "RECITATION" || reason == "BLOCKLIST" || reason == "PROHIBITED_CONTENT" || reason == "SPII")
        return LlmFinishBlocked;
    return reason.empty() ? LlmFinishUnknown : LlmFinishOther;
}

uint32_t Read32(std::string_view value) {
    uint32_t number = 0;
    for (unsigned char ch : value.substr(0, 4))
        number = (number << 8) | ch;
    return number;
}

void ReadUsage(const rapidjson::Value &usage, const char *key, u32 flag, u32 &counter, LlmUsage &out) {
    if (usage.HasMember(key) && usage[key].IsUint()) {
        counter = usage[key].GetUint();
        out.fields |= flag;
    }
}

uint32_t Checksum(std::string_view bytes) {
    return crc32(0, reinterpret_cast<const Bytef *>(bytes.data()), bytes.size());
}
}

bool Stream::Feed(std::string_view bytes) {
    while (!bytes.empty()) {
        if (!aws_) {
            const auto end = bytes.find('\n');
            const auto size = std::min(end, bytes.size());
            if (size > MaxFrameBytes - pending_.size())
                return false;
            pending_.append(bytes.substr(0, size));
            if (end == bytes.npos)
                return true;
            if (!ParseSse(pending_))
                return false;
            pending_.clear();
            bytes.remove_prefix(size + 1);
            continue;
        }

        const auto size = pending_.size() < 12 ? 12 : Read32(pending_);
        if (size < 12 || size > MaxFrameBytes || size < pending_.size())
            return false;
        const auto take = std::min(bytes.size(), size - pending_.size());
        pending_.append(bytes.substr(0, take));
        bytes.remove_prefix(take);
        if (pending_.size() < 12)
            continue;
        const auto frame = Read32(pending_);
        if (frame < 16 || frame > MaxFrameBytes || Read32(std::string_view(pending_).substr(8)) !=
                                                    Checksum(std::string_view(pending_).substr(0, 8)))
            return false;
        if (pending_.size() == frame) {
            if (!ParseAws(frame))
                return false;
            pending_.clear();
        }
    }
    return true;
}

bool Stream::ParseAws(size_t frame) {
    const std::string_view message(pending_);
    const auto header_bytes = Read32(message.substr(4));
    if (header_bytes > frame - 16 || Read32(message.substr(frame - 4)) != Checksum(message.substr(0, frame - 4)))
        return false;
    auto headers = message.substr(12, header_bytes);
    std::string_view kind, event;
    while (!headers.empty()) {
        const size_t name_size = static_cast<unsigned char>(headers.front());
        if (!name_size || headers.size() < name_size + 4 || headers[1 + name_size] != 7)
            return false;
        const auto name = headers.substr(1, name_size);
        headers.remove_prefix(name_size + 2);
        const size_t length = (static_cast<unsigned char>(headers[0]) << 8) |
                              static_cast<unsigned char>(headers[1]);
        headers.remove_prefix(2);
        if (headers.size() < length)
            return false;
        if (name == ":message-type") {
            if (!kind.empty())
                return false;
            kind = headers.substr(0, length);
        } else if (name == ":event-type") {
            if (!event.empty())
                return false;
            event = headers.substr(0, length);
        }
        headers.remove_prefix(length);
    }
    if (kind == "exception" || kind == "error") {
        provider_error_ = true;
        return false;
    }
    if (kind != "event")
        return false;
    if (event == "metadata")
        metadata_ = true;
    if (event != "messageStart" && event != "contentBlockStart" && event != "contentBlockDelta" &&
        event != "contentBlockStop" && event != "messageStop" && event != "metadata")
        return false;
    return EmitJson(event, message.substr(12 + header_bytes, frame - 16 - header_bytes));
}

bool Stream::ParseSse(std::string_view line) {
    if (line.ends_with('\r'))
        line.remove_suffix(1);
    if (line.empty() && !data_.empty()) {
        const bool ok = EmitJson("generateContent", data_);
        data_.clear();
        return ok;
    }
    if (!line.starts_with("data:"))
        return true;
    line.remove_prefix(5);
    if (line.starts_with(' '))
        line.remove_prefix(1);
    if (line.size() + 1 > MaxFrameBytes - data_.size())
        return false;
    if (!data_.empty())
        data_ += '\n';
    data_.append(line);
    return true;
}

bool Stream::EmitJson(std::string_view type, std::string_view json) {
    if (json.empty() || json.find('\0') != json.npos)
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(json.data(), json.size());
    if (doc.HasParseError() || !doc.IsObject())
        return false;
    if (aws_ && type == "messageStop") {
        const auto reason = StringField(doc, "stopReason");
        if (reason.empty())
            return false;
        finish_ = Finish(reason);
        finished_ = true;
    }
    if (aws_ && type == "metadata" && doc.HasMember("usage") && doc["usage"].IsObject()) {
        const auto &usage = doc["usage"];
        ReadUsage(usage, "inputTokens", LlmUsageInput, usage_.input_tokens, usage_);
        ReadUsage(usage, "outputTokens", LlmUsageOutput, usage_.output_tokens, usage_);
        ReadUsage(usage, "cacheReadInputTokens", LlmUsageCacheRead, usage_.cache_read_tokens, usage_);
        ReadUsage(usage, "cacheWriteInputTokens", LlmUsageCacheWrite, usage_.cache_write_tokens, usage_);
    }
    std::string text;
    if (aws_ && type == "contentBlockDelta" && doc.HasMember("delta"))
        text = StringField(doc["delta"], "text");
    if (!aws_) {
        if (doc.HasMember("usageMetadata") && doc["usageMetadata"].IsObject()) {
            const auto &usage = doc["usageMetadata"];
            ReadUsage(usage, "promptTokenCount", LlmUsageInput, usage_.input_tokens, usage_);
            ReadUsage(usage, "candidatesTokenCount", LlmUsageOutput, usage_.output_tokens, usage_);
            ReadUsage(usage, "cachedContentTokenCount", LlmUsageCacheRead, usage_.cache_read_tokens, usage_);
            ReadUsage(usage, "thoughtsTokenCount", LlmUsageReasoning, usage_.reasoning_tokens, usage_);
        }
        if (doc.HasMember("error")) {
            provider_error_ = true;
            return false;
        }
        if (doc.HasMember("promptFeedback") && doc["promptFeedback"].IsObject() &&
            !StringField(doc["promptFeedback"], "blockReason").empty()) {
            finished_ = true;
            finish_ = LlmFinishBlocked;
        }
        if (doc.HasMember("candidates") && doc["candidates"].IsArray()) {
            for (const auto &candidate : doc["candidates"].GetArray()) {
                if (!candidate.IsObject())
                    continue;
                if (candidate.HasMember("content") && candidate["content"].IsObject()) {
                    const auto &content = candidate["content"];
                    if (content.HasMember("parts") && content["parts"].IsArray()) {
                        for (const auto &part : content["parts"].GetArray()) {
                            if (!part.IsObject())
                                continue;
                            if (part.HasMember("functionCall"))
                                vertex_tool_ = true;
                            if (!part.HasMember("thought") || part["thought"] == false)
                                text.append(StringField(part, "text"));
                        }
                    }
                }
                const auto reason = StringField(candidate, "finishReason");
                if (!reason.empty() && reason != "FINISH_REASON_UNSPECIFIED") {
                    finished_ = true;
                    finish_ = reason == "STOP" && vertex_tool_ ? LlmFinishTool : Finish(reason);
                }
            }
        }
    }
    return emit_(type, json, text);
}

bool Stream::Complete() const {
    return !provider_error_ && pending_.empty() && data_.empty() && finished_ && (!aws_ || metadata_);
}
}
