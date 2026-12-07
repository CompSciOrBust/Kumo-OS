#include <bucket/client.hpp>
#include <bucket/protocol.hpp>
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

bool CheckPresign(Service &store) {
    using namespace std::string_view_literals;
    using namespace bucket::client;
    constexpr auto key = "codex-bucket-test/signed +";
    static char url[bucket::MaxSignedUrl];
    char header[bucket::MaxSignedHeader];
    bucket::wire::Reply reply{};
    auto rc = PresignUpload(store, key, std::strlen(key), 60, url, 1, header, sizeof(header), reply);
    if (R_SUCCEEDED(rc) && reply.error == static_cast<u32>(bucket::Error::Unsupported)) {
        log("[bucket_test] presign unavailable for configured provider\n");
        return true;
    }
    if (R_FAILED(rc) || reply.error != static_cast<u32>(bucket::Error::BufferTooSmall) ||
        reply.bytes_written <= 1 || !reply.count) {
        char diagnostic[128];
        std::snprintf(diagnostic, sizeof(diagnostic),
                      "[bucket_test] presign buffer rc=0x%x error=%u url=%u header=%u\n",
                      rc, reply.error, reply.bytes_written, reply.count);
        log(diagnostic);
        return false;
    }

    for (const auto operation : {PresignUpload, PresignUploadAllowOverwrite, PresignDownload}) {
        rc = operation(store, key, std::strlen(key), 60, url, sizeof(url), header, sizeof(header), reply);
        if (R_FAILED(rc) || reply.error || reply.bytes_written > sizeof(url) || reply.count > sizeof(header))
            return false;
        const std::string_view address(url, reply.bytes_written), required_header(header, reply.count);
        const bool s3 = address.contains("X-Amz-Algorithm="sv);
        const auto signature = s3 ? "&X-Amz-Signature="sv : "&X-Goog-Signature="sv;
        if (!address.starts_with("https://"sv) || !address.contains("/codex-bucket-test/signed%20%2B?"sv) ||
            !address.contains(signature))
            return false;
        if (operation == PresignUpload) {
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

int main() {
    Service root{}, store{};
    unsigned failures = 0;
    Result rc = 0;
    for (unsigned i = 0; i < 120; ++i) {
        rc = bucket::client::Connect(root);
        if (R_SUCCEEDED(rc))
            break;
        svcSleepThread(250000000);
    }
    if (R_FAILED(rc)) {
        log("[bucket_test] FAIL connect\n");
        ++failures;
    }
    if (!failures) {
        bucket::wire::Protocol protocol{};
        rc = bucket::client::GetProtocol(root, protocol);
        if (R_FAILED(rc) || protocol.major != 1 || protocol.minor != 0 ||
            protocol.max_block != bucket::MaxBlock) {
            log("[bucket_test] FAIL protocol\n");
            ++failures;
        }
        rc = bucket::client::OpenBucket(root, "test", 4, store);
        if (R_FAILED(rc)) {
            log("[bucket_test] FAIL open\n");
            ++failures;
        }
        if (R_SUCCEEDED(rc)) {
            bucket::wire::Reply result{};
            // Cloud detection, DHCP and SNTP finish asynchronously after service registration.
            // Probe without mutation until credentials and verified HTTPS are usable.
            static unsigned char readiness[2048];
            constexpr char readiness_key[] = "codex-bucket-test/readiness";
            bool ready = false;
            for (unsigned attempt = 0; attempt < 120; ++attempt) {
                rc = bucket::client::Stat(store, readiness_key, sizeof(readiness_key) - 1, readiness,
                                          sizeof(readiness), result);
                if (R_SUCCEEDED(rc) && (result.error == static_cast<u32>(bucket::Error::NotFound) ||
                                        result.error == static_cast<u32>(bucket::Error::Ok))) {
                    ready = true;
                    break;
                }
                if (R_FAILED(rc) || (result.error != static_cast<u32>(bucket::Error::Unavailable) &&
                                     result.error != static_cast<u32>(bucket::Error::Unauthenticated)))
                    break;
                svcSleepThread(500000000);
            }
            if (!ready) {
                char diagnostic[128];
                std::snprintf(diagnostic, sizeof(diagnostic),
                              "[bucket_test] FAIL readiness rc=0x%x error=%u\n", rc, result.error);
                log(diagnostic);
                ++failures;
            } else {
                log("[bucket_test] provider ready\n");
                if (!CheckPresign(store)) {
                    log("[bucket_test] FAIL presign\n");
                    ++failures;
                }
            }

            char output[64]{};
            bucket::wire::ListOptions invalid{0, 0};
            rc = bucket::client::List(store, "", 0, "", 0, invalid, output, sizeof(output), result);
            if (R_FAILED(rc) || result.error != static_cast<u32>(bucket::Error::InvalidArgument)) {
                log("[bucket_test] FAIL list validation\n");
                ++failures;
            }

            bucket::wire::WriteOptions too_large{bucket::MaxObjectBytes + 1, 0, 0};
            Service stream{};
            rc = bucket::client::BeginWrite(store, "object", 6, "", 0, "", 0, too_large, stream);
            if (R_SUCCEEDED(rc)) {
                log("[bucket_test] FAIL size validation\n");
                serviceClose(&stream);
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
            bucket::wire::WriteOptions options{total, 1, 0};
            rc = bucket::client::BeginWrite(store, object_key, std::strlen(object_key), "text/plain", 10, "",
                                            0, options, stream);
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL begin write\n");
                ++failures;
            }
            if (R_SUCCEEDED(rc)) {
                size_t sent = 0;
                while (sent < total) {
                    size_t n = total - sent < sizeof(block) ? total - sent : sizeof(block);
                    rc = bucket::client::Write(stream, block, n, result);
                    if (R_FAILED(rc) || result.error) {
                        log("[bucket_test] FAIL write\n");
                        ++failures;
                        break;
                    }
                    sent += n;
                }
                rc = bucket::client::Commit(stream, metadata, sizeof(metadata), result);
                if (R_FAILED(rc) || result.error) {
                    log("[bucket_test] FAIL commit\n");
                    ++failures;
                }
                serviceClose(&stream);
            }

            rc = bucket::client::Stat(store, object_key, std::strlen(object_key), metadata, sizeof(metadata),
                                      result);
            if (R_FAILED(rc) || result.error) {
                log("[bucket_test] FAIL stat\n");
                ++failures;
            }

            // Construct a syntactically valid, mismatching provider revision from Stat.
            char revision[bucket::MaxRevision]{};
            char wrong_revision[bucket::MaxRevision]{};
            size_t wrong_revision_size = 0;
            if (R_SUCCEEDED(rc) && !result.error) {
                u32 lengths[3];
                std::memcpy(lengths, metadata + 8, sizeof(lengths));
                if (lengths[2] && lengths[2] <= sizeof(wrong_revision) &&
                    20ULL + lengths[0] + lengths[1] + lengths[2] <= sizeof(metadata)) {
                    wrong_revision_size = lengths[2];
                    std::memcpy(revision, metadata + 20 + lengths[0] + lengths[1], lengths[2]);
                    std::memcpy(wrong_revision, revision, lengths[2]);
                    for (size_t i = 0; i < wrong_revision_size; ++i) {
                        if ((wrong_revision[i] >= '0' && wrong_revision[i] <= '9') ||
                            (wrong_revision[i] >= 'a' && wrong_revision[i] <= 'f')) {
                            wrong_revision[i] = wrong_revision[i] == '9' ? '8' : '9';
                            break;
                        }
                    }
                }
            }

            bucket::wire::ReadOptions read_options{0, UINT64_MAX, 0, 0};
            rc = bucket::client::BeginRead(store, object_key, std::strlen(object_key), "", 0, read_options,
                                           metadata, sizeof(metadata), result, stream);
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL begin read\n");
                ++failures;
            }
            if (R_SUCCEEDED(rc)) {
                size_t received = 0;
                static char data[32768];
                while (received < total) {
                    rc = bucket::client::Read(stream, data, sizeof(data), result);
                    if (R_FAILED(rc) || result.error || !result.bytes_written) {
                        log("[bucket_test] FAIL read\n");
                        ++failures;
                        break;
                    }
                    for (size_t i = 0; i < result.bytes_written; ++i)
                        if (data[i] != block[(received + i) % sizeof(block)]) {
                            log("[bucket_test] FAIL data\n");
                            ++failures;
                            break;
                        }
                    received += result.bytes_written;
                }
                rc = bucket::client::Read(stream, data, sizeof(data), result);
                if (R_FAILED(rc) || result.error || !(result.flags & 1)) {
                    log("[bucket_test] FAIL eof\n");
                    ++failures;
                }
                serviceClose(&stream);
            }

            bucket::wire::WriteOptions zero{0, 1, 0};
            rc = bucket::client::BeginWrite(store, empty_key, std::strlen(empty_key), "", 0, "", 0, zero,
                                            stream);
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL empty begin\n");
                ++failures;
            } else {
                rc = bucket::client::Commit(stream, metadata, sizeof(metadata), result);
                if (R_FAILED(rc) || result.error) {
                    log("[bucket_test] FAIL empty commit\n");
                    ++failures;
                }
                serviceClose(&stream);
            }

            rc = bucket::client::BeginWrite(store, empty_key, std::strlen(empty_key), "", 0, "", 0, zero,
                                            stream);
            if (R_FAILED(rc)) {
                log("[bucket_test] FAIL duplicate begin\n");
                ++failures;
            } else {
                rc = bucket::client::Commit(stream, metadata, sizeof(metadata), result);
                if (R_FAILED(rc) || result.error != static_cast<u32>(bucket::Error::PreconditionFailed)) {
                    log("[bucket_test] FAIL create condition\n");
                    ++failures;
                }
                serviceClose(&stream);
            }

            rc = bucket::client::Delete(store, empty_key, std::strlen(empty_key), "", 0, result);
            if (R_FAILED(rc) || result.error) {
                log("[bucket_test] FAIL empty delete\n");
                ++failures;
            }

            bucket::wire::ListOptions list_options{10, 0};
            rc = bucket::client::List(store, prefix, std::strlen(prefix), "", 0, list_options, metadata,
                                      sizeof(metadata), result);
            if (R_FAILED(rc) || result.error || result.count != 1) {
                log("[bucket_test] FAIL list\n");
                ++failures;
            }

            // Revision conditions must be checked atomically by the provider at commit.
            bucket::wire::WriteOptions matching{0, 2, 0};
            for (unsigned attempt = 0; attempt < 2 && wrong_revision_size; ++attempt) {
                const char *expected = attempt ? revision : wrong_revision;
                rc = bucket::client::BeginWrite(store, object_key, std::strlen(object_key), "", 0, expected,
                                                wrong_revision_size, matching, stream);
                if (R_FAILED(rc)) {
                    log("[bucket_test] FAIL conditional begin\n");
                    ++failures;
                    continue;
                }
                rc = bucket::client::Commit(stream, metadata, sizeof(metadata), result);
                const auto expected_error = attempt ? bucket::Error::Ok : bucket::Error::PreconditionFailed;
                if (R_FAILED(rc) || result.error != static_cast<u32>(expected_error)) {
                    log("[bucket_test] FAIL conditional commit\n");
                    ++failures;
                }
                serviceClose(&stream);
            }

            rc = bucket::client::Delete(store, object_key, std::strlen(object_key), wrong_revision,
                                        wrong_revision_size, result);
            if (R_FAILED(rc) || result.error != static_cast<u32>(bucket::Error::PreconditionFailed)) {
                log("[bucket_test] FAIL condition\n");
                ++failures;
            }

            rc = bucket::client::Delete(store, object_key, std::strlen(object_key), "", 0, result);
            if (R_FAILED(rc) || result.error) {
                log("[bucket_test] FAIL delete\n");
                ++failures;
            }
            serviceClose(&store);
        }
        rc = bucket::client::OpenBucket(root, "missing", 7, store);
        if (R_SUCCEEDED(rc)) {
            log("[bucket_test] FAIL missing\n");
            serviceClose(&store);
            ++failures;
        }
        serviceClose(&root);
    }
    if (failures)
        log("[bucket_test] COMPLETE failures=1\n");
    else
        log("[bucket_test] COMPLETE failures=0\n");
    return failures ? 1 : 0;
}
