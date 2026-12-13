#pragma once

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ProvisionAws = 1,
    ProvisionGcp = 2,
} ProvisionProvider;

typedef enum {
    ProvisionCreated = 1,
    ProvisionConflict,
    ProvisionRejected,
    ProvisionOutcomeUnknown,
    ProvisionDestroyed,
    ProvisionPending,
} ProvisionStatus;

typedef enum {
    ProvisionInvalidArgument = 1,
    ProvisionNotFound,
    ProvisionRequestMismatch,
    ProvisionStorageError,
    ProvisionBusy,
    ProvisionUnavailable,
} ProvisionError;

#define PROVISION_RESULT(error) MAKERESULT(496, (error))

typedef struct {
    u8 bytes[16];
} ProvisionRequestId;

typedef struct {
    u32 provider;
    char name[64];
    char location[32];
    char project[24]; // Decimal GCP project number. Empty for AWS.
} ProvisionBucketSpec;

typedef struct {
    u32 provider;
    char name[64];
    char location[32];
    char account[24]; // AWS account ID or GCP project number.
} ProvisionBucketRef;

typedef struct {
    u32 status;
    u32 http_status;
    // A created resource on ProvisionCreated, an attempted reference on ProvisionOutcomeUnknown.
    ProvisionBucketRef bucket;
} ProvisionBucketResult;

// Use a fresh nonzero ID for each logical request. Zero-fill all string fields.
Result provisionCreateBucket(const ProvisionRequestId *id, const ProvisionBucketSpec *spec,
                             ProvisionBucketResult *out);
Result provisionGetBucketResult(const ProvisionRequestId *id, ProvisionBucketResult *out);
// Call after durably consuming the result. Never submit the acknowledged ID again.
Result provisionAcknowledgeBucketResult(const ProvisionRequestId *id);

typedef struct {
    char region[32];
} ProvisionSqsQueueSpec;

typedef struct {
    char region[32];
    char account[24];
    char url[160];
} ProvisionSqsQueueRef;

typedef struct {
    u32 status;
    u32 http_status;
    // A created queue on ProvisionCreated, an attempted reference on ProvisionOutcomeUnknown.
    ProvisionSqsQueueRef queue;
} ProvisionSqsQueueResult;

// Use a fresh random 128-bit ID. The physical name is hz-<lowercase hex ID>.
Result provisionCreateSqsQueue(const ProvisionRequestId *id, const ProvisionSqsQueueSpec *spec,
                               ProvisionSqsQueueResult *out);
Result provisionGetSqsQueueResult(const ProvisionRequestId *id, ProvisionSqsQueueResult *out);
Result provisionAcknowledgeSqsQueueResult(const ProvisionRequestId *id);

enum { ProvisionPubSubNameBytes = 344 };

typedef struct {
    char name[ProvisionPubSubNameBytes]; // projects/PROJECT/topics/TOPIC
} ProvisionPubSubTopicSpec;

typedef struct {
    char name[ProvisionPubSubNameBytes]; // projects/PROJECT/subscriptions/SUBSCRIPTION
    char topic[ProvisionPubSubNameBytes]; // Fully qualified name of an existing topic.
} ProvisionPubSubPullSubscriptionSpec;

typedef struct {
    char name[ProvisionPubSubNameBytes];
} ProvisionPubSubRef;

typedef struct {
    u32 status;
    u32 http_status;
    // A created resource on ProvisionCreated, an attempted name on ProvisionOutcomeUnknown.
    ProvisionPubSubRef resource;
} ProvisionPubSubResult;

Result provisionCreatePubSubTopic(const ProvisionRequestId *id, const ProvisionPubSubTopicSpec *spec,
                                 ProvisionPubSubResult *out);
Result provisionGetPubSubTopicResult(const ProvisionRequestId *id, ProvisionPubSubResult *out);
Result provisionAcknowledgePubSubTopicResult(const ProvisionRequestId *id);

Result provisionCreatePubSubPullSubscription(const ProvisionRequestId *id,
                                            const ProvisionPubSubPullSubscriptionSpec *spec,
                                            ProvisionPubSubResult *out);
Result provisionGetPubSubPullSubscriptionResult(const ProvisionRequestId *id, ProvisionPubSubResult *out);
Result provisionAcknowledgePubSubPullSubscriptionResult(const ProvisionRequestId *id);

typedef enum {
    ProvisionS3Bucket = 1,
    ProvisionGcsBucket,
    ProvisionSqsQueue,
    ProvisionPubSubTopic,
    ProvisionPubSubSubscription,
} ProvisionResourceKind;

typedef struct {
    u32 kind;
    char name[ProvisionPubSubNameBytes]; // Bucket name, queue URL, or fully qualified Pub/Sub name.
    char location[32]; // Required for S3, GCS, and SQS. Empty for Pub/Sub.
    char account[24]; // AWS account or GCP project number. Empty for Pub/Sub.
} ProvisionDestroySpec;

typedef struct {
    u32 status;
    u32 http_status;
    ProvisionDestroySpec target;
} ProvisionDestroyResult;

// Use a fresh ID and a reference whose physical name has not been reused.
Result provisionDestroy(const ProvisionRequestId *id, const ProvisionDestroySpec *spec,
                        ProvisionDestroyResult *out);
Result provisionGetDestroyResult(const ProvisionRequestId *id, ProvisionDestroyResult *out);
Result provisionAcknowledgeDestroyResult(const ProvisionRequestId *id);

typedef struct {
    u32 provider;
    char region[32];  // EC2 region
    char account[24]; // EC2 account
    char project[64]; // GCE project
    char zone[32];    // GCE zone
    char instance[64]; // EC2 instance ID or GCE instance name
    char numeric_id[24]; // GCE incarnation ID
} ProvisionVmRef;

typedef struct {
    u32 status;
    u32 http_status;
    ProvisionVmRef vm;
} ProvisionVmResult;

// Submit one VM operation with a fresh, nonzero UUID. IDs are shared across create and terminate.
// A successful IPC submit journals the request. Poll/wait for the operation status separately.
Result provisionCreateVm(const ProvisionRequestId *id, const char *template_alias);
Result provisionTerminateVm(const ProvisionRequestId *id, const ProvisionVmRef *vm);
Result provisionGetVmResult(const ProvisionRequestId *id, ProvisionVmResult *out);
Result provisionWaitVmResult(const ProvisionRequestId *id, u64 timeout_ns, ProvisionVmResult *out);
Result provisionAcknowledgeVmResult(const ProvisionRequestId *id);

#ifdef __cplusplus
}
#endif
