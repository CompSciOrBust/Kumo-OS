#ifndef KUMO_MESSAGING_H
#define KUMO_MESSAGING_H

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { MessagingMaxPayloadBytes = 32 * 1024, MessagingMaxAttributesBytes = 8 * 1024,
       MessagingMaxMessageIdBytes = 256, MessagingMaxConfigBytes = 64 * 1024 };
// Management calls open msg:cfg on demand. JSON is UTF-8 without a terminator.
Result messagingConfigAdd(const char *json, size_t size, bool persistent);
Result messagingConfigRemovePublisher(const char *alias, bool persistent);
Result messagingConfigRemoveSubscription(const char *alias, bool persistent);
Result messagingConfigRemoveCredential(const char *alias, bool persistent);

#define MESSAGING_RESULT_CREDENTIAL_IN_USE MAKERESULT(493, 7)

typedef struct { Service session; } MessagingPublisher;
typedef struct { Service session; } MessagingSubscription;
typedef struct { Service session; } MessagingPublishOperation;

typedef enum {
    MessagingOk, MessagingPending, MessagingBusy, MessagingInvalidArgument, MessagingUnavailable,
    MessagingAccessDenied, MessagingNotFound, MessagingOutcomeUnknown, MessagingBufferTooSmall,
    MessagingWouldBlock, MessagingStaleReceipt
} MessagingStatus;

typedef struct {
    void *payload;
    size_t payload_capacity;
    char *attributes;
    size_t attributes_capacity;
    char *message_id;
    size_t message_id_capacity;
} MessagingReceiveBuffers;

typedef struct {
    MessagingStatus status;
    u64 receipt;
    const void *payload;
    size_t payload_size;
    const char *attributes;
    size_t attributes_size;
    const char *message_id;
    size_t message_id_size;
} MessagingMessage;

typedef struct {
    MessagingStatus status;
    size_t message_id_size;
} MessagingPublishResult;

typedef enum { MessagingReceiveAck, MessagingReceiveNack } MessagingReceiveAction;
typedef MessagingReceiveAction (*MessagingReceiveCallback)(const MessagingMessage *message, void *user_data);

typedef struct {
    MessagingMessage message;
    MessagingStatus settlement_status;
} MessagingReceiveResult;

// Opens only the relevant service port. Pass zero-initialized or closed handles.
Result messagingOpenPublisher(const char *alias, MessagingPublisher *out);
Result messagingOpenSubscription(const char *alias, MessagingSubscription *out);
void messagingClosePublisher(MessagingPublisher *publisher);
void messagingCloseSubscription(MessagingSubscription *subscription);
Result messagingCreatePublishOperation(MessagingPublisher *publisher, MessagingPublishOperation *out);
void messagingClosePublishOperation(MessagingPublishOperation *operation);
Result messagingBeginPublish(MessagingPublishOperation *operation, const void *payload, size_t size,
                             const char *attributes_json, MessagingStatus *status);
Result messagingGetPublishEvent(MessagingPublishOperation *operation, Event *out);
Result messagingGetPublishResult(MessagingPublishOperation *operation, char *id, size_t capacity,
                                MessagingPublishResult *out);
// A timeout can leave the publish outcome unknown. The helper never resubmits.
Result messagingPublishAndWait(MessagingPublisher *publisher, const void *payload, size_t size,
                               const char *attributes_json, char *id, size_t capacity, u64 timeout_ns,
                               MessagingPublishResult *out);
// Opens and closes a publisher for one send. Same result and timeout semantics as messagingPublishAndWait.
Result messagingPublishAndWaitByAlias(const char *alias, const void *payload, size_t size,
                                      const char *attributes_json, char *id, size_t capacity, u64 timeout_ns,
                                      MessagingPublishResult *out);
// Close imported events with eventClose. Drain receive until MessagingWouldBlock.
// Received views borrow buffers. Short-buffer sizes are returned with null data.
Result messagingGetReadableEvent(MessagingSubscription *subscription, Event *out);
Result messagingTryReceive(MessagingSubscription *subscription, const MessagingReceiveBuffers *buffers,
                           MessagingMessage *out);
Result messagingAck(MessagingSubscription *subscription, u64 receipt, MessagingStatus *status);
Result messagingNack(MessagingSubscription *subscription, u64 receipt, MessagingStatus *status);
Result messagingGetSettlementEvent(MessagingSubscription *subscription, u64 receipt, Event *out);
Result messagingGetSettlement(MessagingSubscription *subscription, u64 receipt, MessagingStatus *status);
Result messagingAckAndWait(MessagingSubscription *subscription, u64 receipt, u64 timeout_ns,
                           MessagingStatus *status);
// Processes at most one delivery. The callback borrows the message and returns its settlement action.
// The timeout is shared by the readable and settlement waits after the subscription opens.
// The callback runs synchronously. Inspect both statuses after a successful Result.
// A settlement wait failure can leave a submitted Ack or Nack pending.
Result messagingReceiveAndWaitByAlias(const char *alias, const MessagingReceiveBuffers *buffers,
                                      MessagingReceiveCallback callback, void *user_data, u64 timeout_ns,
                                      MessagingReceiveResult *out);

typedef struct {
    u32 major, minor, capabilities, max_alias_bytes;
} MessagingProtocol;
Result messagingGetProtocol(bool input, MessagingProtocol *out);

#ifdef __cplusplus
}
#endif

#endif
