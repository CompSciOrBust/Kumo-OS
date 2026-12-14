#pragma once
#include "config.hpp"
#include "stream.hpp"
#include <kumo/llm.h>
#include <atomic>

namespace kumo::llm {
struct Outcome {
    LlmStatus status;
    unsigned http_status = 0;
    LlmUsage usage{};
    LlmFinishReason finish = LlmFinishUnknown;
};

bool PrepareRequest(const Target &target, std::string_view input, std::string &body, bool native = true);
Outcome Generate(Target &target, const std::string &body, const Emit &emit, const std::atomic_bool &cancelled);
}
