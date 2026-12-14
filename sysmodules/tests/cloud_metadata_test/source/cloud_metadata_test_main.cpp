#include <kumo/cloud_metadata.h>
#include <cloud_metadata/client.hpp>
#include <cloud_metadata/aws_signing.hpp>
#include <string>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <initializer_list>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(0x1000) static char heap[1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    if (R_FAILED(smInitialize()))
        svcExitProcess();
}

void __appExit() {
    smExit();
}

void __libnx_exit(int) {
    svcExitProcess();
}
}

void log(const char *s) {
    svcOutputDebugString(s, std::strlen(s));
}

int main() {
    using namespace cloud_metadata;
    Service service{};
    Result rc = 0;
    int failures = 0;
    for (int i = 0; i < 120; ++i) {
        rc = client::Connect(service);
        if (R_SUCCEEDED(rc))
            break;
        svcSleepThread(250000000);
    }
    if (R_FAILED(rc)) {
        log("[cloud_test] FAIL connect\n");
        return 1;
    }

    std::string authorization;
    const std::string canonical = "GET\n/\nAction=ListUsers&Version=2010-05-08\n"
                                  "content-type:application/x-www-form-urlencoded; charset=utf-8\n"
                                  "host:iam.amazonaws.com\nx-amz-date:20150830T123600Z\n\n"
                                  "content-type;host;x-amz-date\n"
                                  "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    if (!client::SignAwsV4("AKIDEXAMPLE", "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", "20150830T123600Z",
                           "us-east-1", "iam", canonical, "content-type;host;x-amz-date", authorization) ||
        authorization != "AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/20150830/us-east-1/iam/aws4_request, "
                         "SignedHeaders=content-type;host;x-amz-date, "
                         "Signature=5d672d79c15b13162d9279b0855cfba6789a8edb4c82c400e06b5924a6f2b5d7") {
        log("[cloud_test] FAIL sigv4\n");
        ++failures;
    }

    Protocol protocol{};
    if (R_FAILED(client::GetProtocol(service, protocol)) || protocol.major != 1 || protocol.minor != 1 ||
        protocol.capabilities != CapabilityInstanceFields) {
        log("[cloud_test] FAIL protocol\n");
        ++failures;
    }

    Service auth{};
    if (R_FAILED(client::ConnectAuth(auth))) {
        log("[cloud_test] FAIL connect cld:auth\n");
        serviceClose(&service);
        return 1;
    }
    Protocol auth_protocol{};
    if (R_FAILED(client::GetProtocol(auth, auth_protocol)) || auth_protocol.major != 1 ||
        auth_protocol.capabilities != (CapabilityGcpAccessToken | CapabilityAwsCredentials)) {
        log("[cloud_test] FAIL cld:auth protocol\n");
        ++failures;
    }
    char unauthorized[64]{};
    Output denied{};
    if (R_SUCCEEDED(client::GetGcpAccessToken(service, unauthorized, sizeof(unauthorized), denied)) ||
        R_SUCCEEDED(client::GetAwsCredentials(service, unauthorized, sizeof(unauthorized), denied)) ||
        R_SUCCEEDED(client::GetField(auth, Field::InstanceId, unauthorized, sizeof(unauthorized), denied))) {
        log("[cloud_test] FAIL metadata and credentials port separation\n");
        ++failures;
    }

    CloudMetadataProvider provider{};
    CloudMetadataDetection detection{};
    for (int i = 0; i < 100; ++i) {
        rc = cloudMetadataGetProvider(&provider, &detection);
        if (R_SUCCEEDED(rc) && detection == CloudMetadataDetected)
            break;
        svcSleepThread(250000000);
    }
    if (R_FAILED(rc)) {
        log("[cloud_test] FAIL detect\n");
        ++failures;
    }
    if (provider == CloudMetadataGcp && detection == CloudMetadataDetected) {
        log("[cloud_test] PROVIDER GCP\n");
        char buf[8192]{};
        CloudMetadataOutput out{};

        struct Check {
            CloudMetadataField field;
            const char *expected;
        };

        for (const auto &item : {Check{CloudMetadataInstanceId, "123456789"}, Check{CloudMetadataInstanceName, "test-vm"},
                                 Check{CloudMetadataPrivateIpv4, "10.1.2.3"},
                                 Check{CloudMetadataInstanceType, "t2a-standard-4"}}) {
            rc = cloudMetadataGetField(item.field, buf, sizeof(buf), &out);
            if (R_FAILED(rc) || std::string_view(buf, out.bytes_written) != item.expected) {
                log("[cloud_test] FAIL field\n");
                ++failures;
            }
        }

        rc = cloudMetadataGetField(CloudMetadataInstanceType, buf, 1, &out);
        if (rc != CLOUD_METADATA_RESULT_BUFFER_TOO_SMALL || out.bytes_written != 0 ||
            out.required_bytes != std::string_view("t2a-standard-4").size()) {
            log("[cloud_test] FAIL instance type small buffer\n");
            ++failures;
        }

        rc = cloudMetadataGetField(CloudMetadataZone, buf, sizeof(buf), &out);
        if (R_FAILED(rc) || std::string_view(buf, out.bytes_written) != "europe-west2-a") {
            log("[cloud_test] FAIL zone\n");
            ++failures;
        }

        rc = cloudMetadataGetField(CloudMetadataRegion, buf, sizeof(buf), &out);
        if (R_FAILED(rc) || std::string_view(buf, out.bytes_written) != "europe-west2") {
            log("[cloud_test] FAIL region\n");
            ++failures;
        }

        rc = cloudMetadataGetAwsCredentials(buf, sizeof(buf), &out);
        if (R_SUCCEEDED(rc)) {
            log("[cloud_test] FAIL gcp aws credentials\n");
            ++failures;
        }

        rc = cloudMetadataGetGcpAccessToken(buf, 1, &out);
        if (rc != CLOUD_METADATA_RESULT_BUFFER_TOO_SMALL || out.required_bytes != 10 || out.bytes_written) {
            log("[cloud_test] FAIL small\n");
            ++failures;
        }

        rc = cloudMetadataGetGcpAccessToken(buf, sizeof(buf), &out);
        if (R_FAILED(rc) || std::string_view(buf, out.bytes_written) != "test-token" ||
            out.remaining_lifetime_seconds < 1) {
            log("[cloud_test] FAIL token\n");
            ++failures;
        }
    } else if (provider == CloudMetadataAws && detection == CloudMetadataDetected) {
        log("[cloud_test] PROVIDER AWS\n");
        char b[32]{};
        CloudMetadataOutput out{};

        struct Check {
            CloudMetadataField field;
            const char *expected;
        };

        for (const auto &item : {Check{CloudMetadataInstanceId, "i-test"},
                                 Check{CloudMetadataInstanceName, "aws-test-vm"}, Check{CloudMetadataZone, "eu-west-2a"},
                                 Check{CloudMetadataRegion, "eu-west-2"}, Check{CloudMetadataPrivateIpv4, "10.2.3.4"},
                                 Check{CloudMetadataInstanceType, "t4g.medium"}}) {
            rc = cloudMetadataGetField(item.field, b, sizeof(b), &out);
            if (R_FAILED(rc) || std::string_view(b, out.bytes_written) != item.expected) {
                log("[cloud_test] FAIL aws field\n");
                ++failures;
            }
        }

        rc = cloudMetadataGetAwsCredentials(b, 1, &out);
        if (rc != CLOUD_METADATA_RESULT_BUFFER_TOO_SMALL || out.required_bytes <= 1 || out.bytes_written) {
            log("[cloud_test] FAIL aws credentials small buffer\n");
            ++failures;
        }
        char credentials[4096]{};
        rc = cloudMetadataGetAwsCredentials(credentials, sizeof(credentials), &out);
        if (R_FAILED(rc) || !out.remaining_lifetime_seconds ||
            std::string_view(credentials, out.bytes_written).find("AKIDEXAMPLE") == std::string_view::npos) {
            log("[cloud_test] FAIL aws credentials\n");
            ++failures;
        }

        rc = cloudMetadataGetAwsCredentials(credentials, sizeof(credentials), &out);
        if (R_FAILED(rc) || !out.remaining_lifetime_seconds) {
            log("[cloud_test] FAIL aws credentials cache\n");
            ++failures;
        }

        rc = cloudMetadataGetGcpAccessToken(b, sizeof(b), &out);
        if (R_SUCCEEDED(rc)) {
            log("[cloud_test] FAIL aws token\n");
            ++failures;
        }
    } else if (provider == CloudMetadataOther &&
               detection == CloudMetadataInconclusive) {
        log("[cloud_test] PROVIDER OTHER\n");
        char b[32]{};
        CloudMetadataOutput out{};
        rc = cloudMetadataGetGcpAccessToken(b, sizeof(b), &out);
        if (R_SUCCEEDED(rc)) {
            log("[cloud_test] FAIL other token\n");
            ++failures;
        }
    } else {
        log("[cloud_test] FAIL detect state\n");
        ++failures;
    }

    Service settings{};
    if (R_FAILED(client::ConnectSettings(settings))) {
        log("[cloud_test] FAIL connect cld:set\n");
        ++failures;
    } else {
        Protocol info{};
        if (R_FAILED(client::GetProtocol(settings, info)) || info.major != 1 ||
            info.capabilities != CapabilityDeploymentSettings) {
            log("[cloud_test] FAIL cld:set protocol\n");
            ++failures;
        }
        const auto failed = [](Error error) { return MAKERESULT(ResultModule, static_cast<u32>(error)); };
        char value[64]{};
        Output out{};
        if (R_SUCCEEDED(client::GetGcpAccessToken(settings, value, sizeof(value), out))) {
            log("[cloud_test] FAIL cld:set accepted credential command\n");
            ++failures;
        }
        rc = client::GetSetting(settings, "../service-accounts", value, sizeof(value), out);
        if (rc != failed(Error::InvalidArgument)) {
            log("[cloud_test] FAIL cld:set invalid key\n");
            ++failures;
        }
        if (detection == CloudMetadataDetected) {
            CloudMetadataOutput setting{};
            constexpr std::string_view expected = "test-bucket";
            rc = cloudMetadataGetSetting("UPLOADS_BUCKET", value, expected.size(), &setting);
            if (rc != CLOUD_METADATA_RESULT_BUFFER_TOO_SMALL ||
                setting.required_bytes != expected.size() + 1 || setting.bytes_written) {
                log("[cloud_test] FAIL cld:set small buffer\n");
                ++failures;
            }
            value[expected.size()] = '!';
            rc = cloudMetadataGetSetting("UPLOADS_BUCKET", value, expected.size() + 1, &setting);
            if (R_FAILED(rc) || setting.bytes_written != expected.size() ||
                setting.required_bytes != expected.size() + 1 || value[expected.size()] != '\0' ||
                std::string_view(value, setting.bytes_written) != expected) {
                log("[cloud_test] FAIL cld:set value\n");
                ++failures;
            }
            rc = cloudMetadataGetSetting("MISSING_SETTING", value, sizeof(value), &setting);
            if (rc != failed(Error::NotFound)) {
                log("[cloud_test] FAIL cld:set missing key\n");
                ++failures;
            }
        }
        serviceClose(&settings);
    }

    serviceClose(&auth);
    serviceClose(&service);
    if (failures)
        log("[cloud_test] COMPLETE failures=1\n");
    else
        log("[cloud_test] COMPLETE failures=0\n");
    return failures ? 1 : 0;
}
