#pragma once
#include <kumo/llm.h>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace kumo::llm {
using Emit = std::function<bool(std::string_view type, std::string_view json, std::string_view text)>;
inline constexpr size_t MaxFrameBytes = 96 * 1024;

class Stream {
public:
    Stream(bool aws, const Emit &emit) : aws_(aws), emit_(emit) {}
    bool Feed(std::string_view bytes);
    bool Complete() const;
    const LlmUsage &Usage() const { return usage_; }
    LlmFinishReason FinishReason() const { return finish_; }
    bool ProviderError() const { return provider_error_; }

private:
    bool ParseAws(size_t frame);
    bool ParseSse(std::string_view line);
    bool EmitJson(std::string_view type, std::string_view json);

    bool aws_;
    const Emit &emit_;
    std::string pending_, data_;
    LlmUsage usage_{};
    LlmFinishReason finish_ = LlmFinishUnknown;
    bool vertex_tool_ = false;
    bool finished_ = false;
    bool metadata_ = false;
    bool provider_error_ = false;
};
}
