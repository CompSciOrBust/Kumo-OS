#pragma once

#include <kumo/provision.h>

namespace kumo::provision::wire {
inline constexpr char ServiceName[] = "prov";
enum Command : u32 {
    CreateBucket, GetBucketResult, AcknowledgeBucketResult,
    CreateSqsQueue, GetSqsQueueResult, AcknowledgeSqsQueueResult,
    CreatePubSubTopic, GetPubSubTopicResult, AcknowledgePubSubTopicResult,
    CreatePubSubPullSubscription, GetPubSubPullSubscriptionResult, AcknowledgePubSubPullSubscriptionResult,
    DestroyResource, GetDestroyResult, AcknowledgeDestroyResult,
};

template <typename Spec>
struct CreateResourceRequest {
    ProvisionRequestId id;
    Spec spec;
};

using CreateRequest = CreateResourceRequest<ProvisionBucketSpec>;
using CreateQueueRequest = CreateResourceRequest<ProvisionSqsQueueSpec>;
using CreateTopicRequest = CreateResourceRequest<ProvisionPubSubTopicSpec>;
using CreatePullSubscriptionRequest = CreateResourceRequest<ProvisionPubSubPullSubscriptionSpec>;

struct AcknowledgeRequest {
    static constexpr size_t WireBytes = 16;
    ProvisionRequestId id;
};

static_assert(sizeof(CreateResourceRequest<ProvisionDestroySpec>) == 420);
static_assert(sizeof(ProvisionDestroyResult) == 412);
static_assert(sizeof(CreateTopicRequest) == 360);
static_assert(sizeof(CreatePullSubscriptionRequest) == 704);
static_assert(sizeof(ProvisionPubSubResult) == 352);
static_assert(sizeof(CreateQueueRequest) == 48);
static_assert(sizeof(ProvisionSqsQueueResult) == 224);
static_assert(sizeof(CreateRequest) == 140);
static_assert(sizeof(ProvisionBucketResult) == 132);
}
