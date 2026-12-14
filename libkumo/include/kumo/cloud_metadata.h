#ifndef KUMO_CLOUD_METADATA_H
#define KUMO_CLOUD_METADATA_H

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CloudMetadataInstanceId, CloudMetadataInstanceName, CloudMetadataZone,
    CloudMetadataRegion, CloudMetadataPrivateIpv4,
    CloudMetadataInstanceType
} CloudMetadataField;

typedef struct {
    size_t bytes_written;
    size_t required_bytes;
    u32 remaining_lifetime_seconds;
} CloudMetadataOutput;

typedef enum { CloudMetadataOther, CloudMetadataGcp, CloudMetadataAws } CloudMetadataProvider;
typedef enum { CloudMetadataPending, CloudMetadataDetected, CloudMetadataInconclusive } CloudMetadataDetection;

#define CLOUD_METADATA_RESULT_BUFFER_TOO_SMALL MAKERESULT(492, 9)

// Output is valid on success and on a short buffer.
// Fields, tokens and credential documents are length-delimited.
Result cloudMetadataGetField(CloudMetadataField field, void *buffer, size_t capacity, CloudMetadataOutput *out);
// Appends a NUL on success. bytes_written excludes it and required_bytes includes it.
Result cloudMetadataGetSetting(const char *key, void *buffer, size_t capacity, CloudMetadataOutput *out);
Result cloudMetadataGetGcpAccessToken(void *buffer, size_t capacity, CloudMetadataOutput *out);
Result cloudMetadataGetAwsCredentials(void *buffer, size_t capacity, CloudMetadataOutput *out);
Result cloudMetadataGetProvider(CloudMetadataProvider *provider, CloudMetadataDetection *detection);

typedef enum { CloudMetadataFields, CloudMetadataSettings, CloudMetadataAuth } CloudMetadataPort;
typedef struct {
    u32 major, minor, capabilities;
} CloudMetadataProtocol;
Result cloudMetadataGetProtocol(CloudMetadataPort port, CloudMetadataProtocol *out);

#ifdef __cplusplus
}
#endif

#endif
