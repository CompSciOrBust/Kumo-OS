#include "provider.hpp"
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace kumo::llm {
namespace {
using rapidjson::Value;
using Allocator = rapidjson::Document::AllocatorType;

bool ValidateTree(const Value &value, unsigned depth = 0) {
    if (depth == 32)
        return false;
    if (value.IsObject()) {
        std::set<std::string_view> seen;
        for (const auto &member : value.GetObject()) {
            if (!seen.insert(cloud::AsString(member.name)).second || !ValidateTree(member.value, depth + 1))
                return false;
        }
    } else if (value.IsArray()) {
        for (const auto &item : value.GetArray()) {
            if (!ValidateTree(item, depth + 1))
                return false;
        }
    }
    return true;
}

Value &ObjectField(Value &parent, const char *field, Allocator &allocator) {
    if (!parent.HasMember(field))
        parent.AddMember(rapidjson::StringRef(field), Value(rapidjson::kObjectType), allocator);
    return parent[field];
}

void SetUnsigned(Value &object, const char *field, unsigned number, Allocator &allocator) {
    if (object.HasMember(field))
        object[field].SetUint(number);
    else
        object.AddMember(rapidjson::StringRef(field), number, allocator);
}

bool ClampOutput(Value &config, const char *name, unsigned limit, Allocator &allocator) {
    if (!config.IsObject())
        return false;
    if (config.HasMember(name)) {
        const auto &value = config[name];
        if (!value.IsUint() || !value.GetUint())
            return false;
        limit = std::min(limit, value.GetUint());
    }
    SetUnsigned(config, name, limit, allocator);
    return true;
}

Value TextBlock(const Value &text, Allocator &allocator) {
    Value block(rapidjson::kObjectType);
    block.AddMember("text", Value(text, allocator), allocator);
    return block;
}

bool ExpandChat(rapidjson::Document &doc, bool aws) {
    if (!cloud::HasFields(doc, {"messages"}, {"system", "max_output_tokens"}) ||
        !doc["messages"].IsArray() || doc["messages"].Empty())
        return false;
    auto &allocator = doc.GetAllocator();
    Value request(rapidjson::kObjectType);
    Value messages(rapidjson::kArrayType);
    for (const auto &turn : doc["messages"].GetArray()) {
        if (!cloud::HasFields(turn, {"role", "text"}) || !turn["text"].IsString() ||
            !turn["text"].GetStringLength())
            return false;
        const auto role = cloud::AsString(turn["role"]);
        if (role != "user" && role != "assistant")
            return false;
        Value message(rapidjson::kObjectType);
        message.AddMember("role", Value(role == "user" ? "user" : aws ? "assistant" : "model", allocator),
                          allocator);
        Value parts(rapidjson::kArrayType);
        parts.PushBack(TextBlock(turn["text"], allocator), allocator);
        message.AddMember(rapidjson::StringRef(aws ? "content" : "parts"), parts, allocator);
        messages.PushBack(message, allocator);
    }
    request.AddMember(rapidjson::StringRef(aws ? "messages" : "contents"), messages, allocator);
    if (doc.HasMember("system")) {
        if (!doc["system"].IsString() || !doc["system"].GetStringLength())
            return false;
        Value parts(rapidjson::kArrayType);
        parts.PushBack(TextBlock(doc["system"], allocator), allocator);
        if (aws) {
            request.AddMember("system", parts, allocator);
        } else {
            Value system(rapidjson::kObjectType);
            system.AddMember("parts", parts, allocator);
            request.AddMember("systemInstruction", system, allocator);
        }
    }
    if (doc.HasMember("max_output_tokens")) {
        Value config(rapidjson::kObjectType);
        config.AddMember(rapidjson::StringRef(aws ? "maxTokens" : "maxOutputTokens"),
                         Value(doc["max_output_tokens"], allocator), allocator);
        request.AddMember(rapidjson::StringRef(aws ? "inferenceConfig" : "generationConfig"), config, allocator);
    }
    static_cast<Value &>(doc).Swap(request);
    return true;
}

bool AcceptCache(const Target &target, std::string_view resource) {
    const auto suffix = "/locations/" + target.region + "/cachedContents/";
    for (const auto *project : {&target.project, &target.project_number}) {
        if (project->empty())
            continue;
        const auto prefix = "projects/" + *project + suffix;
        if (resource.starts_with(prefix) && cloud::ValidAlias(resource.substr(prefix.size())))
            return true;
    }
    return false;
}

bool SetThinking(const Target &target, Value &config, Allocator &allocator) {
    if (target.thinking_level.empty() && !target.allow_thinking_budget)
        return !config.HasMember("thinkingConfig");
    auto &thinking = ObjectField(config, "thinkingConfig", allocator);
    if (!target.thinking_level.empty()) {
        if (!cloud::HasFields(thinking, {}, {"includeThoughts"}))
            return false;
        thinking.AddMember("thinkingLevel", Value(target.thinking_level.c_str(), allocator), allocator);
        return true;
    }
    if (!cloud::HasFields(thinking, {}, {"thinkingBudget", "includeThoughts"}))
        return false;
    unsigned budget = target.thinking_budget;
    if (thinking.HasMember("thinkingBudget")) {
        if (!thinking["thinkingBudget"].IsUint())
            return false;
        budget = std::min(budget, thinking["thinkingBudget"].GetUint());
    }
    SetUnsigned(thinking, "thinkingBudget", budget, allocator);
    return true;
}

bool AddCheckpoint(Value &messages, const Target &target, Allocator &allocator) {
    // Inputs may contain provider-native content, including tool calls and results.
    // Keep the previous user boundary when the conversation advances. Some
    // models only reuse an explicitly marked prefix at the same boundary.
    Value *previous = nullptr;
    Value *last = nullptr;
    for (auto &message : messages.GetArray()) {
        if (!cloud::HasFields(message, {"role", "content"}) || !message["role"].IsString() ||
            !message["content"].IsArray() || message["content"].Empty())
            return false;
        for (const auto &block : message["content"].GetArray()) {
            if (!block.IsObject() || block.MemberCount() != 1 || block.HasMember("cachePoint"))
                return false;
        }
        if (cloud::AsString(message["role"]) == "user" &&
            message["content"][message["content"].Size() - 1].HasMember("text")) {
            previous = last;
            last = &message["content"];
        }
    }
    if (target.cache_history) {
        for (auto *boundary : {previous, last}) {
            if (!boundary)
                continue;
            Value marker(rapidjson::kObjectType);
            marker.AddMember("type", "default", allocator);
            if (!target.cache_ttl.empty())
                marker.AddMember("ttl", Value(target.cache_ttl.c_str(), allocator), allocator);
            Value block(rapidjson::kObjectType);
            block.AddMember("cachePoint", marker, allocator);
            boundary->PushBack(block, allocator);
        }
    }
    return true;
}
}

bool PrepareRequest(const Target &target, std::string_view input, std::string &body, bool native) {
    if (input.empty() || input.size() > LlmMaxRequestBytes || input.find('\0') != input.npos)
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(input.data(), input.size());
    const bool aws = target.provider == cloud::Cloud::Aws;
    if (doc.HasParseError() || !ValidateTree(doc) || (!native && !ExpandChat(doc, aws)))
        return false;
    auto &allocator = doc.GetAllocator();
    if (aws) {
        if (!cloud::HasFields(doc, {"messages"}, {"system", "inferenceConfig", "toolConfig"}) ||
            !doc["messages"].IsArray() || doc["messages"].Empty() ||
            !ClampOutput(ObjectField(doc, "inferenceConfig", allocator), "maxTokens",
                         target.max_output_tokens, allocator) ||
            !AddCheckpoint(doc["messages"], target, allocator))
            return false;
    } else {
        if (!cloud::HasFields(doc, {"contents"},
                {"systemInstruction", "generationConfig", "tools", "toolConfig", "cachedContent"}) ||
            !doc["contents"].IsArray() || doc["contents"].Empty())
            return false;
        if (doc.HasMember("cachedContent") && !AcceptCache(target, cloud::AsString(doc["cachedContent"])))
            return false;
        auto &config = ObjectField(doc, "generationConfig", allocator);
        if (!ClampOutput(config, "maxOutputTokens", target.max_output_tokens, allocator))
            return false;
        if (config.HasMember("candidateCount") &&
            (!config["candidateCount"].IsUint() || config["candidateCount"].GetUint() != 1))
            return false;
        if (!SetThinking(target, config, allocator))
            return false;
    }
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer, rapidjson::UTF8<>, rapidjson::UTF8<>,
                      rapidjson::CrtAllocator, rapidjson::kWriteValidateEncodingFlag> writer(buffer);
    if (!doc.Accept(writer) || buffer.GetSize() > LlmMaxRequestBytes + 16 * 1024)
        return false;
    body.assign(buffer.GetString(), buffer.GetSize());
    return true;
}
}
