#include "provider.hpp"
#include <cassert>
#include <iostream>
#include <vector>
#include <zlib.h>

using namespace kumo::llm;
namespace {

void Append32(std::string &bytes, uint32_t value) {
    for (unsigned shift : {24, 16, 8, 0})
        bytes += static_cast<char>(value >> shift);
}

uint32_t Checksum(const std::string &bytes) {
    return crc32(0, reinterpret_cast<const Bytef *>(bytes.data()), bytes.size());
}

void AddHeader(std::string &headers, std::string_view name, std::string_view value) {
    headers += static_cast<char>(name.size());
    headers += name;
    headers += '\x07';
    headers += '\x00';
    headers += static_cast<char>(value.size());
    headers += value;
}

std::string AwsEvent(std::string_view type, std::string_view payload) {
    std::string headers, frame;
    AddHeader(headers, ":message-type", "event");
    AddHeader(headers, ":event-type", type);
    AddHeader(headers, ":content-type", "application/json");
    Append32(frame, headers.size() + payload.size() + 16);
    Append32(frame, headers.size());
    Append32(frame, Checksum(frame));
    frame += headers;
    frame += payload;
    Append32(frame, Checksum(frame));
    return frame;
}

void TestAws() {
    const auto tool = AwsEvent("contentBlockDelta", R"({"delta":{"toolUse":{"input":"{}"}},"contentBlockIndex":0})");
    const auto stop = AwsEvent("messageStop", R"({"stopReason":"tool_use"})");
    const auto usage = AwsEvent("metadata",
        R"({"usage":{"inputTokens":12,"outputTokens":5,"cacheReadInputTokens":1200,"cacheWriteInputTokens":0}})");
    std::vector<std::string> events;
    const Emit emit = [&events](auto type, auto json, auto) {
        events.emplace_back(type);
        if (type == "contentBlockDelta")
            assert(json.find("toolUse") != json.npos);
        return true;
    };
    Stream stream(true, emit);
    for (const char byte : tool + stop + usage)
        assert(stream.Feed({&byte, 1}));
    assert(stream.Complete() && events.size() == 3 && stream.FinishReason() == LlmFinishTool);
    assert(stream.Usage().cache_read_tokens == 1200 && stream.Usage().cache_write_tokens == 0);
    assert(stream.Usage().fields == (LlmUsageInput | LlmUsageOutput | LlmUsageCacheRead | LlmUsageCacheWrite));

    Stream incomplete(true, emit);
    assert(incomplete.Feed(stop));
    assert(!incomplete.Complete());
    std::string bad = tool;
    bad.back() ^= 1;
    Stream corrupt(true, emit);
    assert(!corrupt.Feed(bad));
}

void TestVertex() {
    std::string text;
    const Emit emit = [&text](auto type, auto, auto delta) {
        assert(type == "generateContent");
        text.append(delta);
        return true;
    };
    Stream stream(false, emit);
    assert(stream.Feed(": heartbeat\r\ndata: {\"usageMet"));
    assert(stream.Feed("adata\":{\"promptTokenCount\":1500,\"cachedContentTokenCount\":1200}}\r\n\r\n"));
    assert(!stream.Complete());
    assert(stream.Feed(R"(data: {"candidates":[{"content":{"parts":[{"text":"hidden","thought":true},{"text":"hello"}]}}]})"
                       "\n\n"));
    assert(text == "hello");
    assert(stream.Feed("data: {\"candidates\":[{\"finishReason\":\"STOP\"}],\n"
                       "data: \"usageMetadata\":{\"candidatesTokenCount\":10,\"thoughtsTokenCount\":7}}\n\n"));
    assert(stream.Complete());
    const auto &usage = stream.Usage();
    assert(usage.input_tokens == 1500 && usage.cache_read_tokens == 1200 &&
           usage.output_tokens == 10 && usage.reasoning_tokens == 7);
    assert(!(usage.fields & LlmUsageCacheWrite));

    Stream blocked(false, emit);
    assert(blocked.Feed("data: {\"promptFeedback\":{\"blockReason\":\"SAFETY\"}}\n\n"));
    assert(blocked.Complete() && blocked.FinishReason() == LlmFinishBlocked);
    Stream invalid(false, emit);
    assert(!invalid.Feed("data: \"invalid\"\n\n"));
    Stream limited(false, emit);
    assert(!limited.Feed(std::string(MaxFrameBytes + 1, 'x')));
}

void TestRequests() {
    Target aws;
    aws.provider = kumo::cloud::Cloud::Aws;
    aws.cache_history = true;
    aws.cache_ttl = "1h";
    aws.max_output_tokens = 50;
    std::string body;
    assert(PrepareRequest(aws, R"({
        "messages":[{"role":"user","content":[{"text":"Earlier turn"}]},
                    {"role":"assistant","content":[{"text":"Earlier reply"}]},
                    {"role":"user","content":[{"text":"New turn"}]}],
        "inferenceConfig":{"maxTokens":90}
    })", body));
    rapidjson::Document doc;
    doc.Parse(body.c_str());
    assert(doc["inferenceConfig"]["maxTokens"].GetUint() == 50);
    assert(doc["messages"][0]["content"][1]["cachePoint"]["ttl"] == "1h");
    assert(doc["messages"][1]["content"].Size() == 1);
    assert(doc["messages"][2]["content"][1]["cachePoint"]["ttl"] == "1h");
    assert(!PrepareRequest(aws, R"({"messages":[{"role":"user","content":[{"cachePoint":{}}]}]})", body));
    assert(!PrepareRequest(aws,
        R"({"messages":[{"role":"user","content":[{"text":"q"}]}],"inferenceConfig":{"maxTokens":1,"maxTokens":99}})",
        body));

    Target gcp;
    gcp.provider = kumo::cloud::Cloud::Gcp;
    gcp.project = "example";
    gcp.region = "global";
    gcp.allow_thinking_budget = true;
    gcp.thinking_budget = 128;
    assert(PrepareRequest(gcp, R"({
        "contents":[{"role":"user","parts":[{"text":"Question"}]}],
        "cachedContent":"projects/example/locations/global/cachedContents/1234",
        "generationConfig":{"maxOutputTokens":64,"thinkingConfig":{"thinkingBudget":200}}
    })", body));
    doc.Parse(body.c_str());
    const auto &generation = doc["generationConfig"];
    assert(generation["maxOutputTokens"].GetUint() == 64);
    assert(generation["thinkingConfig"]["thinkingBudget"].GetUint() == 128);
    constexpr std::string_view chat = R"({"system":"Be brief.","messages":[{"role":"user","text":"Q"},
        {"role":"assistant","text":"A"},{"role":"user","text":"Next"}],"max_output_tokens":32})";
    assert(PrepareRequest(gcp, chat, body, false));
    doc.Parse(body.c_str());
    assert(doc["contents"][1]["role"] == "model" && doc["systemInstruction"]["parts"][0]["text"] == "Be brief.");
    assert(PrepareRequest(aws, chat, body, false));
    doc.Parse(body.c_str());
    assert(doc["messages"][1]["role"] == "assistant" && doc["system"][0]["text"] == "Be brief.");
    assert(doc["inferenceConfig"]["maxTokens"].GetUint() == 32);
    assert(!PrepareRequest(gcp, R"({"contents":[{}],"generationConfig":{"candidateCount":2}})", body));
    assert(!PrepareRequest(gcp,
        R"({"contents":[{}],"cachedContent":"projects/other/locations/global/cachedContents/1234"})", body));
}
}

int main() {
    TestAws();
    TestVertex();
    TestRequests();
    std::cout << "LLM inference fixtures passed\n";
}
