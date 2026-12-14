#pragma once
#include <kumo/llm.h>

namespace kumo::llm::wire {
inline constexpr char ServiceName[] = "llm:use";
enum RootCommand : u32 { OpenOperation };
enum OperationCommand : u32 { Begin, GetEvent, Read, Cancel, GetModelInfo, GetUsage, BeginNative };
static_assert(sizeof(LlmReadResult) == LlmReadResult::WireBytes);
static_assert(sizeof(LlmModelInfo) == LlmModelInfo::WireBytes);
static_assert(sizeof(LlmUsage) == LlmUsage::WireBytes);
}
