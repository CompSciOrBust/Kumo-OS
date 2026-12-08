#ifndef KUMO_API_GATEWAY_H
#define KUMO_API_GATEWAY_H

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ApiGatewayClient ApiGatewayClient;
typedef enum { ApiGatewayGet = 1, ApiGatewayPost, ApiGatewayPut, ApiGatewayPatch, ApiGatewayDelete } ApiGatewayMethod;
typedef struct {
    const char *data;
    size_t size;
} ApiGatewayText;
typedef struct {
    ApiGatewayText name, value;
} ApiGatewayHeader;
enum { ApiGatewayMaxHeaders = 32 };
typedef struct {
    u32 id;
    ApiGatewayMethod method;
    const char *path;
    u64 max_body;
    bool websocket;
    bool streaming;
} ApiGatewayRoute;
typedef struct {
    u64 sequence, deadline;
    u8 request_id[16];
    u32 route_id;
    ApiGatewayMethod method;
    u8 transport;
    ApiGatewayText path, query;
    ApiGatewayHeader headers[ApiGatewayMaxHeaders];
    size_t header_count;
    const void *body;
    size_t body_size;
    bool streaming_body;
} ApiGatewayRequest;

// Pass a pointer initialized to NULL. Serialize operations on one client.
Result apiGatewayConnect(ApiGatewayClient **out);
void apiGatewayClose(ApiGatewayClient **client);
Result apiGatewayGetProtocol(ApiGatewayClient *client, u16 *major, u16 *minor);
Result apiGatewayRegister(ApiGatewayClient *client, const ApiGatewayRoute *routes, size_t count);
Result apiGatewayUnregister(ApiGatewayClient *client);
Result apiGatewayWait(ApiGatewayClient *client, u64 timeout_ns);
// Request views borrow the claim buffer.
Result apiGatewayClaim(ApiGatewayClient *client, void *buffer, size_t capacity, ApiGatewayRequest *out);
Result apiGatewayComplete(ApiGatewayClient *client, u64 sequence, u16 status,
                          const ApiGatewayHeader *headers, size_t count, const void *body,
                          size_t body_size, void *scratch, size_t scratch_size);
Result apiGatewayReadBody(ApiGatewayClient *client, u64 sequence, void *buffer, size_t capacity,
                          size_t *bytes_read, bool *end);
Result apiGatewayAbandonBody(ApiGatewayClient *client, u64 sequence);
Result apiGatewayCheckClaim(ApiGatewayClient *client, u64 sequence, bool *cancelled);
Result apiGatewayBeginStream(ApiGatewayClient *client, u64 sequence, u16 status,
                             const ApiGatewayHeader *headers, size_t count, u64 length, bool chunked);
Result apiGatewayWriteStream(ApiGatewayClient *client, u64 sequence, const void *block, size_t size);
Result apiGatewayEndStream(ApiGatewayClient *client, u64 sequence, bool abort_stream);

typedef enum { ApiGatewayWsNone, ApiGatewayWsOpen, ApiGatewayWsMessage, ApiGatewayWsClosed } ApiGatewayWebSocketEventType;
typedef enum { ApiGatewayWsNoOpcode, ApiGatewayWsText, ApiGatewayWsBinary } ApiGatewayWebSocketOpcode;
typedef struct {
    u64 channel;
    ApiGatewayWebSocketEventType type;
    ApiGatewayWebSocketOpcode opcode;
    u16 close_code;
    const void *payload;
    size_t payload_size;
} ApiGatewayWebSocketEvent;

Result apiGatewayClaimWebSocket(ApiGatewayClient *client, void *buffer, size_t capacity,
                                 ApiGatewayWebSocketEvent *out);
Result apiGatewayDecodeWebSocketOpen(const ApiGatewayWebSocketEvent *event, ApiGatewayRequest *out);
Result apiGatewayAcceptWebSocket(ApiGatewayClient *client, u64 channel);
Result apiGatewayRejectWebSocket(ApiGatewayClient *client, u64 channel);
Result apiGatewaySendText(ApiGatewayClient *client, u64 channel, ApiGatewayText text);
Result apiGatewaySendBinary(ApiGatewayClient *client, u64 channel, const void *data, size_t size);
Result apiGatewayCloseWebSocket(ApiGatewayClient *client, u64 channel, u16 code, const char *reason);

#ifdef __cplusplus
}
#endif

#endif
