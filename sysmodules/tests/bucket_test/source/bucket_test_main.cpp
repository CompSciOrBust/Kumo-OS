#include <kumo.h>
#include <cstdio>
#include <initializer_list>
#include <cstring>
#include <string_view>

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

bool CheckPresign(Bucket &store) {
    using namespace std::string_view_literals;
    constexpr auto key = "codex-bucket-test/signed +";
    static char url[BucketMaxSignedUrlBytes];
    char header[BucketMaxSignedHeaderBytes];
    BucketSignedRequest reply{};
    auto rc = bucketPresign(&store, key, BucketUpload, 60, url, 1, header, sizeof(header), &reply);
    if (rc == BUCKET_RESULT(BucketErrorUnsupported)) {
        log("[bucket_test] presign unavailable for configured provider\n");
        return true;
    }
    if (rc != BUCKET_RESULT_BUFFER_TOO_SMALL || reply.url.size <= 1 || !reply.required_header.size) {
        char diagnostic[128];
        std::snprintf(diagnostic, sizeof(diagnostic),
                      "[bucket_test] presign buffer rc=0x%x url=%zu header=%zu\n",
                      rc, reply.url.size, reply.required_header.size);
        log(diagnostic);
        return false;
    }

    for (const auto mode : {BucketUpload, BucketUploadAllowOverwrite, BucketDownload}) {
        rc = bucketPresign(&store, key, mode, 60, url, sizeof(url), header, sizeof(header), &reply);
        if (R_FAILED(rc))
            return false;
        const std::string_view address(reply.url.data, reply.url.size);
        const std::string_view required_header(reply.required_header.data, reply.required_header.size);
        const bool s3 = address.contains("X-Amz-Algorithm="sv);
        const auto signature = s3 ? "&X-Amz-Signature="sv : "&X-Goog-Signature="sv;
        if (!address.starts_with("https://"sv) || !address.contains("/codex-bucket-test/signed%20%2B?"sv) ||
            !address.contains(signature))
            return false;
        if (mode == BucketUpload) {
            const auto expected = s3 ? "if-none-match: *"sv : "x-goog-if-generation-match: 0"sv;
            if (required_header != expected ||
                !address.contains(s3 ? "SignedHeaders=host%3Bif-none-match"sv :
                                       "SignedHeaders=host%3Bx-goog-if-generation-match"sv))
                return false;
        } else if (!required_header.empty() || !address.contains("SignedHeaders=host&"sv)) {
            return false;
        }
    }
    log("[bucket_test] presign passed\n");
    return true;
}

bool CheckConfiguration() {
    constexpr char fragment[] = R"({
        "credentials":{"test-config-identity":{"type":"ec2_instance"}},
        "buckets":{"test-config-bucket":{
            "provider":"aws","bucket":"test-config-bucket","region":"eu-west-2",
            "credential":"test-config-identity"
        }}
    })";
    constexpr auto alias = "test-config-bucket";
    constexpr auto identity = "test-config-identity";
    const auto in_use = BUCKET_RESULT(BucketErrorPreconditionFailed);
    const auto missing = BUCKET_RESULT(BucketErrorNotFound);

    const auto check = [](const char *step, Result actual, Result expected = 0) {
        if (actual == expected)
            return true;
        char message[192];
        std::snprintf(message, sizeof(message), "[bucket_test] FAIL config %s rc=0x%x expected=0x%x\n",
                      step, actual, expected);
        log(message);
        return false;
    };

    constexpr char invalid_fragment[] = R"({
        "credentials":{"test-config-identity":{
            "type":"aws_credentials_file","path":"system:/credentials/missing-test-file"
        }},
        "buckets":{"test-config-bucket":{
            "provider":"aws","bucket":"test-config-bucket","region":"eu-west-2",
            "credential":"test-config-identity"
        }}
    })";
    if (!check("reject unloadable credential",
               bucketConfigAdd(invalid_fragment, sizeof(invalid_fragment) - 1, true),
               BUCKET_RESULT(BucketErrorInvalidArgument)))
        return false;
    Bucket absent{};
    if (!check("failed add left alias absent", bucketOpen(alias, &absent), missing)) {
        bucketClose(&absent);
        return false;
    }

    for (bool persist : {false, true}) {
        if (!check("add", bucketConfigAdd(fragment, sizeof(fragment) - 1, persist)) ||
            !check("remove used credential", bucketConfigRemoveCredential(identity, persist), in_use))
            return false;

        Bucket bucket{};
        if (!check("open added alias", bucketOpen(alias, &bucket)))
            return false;
        const Result removed = bucketConfigRemoveBucket(alias, false);
        bucketClose(&bucket);
        if (!check("hide bucket", removed) || !check("open hidden alias", bucketOpen(alias, &bucket), missing))
            return false;
        if (persist &&
            (!check("remove credential used on disk", bucketConfigRemoveCredential(identity, true), in_use) ||
             !check("remove hidden bucket on disk", bucketConfigRemoveBucket(alias, true))))
            return false;
        if (!check("remove credential", bucketConfigRemoveCredential(identity, persist)))
            return false;
    }
    log("[bucket_test] runtime and persistent configuration passed\n");
    return true;
}

