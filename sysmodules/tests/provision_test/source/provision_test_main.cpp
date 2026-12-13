#include <kumo/provision.h>

#include <cstdio>
#include <cstring>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(4096) static char heap[1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    if (R_FAILED(smInitialize()))
        svcExitProcess();
}
void __appExit() { smExit(); }
void __libnx_exit(int) { svcExitProcess(); }
}

namespace {
constexpr ProvisionRequestId Created{{1}}, Collision{{2}}, Uncertain{{3}}, Deleted{{4}}, Absent{{5}};
constexpr ProvisionSqsQueueSpec Queue{"eu-west-2"};
constexpr ProvisionDestroySpec Target{
    ProvisionSqsQueue,
    "https://sqs.eu-west-2.amazonaws.com/123456789012/hz-01000000000000000000000000000000",
    "eu-west-2",
    "123456789012",
};

unsigned failures = 0;

void Check(bool ok, const char *description) {
    if (ok)
        return;
    ++failures;
    svcOutputDebugString(description, std::strlen(description));
    svcOutputDebugString("\n", 1);
}

void CheckQueue(const ProvisionRequestId &id, u32 status, bool recover) {
    ProvisionSqsQueueResult result{};
    auto rc = recover ? provisionGetSqsQueueResult(&id, &result) : provisionCreateSqsQueue(&id, &Queue, &result);
    Check(R_SUCCEEDED(rc) && result.status == status, "unexpected queue result");
    if (status == ProvisionCreated)
        Check(std::strcmp(result.queue.url, Target.name) == 0, "queue URL or generated name differs");
    if (status == ProvisionConflict)
        Check(result.queue.url[0] == 0, "conflict exposed a queue reference");
    if (status == ProvisionOutcomeUnknown)
        Check(std::strstr(result.queue.url, "/hz-03000000000000000000000000000000") != nullptr,
              "unknown outcome lost the candidate URL");

    ProvisionSqsQueueResult retry{};
    rc = provisionCreateSqsQueue(&id, &Queue, &retry);
    Check(R_SUCCEEDED(rc) && std::memcmp(&retry, &result, sizeof(result)) == 0, "retry changed the journaled result");
}

void CheckDelete(const ProvisionRequestId &id, u32 http_status, bool recover) {
    ProvisionDestroyResult result{};
    auto rc = recover ? provisionGetDestroyResult(&id, &result) : provisionDestroy(&id, &Target, &result);
    Check(R_SUCCEEDED(rc) && result.status == ProvisionDestroyed && result.http_status == http_status &&
          std::memcmp(&result.target, &Target, sizeof(Target)) == 0, "unexpected destroy result");
    ProvisionDestroyResult retry{};
    rc = provisionDestroy(&id, &Target, &retry);
    Check(R_SUCCEEDED(rc) && std::memcmp(&result, &retry, sizeof(result)) == 0, "destroy retry changed the result");
}

void CheckAddressValidation() {
    auto wrong = Target;
    wrong.account[0] = '9';
    ProvisionDestroyResult result{};
    Check(provisionDestroy(&Absent, &wrong, &result) == PROVISION_RESULT(ProvisionInvalidArgument),
          "queue URL accepted with a mismatched account");
}
}

int main() {
    ProvisionSqsQueueResult result{};
    const auto rc = provisionGetSqsQueueResult(&Created, &result);
    const bool recover = R_SUCCEEDED(rc);
    Check(recover || rc == PROVISION_RESULT(ProvisionNotFound), "initial journal lookup failed");
    CheckAddressValidation();
    CheckQueue(Created, ProvisionCreated, recover);
    CheckQueue(Collision, ProvisionConflict, recover);
    CheckQueue(Uncertain, ProvisionOutcomeUnknown, recover);

    constexpr ProvisionSqsQueueSpec OtherRegion{"us-east-1"};
    Check(provisionCreateSqsQueue(&Created, &OtherRegion, &result) == PROVISION_RESULT(ProvisionRequestMismatch),
          "request ID accepted changed parameters");
    CheckDelete(Deleted, 200, recover);
    CheckDelete(Absent, 400, recover);

    if (recover) {
        ProvisionDestroyResult destroyed{};
        Check(R_SUCCEEDED(provisionAcknowledgeSqsQueueResult(&Created)) &&
              provisionGetSqsQueueResult(&Created, &result) == PROVISION_RESULT(ProvisionNotFound),
              "queue acknowledgement failed");
        Check(R_SUCCEEDED(provisionAcknowledgeDestroyResult(&Deleted)) &&
              provisionGetDestroyResult(&Deleted, &destroyed) == PROVISION_RESULT(ProvisionNotFound),
              "destroy acknowledgement failed");
    }

    char line[100];
    const int size = std::snprintf(line, sizeof(line), "[provision_test] %s failures=%u\n",
                                   recover ? "RECOVER" : "CREATE", failures);
    svcOutputDebugString(line, size);
    return failures != 0;
}
