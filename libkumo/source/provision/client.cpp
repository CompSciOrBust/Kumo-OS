#include <provision/protocol.hpp>

#include <algorithm>
#include <cstring>

using namespace kumo::provision::wire;

namespace {
constexpr Result Invalid = PROVISION_RESULT(ProvisionInvalidArgument);

template <typename In, typename Out>
Result RequestWithResult(Command command, const In &input, Out &output) {
    Service service{};
    Result rc = smGetService(&service, ServiceName);
    if (R_SUCCEEDED(rc)) {
        rc = serviceDispatch(&service, command,
                             .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
                                              SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                             .buffers = {{&input, sizeof(input)}, {&output, sizeof(output)}});
        serviceClose(&service);
    }
    return rc;
}

Result Acknowledge(Command command, const ProvisionRequestId *id) {
    if (!id)
        return Invalid;
    Service service{};
    Result rc = smGetService(&service, ServiceName);
    if (R_SUCCEEDED(rc)) {
        const AcknowledgeRequest request{*id};
        rc = serviceDispatchIn(&service, command, request);
        serviceClose(&service);
    }
    return rc;
}
}

Result provisionCreateBucket(const ProvisionRequestId *id, const ProvisionBucketSpec *spec,
                             ProvisionBucketResult *out) {
    return id && spec && out ? RequestWithResult(CreateBucket, CreateRequest{*id, *spec}, *out) : Invalid;
}

Result provisionGetBucketResult(const ProvisionRequestId *id, ProvisionBucketResult *out) {
    return id && out ? RequestWithResult(GetBucketResult, *id, *out) : Invalid;
}

Result provisionAcknowledgeBucketResult(const ProvisionRequestId *id) {
    return Acknowledge(AcknowledgeBucketResult, id);
}

Result provisionCreateSqsQueue(const ProvisionRequestId *id, const ProvisionSqsQueueSpec *spec,
                               ProvisionSqsQueueResult *out) {
    return id && spec && out ? RequestWithResult(CreateSqsQueue, CreateQueueRequest{*id, *spec}, *out) : Invalid;
}

Result provisionGetSqsQueueResult(const ProvisionRequestId *id, ProvisionSqsQueueResult *out) {
    return id && out ? RequestWithResult(GetSqsQueueResult, *id, *out) : Invalid;
}

Result provisionAcknowledgeSqsQueueResult(const ProvisionRequestId *id) {
    return Acknowledge(AcknowledgeSqsQueueResult, id);
}

Result provisionCreatePubSubTopic(const ProvisionRequestId *id, const ProvisionPubSubTopicSpec *spec,
                                 ProvisionPubSubResult *out) {
    return id && spec && out ? RequestWithResult(CreatePubSubTopic, CreateTopicRequest{*id, *spec}, *out)
                             : Invalid;
}

Result provisionGetPubSubTopicResult(const ProvisionRequestId *id, ProvisionPubSubResult *out) {
    return id && out ? RequestWithResult(GetPubSubTopicResult, *id, *out) : Invalid;
}

Result provisionAcknowledgePubSubTopicResult(const ProvisionRequestId *id) {
    return Acknowledge(AcknowledgePubSubTopicResult, id);
}

Result provisionCreatePubSubPullSubscription(const ProvisionRequestId *id, const ProvisionPubSubPullSubscriptionSpec *spec,
                                 ProvisionPubSubResult *out) {
    return id && spec && out ? RequestWithResult(CreatePubSubPullSubscription, CreatePullSubscriptionRequest{*id, *spec}, *out)
                             : Invalid;
}

Result provisionGetPubSubPullSubscriptionResult(const ProvisionRequestId *id, ProvisionPubSubResult *out) {
    return id && out ? RequestWithResult(GetPubSubPullSubscriptionResult, *id, *out) : Invalid;
}

Result provisionAcknowledgePubSubPullSubscriptionResult(const ProvisionRequestId *id) {
    return Acknowledge(AcknowledgePubSubPullSubscriptionResult, id);
}

Result provisionDestroy(const ProvisionRequestId *id, const ProvisionDestroySpec *spec, ProvisionDestroyResult *out) {
    return id && spec && out ? RequestWithResult(DestroyResource, CreateResourceRequest{*id, *spec}, *out) : Invalid;
}

Result provisionGetDestroyResult(const ProvisionRequestId *id, ProvisionDestroyResult *out) {
    return id && out ? RequestWithResult(GetDestroyResult, *id, *out) : Invalid;
}

Result provisionAcknowledgeDestroyResult(const ProvisionRequestId *id) {
    return Acknowledge(AcknowledgeDestroyResult, id);
}

namespace {
template <typename In>
Result SubmitVm(Command command, const In &input) {
    Service service{};
    Result rc = smGetService(&service, ServiceName);
    if (R_SUCCEEDED(rc)) {
        rc = serviceDispatch(&service, command,
                             .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                             .buffers = {{&input, sizeof(input)}});
        serviceClose(&service);
    }
    return rc;
}
}

Result provisionCreateVm(const ProvisionRequestId *id, const char *template_alias) {
    if (!id || !template_alias)
        return Invalid;
    VmLaunchRequest request{*id, {}};
    const auto size = strnlen(template_alias, sizeof(request.spec.alias));
    if (!size || size == sizeof(request.spec.alias))
        return Invalid;
    std::memcpy(request.spec.alias, template_alias, size);
    return SubmitVm(CreateVm, request);
}

Result provisionTerminateVm(const ProvisionRequestId *id, const ProvisionVmRef *vm) {
    return id && vm ? SubmitVm(TerminateVm, VmTerminateRequest{*id, *vm}) : Invalid;
}

Result provisionGetVmResult(const ProvisionRequestId *id, ProvisionVmResult *out) {
    return id && out ? RequestWithResult(GetVmResult, *id, *out) : Invalid;
}

Result provisionWaitVmResult(const ProvisionRequestId *id, u64 timeout_ns, ProvisionVmResult *out) {
    const auto start = armGetSystemTick();
    for (;;) {
        const auto rc = provisionGetVmResult(id, out);
        if (R_FAILED(rc) || out->status != ProvisionPending)
            return rc;
        const auto elapsed = armTicksToNs(armGetSystemTick() - start);
        if (elapsed >= timeout_ns)
            return KERNELRESULT(TimedOut);
        svcSleepThread(std::min<u64>(timeout_ns - elapsed, 250'000'000));
    }
}

Result provisionAcknowledgeVmResult(const ProvisionRequestId *id) {
    return Acknowledge(AcknowledgeVmResult, id);
}