int main() {
    Bucket opened{};
    unsigned failures = 0;
    Result rc = 0;
    for (unsigned i = 0; i < 120; ++i) {
        rc = bucketInitialize();
        if (R_SUCCEEDED(rc))
            break;
        svcSleepThread(250000000);
    }
    if (R_FAILED(rc)) {
        log("[bucket_test] FAIL connect\n");
        ++failures;
    }
    if (!failures && !CheckConfiguration())
        ++failures;
    if (!failures) {
        BucketProtocol protocol{};
        rc = bucketGetProtocol(&protocol);
        if (R_FAILED(rc) || protocol.major != 1 || protocol.minor != 0 ||
            protocol.max_block != BucketMaxBlockBytes) {
            log("[bucket_test] FAIL protocol\n");
            ++failures;
        }
        rc = bucketOpen("test", &opened);
        if (R_FAILED(rc)) {
            log("[bucket_test] FAIL open\n");
            ++failures;
        }
        if (R_SUCCEEDED(rc)) {
            BucketObjectInfo info{};
            // Cloud detection, DHCP and SNTP finish asynchronously after service registration.
            // Probe without mutation until credentials and verified HTTPS are usable.
            static unsigned char readiness[2048];
            constexpr char readiness_key[] = "codex-bucket-test/readiness";
            bool ready = false;
            for (unsigned attempt = 0; attempt < 120; ++attempt) {
                rc = bucketStat(&opened, readiness_key, readiness, sizeof(readiness), &info, nullptr);
                if (R_SUCCEEDED(rc) || rc == BUCKET_RESULT(BucketErrorNotFound)) {
                    ready = true;
                    break;
                }
                if (rc != BUCKET_RESULT(BucketErrorUnavailable) &&
                    rc != BUCKET_RESULT(BucketErrorUnauthenticated))
                    break;
                svcSleepThread(500000000);
            }
            if (!ready) {
                char diagnostic[128];
                std::snprintf(diagnostic, sizeof(diagnostic),
                              "[bucket_test] FAIL readiness rc=0x%x\n", rc);
                log(diagnostic);
                ++failures;
            } else {
                log("[bucket_test] provider ready\n");
                if (!CheckPresign(opened)) {
                    log("[bucket_test] FAIL presign\n");
                    ++failures;
                }
            }

            char output[64]{};
            BucketPage page{};
            rc = bucketList(&opened, nullptr, {}, 0, output, sizeof(output), &page, nullptr);
            if (rc != BUCKET_RESULT(BucketErrorInvalidArgument)) {
                log("[bucket_test] FAIL list validation\n");
                ++failures;
            }

            BucketWriter writer{};
            rc = bucketBeginWrite(&opened, "object", nullptr, {}, (1ULL << 40) + 1,
                                  BucketReplace, &writer);
            if (R_SUCCEEDED(rc)) {
                log("[bucket_test] FAIL size validation\n");
                bucketWriterClose(&writer);
                ++failures;
            }

            u64 nonce[2]{};
            randomGet(nonce, sizeof(nonce));
            char prefix[80], object_key[96], empty_key[96];
            std::snprintf(prefix, sizeof(prefix), "codex-bucket-test/%016llx%016llx/",
                          static_cast<unsigned long long>(nonce[0]),
                          static_cast<unsigned long long>(nonce[1]));
            log("[bucket_test] prefix=");
            log(prefix);
            log("\n");
            std::snprintf(object_key, sizeof(object_key), "%sobject", prefix);
            std::snprintf(empty_key, sizeof(empty_key), "%sempty", prefix);
            constexpr size_t total = 9 * 1024 * 1024;
            static char block[32768];
            static unsigned char metadata[2048];
            for (size_t i = 0; i < sizeof(block); ++i)
                block[i] = static_cast<char>(i % 251);
            rc = bucketBeginWrite(&opened, object_key, "text/plain", {}, total, BucketCreateOnly,
                                  &writer);
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL begin write\n");
                ++failures;
            }
            if (R_SUCCEEDED(rc)) {
                size_t sent = 0;
                while (sent < total) {
                    size_t n = total - sent < sizeof(block) ? total - sent : sizeof(block);
                    rc = bucketWrite(&writer, block, n);
                    if (R_FAILED(rc)) {
                        log("[bucket_test] FAIL write\n");
                        ++failures;
                        break;
                    }
                    sent += n;
                }
                rc = bucketCommit(&writer, metadata, sizeof(metadata), &info, nullptr);
                if (R_FAILED(rc)) {
                    log("[bucket_test] FAIL commit\n");
                    ++failures;
                }
                bucketWriterClose(&writer);
            }

            rc = bucketStat(&opened, object_key, metadata, sizeof(metadata), &info, nullptr);
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL stat\n");
                ++failures;
            }

            // Construct a syntactically valid, mismatching provider revision from Stat.
            char revision[BucketMaxRevisionBytes + 1]{};
            char wrong_revision[BucketMaxRevisionBytes + 1]{};
            size_t wrong_revision_size = 0;
            if (R_SUCCEEDED(rc)) {
                if (info.revision.size && info.revision.size <= sizeof(wrong_revision)) {
                    wrong_revision_size = info.revision.size;
                    std::memcpy(revision, info.revision.data, wrong_revision_size);
                    std::memcpy(wrong_revision, revision, wrong_revision_size);
                    for (size_t i = 0; i < wrong_revision_size; ++i) {
                        if ((wrong_revision[i] >= '0' && wrong_revision[i] <= '9') ||
                            (wrong_revision[i] >= 'a' && wrong_revision[i] <= 'f')) {
                            wrong_revision[i] = wrong_revision[i] == '9' ? '8' : '9';
                            break;
                        }
                    }
                }
            }

            BucketReader reader{};
            BucketReadResult read{};
            rc = bucketBeginRead(&opened, object_key, {}, {0, UINT64_MAX}, metadata,
                                 sizeof(metadata), &info, &reader);
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL begin read\n");
                ++failures;
            }
            if (R_SUCCEEDED(rc)) {
                size_t received = 0;
                static char data[32768];
                while (received < total) {
                    rc = bucketRead(&reader, data, sizeof(data), &read);
                    if (R_FAILED(rc) || !read.bytes_read) {
                        log("[bucket_test] FAIL read\n");
                        ++failures;
                        break;
                    }
                    for (size_t i = 0; i < read.bytes_read; ++i)
                        if (data[i] != block[(received + i) % sizeof(block)]) {
                            log("[bucket_test] FAIL data\n");
                            ++failures;
                            break;
                        }
                    received += read.bytes_read;
                }
                rc = bucketRead(&reader, data, sizeof(data), &read);
                if (R_FAILED(rc) || !read.eof) {
                    log("[bucket_test] FAIL eof\n");
                    ++failures;
                }
                bucketReaderClose(&reader);
            }

            rc = bucketBeginWrite(&opened, empty_key, nullptr, {}, 0, BucketCreateOnly, &writer);
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL empty begin\n");
                ++failures;
            } else {
                rc = bucketCommit(&writer, metadata, sizeof(metadata), &info, nullptr);
                if (R_FAILED(rc)) {
                    log("[bucket_test] FAIL empty commit\n");
                    ++failures;
                }
                bucketWriterClose(&writer);
            }

            rc = bucketBeginWrite(&opened, empty_key, nullptr, {}, 0, BucketCreateOnly, &writer);
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL duplicate begin\n");
                ++failures;
            } else {
                rc = bucketCommit(&writer, metadata, sizeof(metadata), &info, nullptr);
                if (rc != BUCKET_RESULT(BucketErrorPreconditionFailed)) {
                    log("[bucket_test] FAIL create condition\n");
                    ++failures;
                }
                bucketWriterClose(&writer);
            }

            rc = bucketDelete(&opened, empty_key, {});
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL empty delete\n");
                ++failures;
            }

            rc = bucketList(&opened, prefix, {}, 10, metadata, sizeof(metadata), &page, nullptr);
            if (R_FAILED(rc) || page.remaining != 1 || !bucketPageNext(&page, &info) ||
                std::string_view(info.key.data, info.key.size) != object_key) {
                log("[bucket_test] FAIL list\n");
                ++failures;
            }

            // Revision conditions must be checked atomically by the provider at commit.
            for (unsigned attempt = 0; attempt < 2 && wrong_revision_size; ++attempt) {
                const char *expected = attempt ? revision : wrong_revision;
                rc = bucketBeginWrite(&opened, object_key, nullptr, {expected, wrong_revision_size}, 0, BucketMatchRevision, &writer);
                if (R_FAILED(rc)) {
                    log("[bucket_test] FAIL conditional begin\n");
                    ++failures;
                    continue;
                }
                rc = bucketCommit(&writer, metadata, sizeof(metadata), &info, nullptr);
                const Result expected_error = attempt ? 0 : BUCKET_RESULT(BucketErrorPreconditionFailed);
                if (rc != expected_error) {
                    log("[bucket_test] FAIL conditional commit\n");
                    ++failures;
                }
                bucketWriterClose(&writer);
            }

            rc = bucketDelete(&opened, object_key, {wrong_revision, wrong_revision_size});
            if (rc != BUCKET_RESULT(BucketErrorPreconditionFailed)) {
                log("[bucket_test] FAIL condition\n");
                ++failures;
            }

            rc = bucketDelete(&opened, object_key, {});
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL delete\n");
                ++failures;
            }

            const unsigned char payload[] = {0x41, 0x00, 0xff};
            unsigned char downloaded[] = {0xaa, 0xaa, 0xaa, 0xaa};
            rc = bucketUpload("test", object_key, "application/octet-stream", payload, sizeof(payload));
            if (R_SUCCEEDED(rc)) {
                const Result short_read = bucketDownload("test", object_key, downloaded, 2);
                const unsigned char sentinel[] = {0xaa, 0xaa, 0xaa, 0xaa};
                if (short_read != BUCKET_RESULT_BUFFER_TOO_SMALL ||
                    std::memcmp(downloaded, sentinel, sizeof(downloaded))) {
                    log("[bucket_test] FAIL bounded download modified the short buffer\n");
                    ++failures;
                }

                rc = bucketDownload("test", object_key, downloaded, sizeof(downloaded));
                if (R_FAILED(rc) || std::memcmp(downloaded, payload, sizeof(payload)) ||
                    downloaded[sizeof(payload)] != 0xaa) {
                    log("[bucket_test] FAIL binary download\n");
                    ++failures;
                }
                rc = bucketDelete(&opened, object_key, {});
            }
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL download fixture setup or cleanup\n");
                ++failures;
            }
            if (!failures) {
                rc = bucketConfigRemoveBucket("test", false);
                if (R_FAILED(rc) ||
                    bucketStat(&opened, readiness_key, readiness, sizeof(readiness), &info, nullptr) !=
                        BUCKET_RESULT(BucketErrorNotFound)) {
                    log("[bucket_test] FAIL removed alias did not preserve open handle\n");
                    ++failures;
                }
            }
            bucketClose(&opened);
        }
        rc = bucketOpen("missing", &opened);
        if (R_SUCCEEDED(rc)) {
            log("[bucket_test] FAIL missing\n");
            bucketClose(&opened);
            ++failures;
        }
        bucketExit();
    }
    if (failures)
        log("[bucket_test] COMPLETE failures=1\n");
    else
        log("[bucket_test] COMPLETE failures=0\n");
    return failures ? 1 : 0;
}
