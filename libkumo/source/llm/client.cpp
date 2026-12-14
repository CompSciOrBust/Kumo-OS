#include <llm/protocol.hpp>
#include <cstring>

using namespace kumo::llm::wire;
namespace {
constexpr Result Invalid = LLM_RESULT_FROM_STATUS(LlmInvalidArgument);
bool Active(LlmOperation *operation) {
    return operation && serviceIsActive(&operation->session);
}
}

Result llmOpenOperation(const char *alias, LlmOperation *out) {
    if (!alias || !out || Active(out))
        return Invalid;
    const auto length = strnlen(alias, LlmMaxAliasBytes + 1);
    if (!length || length > LlmMaxAliasBytes)
        return Invalid;
    Service root{};
    const auto opened = smGetService(&root, ServiceName);
    if (R_FAILED(opened))
        return opened;
    const auto result = serviceDispatch(&root, OpenOperation,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
        .buffers = {{alias, length}}, .out_num_objects = 1, .out_objects = &out->session);
    serviceClose(&root);
    return result;
}

void llmCloseOperation(LlmOperation *operation) {
    if (Active(operation)) {
        llmCancel(operation);
        serviceClose(&operation->session);
    }
}

namespace {
Result BeginRequest(LlmOperation *operation, const void *json, size_t size, u32 command) {
    if (!Active(operation) || !json || !size || size > LlmMaxRequestBytes)
        return Invalid;
    return serviceDispatch(&operation->session, command,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In}, .buffers = {{json, size}});
}

}

Result llmBegin(LlmOperation *operation, const void *json, size_t size) {
    return BeginRequest(operation, json, size, Begin);
}

Result llmBeginNative(LlmOperation *operation, const void *json, size_t size) {
    return BeginRequest(operation, json, size, BeginNative);
}

Result llmGetEvent(LlmOperation *operation, Event *out) {
    if (!Active(operation) || !out)
        return Invalid;
    Handle handle = INVALID_HANDLE;
    const auto result = serviceDispatch(&operation->session, GetEvent,
        .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &handle);
    if (R_SUCCEEDED(result))
        eventLoadRemote(out, handle, false);
    return result;
}

Result llmRead(LlmOperation *operation, void *buffer, size_t capacity, LlmReadResult *out) {
    if (!Active(operation) || !out || (capacity && !buffer))
        return Invalid;
    return serviceDispatchOut(&operation->session, Read, *out,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out}, .buffers = {{buffer, capacity}});
}

Result llmCancel(LlmOperation *operation) {
    return Active(operation) ? serviceDispatch(&operation->session, Cancel) : Invalid;
}

Result llmGetModelInfo(LlmOperation *operation, LlmModelInfo *out, char *model) {
    if (!Active(operation) || !out)
        return Invalid;
    char ignored[LlmMaxModelBytes + 1];
    return serviceDispatchOut(&operation->session, GetModelInfo, *out,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
        .buffers = {{model ? model : ignored, sizeof(ignored)}});
}

Result llmGetUsage(LlmOperation *operation, LlmUsage *out) {
    if (!Active(operation) || !out)
        return Invalid;
    return serviceDispatchOut(&operation->session, GetUsage, *out);
}
