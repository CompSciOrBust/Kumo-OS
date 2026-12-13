#include <kumo/provision.h>
#include <kumo/vm.h>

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
void CheckVm(u8 launch_number, u8 terminate_number, const char *alias, u32 provider, bool recover) {
    const ProvisionRequestId launch{{launch_number}}, terminate{{terminate_number}};
    ProvisionVmResult vm{};
    if (!recover) {
        Check(R_SUCCEEDED(provisionCreateVm(&launch, alias)), "VM submission failed");
        Check(provisionCreateVm(&launch, "different-template") == PROVISION_RESULT(ProvisionRequestMismatch),
              "VM request ID accepted different template");
        Check(R_SUCCEEDED(provisionCreateVm(&launch, alias)), "VM submission retry failed");
    }
    const auto rc = recover ? provisionGetVmResult(&launch, &vm)
                            : provisionWaitVmResult(&launch, 20'000'000'000ULL, &vm);
    Check(R_SUCCEEDED(rc) && vm.status == ProvisionCreated && vm.vm.provider == provider, "VM launch failed");
    if (R_FAILED(rc) || vm.status != ProvisionCreated)
        return;
    if (!recover && provider == ProvisionAws) {
        char cfg[512];
        int size = std::snprintf(cfg, sizeof(cfg),
            "{\"instances\":{\"worker\":{\"provider\":\"aws\",\"region\":\"%s\","
            "\"instance_id\":\"%s\",\"actions\":[\"state\"]}}}", vm.vm.region, vm.vm.instance);
        Check(size > 0 && size < static_cast<int>(sizeof(cfg)) && R_SUCCEEDED(vmConfigAdd(cfg, size, true)),
              "could not register the provisioned VM alias");
        VmOperation op{};
        Check(R_SUCCEEDED(vmOpenOperation("worker", &op)), "could not open the registered VM alias");
        vmCloseOperation(&op);
        Check(R_SUCCEEDED(vmConfigRemoveInstance("worker", true)), "could not remove the VM alias");
    }
    if (!recover && provider == ProvisionGcp) {
        auto stale = vm.vm;
        std::strcpy(stale.numeric_id, "987654321");
        const ProvisionRequestId wrong{{9}};
        ProvisionVmResult outcome{};
        Check(R_SUCCEEDED(provisionTerminateVm(&wrong, &stale)) &&
              R_SUCCEEDED(provisionWaitVmResult(&wrong, 20'000'000'000ULL, &outcome)) &&
              outcome.status == ProvisionConflict, "GCE replacement was not rejected");
    }
    if (!recover)
        Check(R_SUCCEEDED(provisionTerminateVm(&terminate, &vm.vm)), "VM terminate submission failed");
    ProvisionVmResult deleted{};
    const auto wait = recover ? provisionGetVmResult(&terminate, &deleted)
                              : provisionWaitVmResult(&terminate, 20'000'000'000ULL, &deleted);
    Check(R_SUCCEEDED(wait) && deleted.status == ProvisionDestroyed &&
          std::memcmp(&vm.vm, &deleted.vm, sizeof(vm.vm)) == 0, "VM termination failed");
    if (recover) {
        Check(R_SUCCEEDED(provisionAcknowledgeVmResult(&launch)) &&
              provisionGetVmResult(&launch, &vm) == PROVISION_RESULT(ProvisionNotFound),
              "VM result acknowledgement failed");
    }
}

void CheckPendingRecovery(bool recover) {
    const ProvisionRequestId id{{11}};
    ProvisionVmResult result{};
    if (recover) {
        Check(R_SUCCEEDED(provisionWaitVmResult(&id, 20'000'000'000ULL, &result)) &&
              result.status == ProvisionCreated && std::strcmp(result.vm.numeric_id, "2468") == 0,
              "pending GCE operation did not resume after reboot");
        return;
    }
    Check(R_SUCCEEDED(provisionCreateVm(&id, "worker-gcp")), "could not submit recovery fixture");
    for (int attempt = 0; attempt < 40; ++attempt) {
        if (R_FAILED(provisionGetVmResult(&id, &result)) || result.status != ProvisionPending)
            break;
        if (std::strcmp(result.vm.numeric_id, "2468") == 0)
            return;
        svcSleepThread(250'000'000);
    }
    Check(false, "GCE checkpoint was not persisted");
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
    CheckVm(6, 7, "worker-aws", ProvisionAws, recover);
    CheckVm(8, 10, "worker-gcp", ProvisionGcp, recover);

    if (recover) {
        ProvisionDestroyResult destroyed{};
        Check(R_SUCCEEDED(provisionAcknowledgeSqsQueueResult(&Created)) &&
              provisionGetSqsQueueResult(&Created, &result) == PROVISION_RESULT(ProvisionNotFound),
              "queue acknowledgement failed");
        Check(R_SUCCEEDED(provisionAcknowledgeDestroyResult(&Deleted)) &&
              provisionGetDestroyResult(&Deleted, &destroyed) == PROVISION_RESULT(ProvisionNotFound),
              "destroy acknowledgement failed");
    }

    CheckPendingRecovery(recover);

    char line[100];
    const int size = std::snprintf(line, sizeof(line), "[provision_test] %s failures=%u\n",
                                   recover ? "RECOVER" : "CREATE", failures);
    svcOutputDebugString(line, size);
    return failures != 0;
}
