#include "s3_backend.hpp"
#include <cassert>
#include <cloud_metadata/aws_signing.hpp>
#include <cloud_metadata/client.hpp>
#include <cstring>
#include <functional>

static std::function<bool(const bucket::HttpRequest &, bucket::HttpResponse &)> respond;
static std::string canonical;
static std::string expected_key = "AKID", expected_secret = "secret", expected_token = "session";
static unsigned metadata_connections = 0;
static bool metadata_available = true;

namespace cloud_metadata::client {
Result ConnectAuth(Service &) {
    ++metadata_connections;
    return metadata_available ? 0 : 1;
}

Result GetAwsCredentials(Service &, void *data, size_t, Output &out) {
    const char *json = R"({"AccessKeyId":"AKID","SecretAccessKey":"secret","Token":"session"})";
    std::memcpy(data, json, std::strlen(json));
    out = {0, unsigned(std::strlen(json)), 0, 300};
    return 0;
}

bool SignAwsV4(std::string_view key, std::string_view secret, std::string_view stamp, std::string_view region,
               std::string_view service, std::string_view request, std::string_view headers,
               std::string &auth) {
    assert(stamp == "20260101T000000Z" && region == "eu-west-2" && service == "s3");
    assert(key == expected_key && secret == expected_secret);
    assert(headers == std::string("host;x-amz-content-sha256;x-amz-date") +
                          (expected_token.empty() ? "" : ";x-amz-security-token"));
    canonical = request;
    auth = "test-signature";
    return true;
}
} // namespace cloud_metadata::client

namespace bucket {
bool HttpPerform(const HttpRequest &r, HttpResponse &s) {
    return respond(r, s);
}
} // namespace bucket

namespace bucket::gcs {
bool TokenSource::Get(std::int64_t, std::uint64_t, std::string &) {
    // This test exercises S3 only. The inherited GCS backend never fetches a token.
    (void)configured_;
    (void)token_;
    (void)refresh_at_;
    return false;
}
} // namespace bucket::gcs

int main() {
    using namespace bucket;
    s3::Backend backend("eu-west-2");
    gcs::ObjectMetadata m;
    respond = [](const HttpRequest &r, HttpResponse &s) {
        assert(r.method == "HEAD" && r.url == "https://example.s3.eu-west-2.amazonaws.com/a/../b%20%2B");
        assert(canonical.find("HEAD\n/a/../"
                              "b%20%2B\n\nhost:example.s3.eu-west-2.amazonaws.com\n") == 0);
        assert(canonical.find("x-amz-security-token:session\n") != std::string::npos);
        s.status = 200;
        s.headers = {"ETag: \"abc\"\r\n", "Content-Length: 3\r\n", "Content-Type: text/plain\r\n"};
        return true;
    };
    assert(backend.Stat("example", "a/../b +", m) == Error::Ok && m.size == 3 && m.revision == "\"abc\"");

    std::string session;
    unsigned calls = 0;
    respond = [&](const HttpRequest &r, HttpResponse &s) {
        ++calls;
        s.status = 200;
        if (calls == 1) {
            assert(r.method == "POST" && r.url.ends_with("?uploads="));
            s.body = "<InitiateMultipartUploadResult><UploadId>abc+/=</UploadId></"
                     "InitiateMultipartUploadResult>";
        }
        if (calls == 2) {
            assert(r.method == "PUT" && r.body == "hello" &&
                   r.url.ends_with("?partNumber=1&uploadId=abc%2B%2F%3D"));
            s.headers = {"ETag: \"abc\""};
        }
        if (calls == 3) {
            assert(r.method == "POST" && r.body.find("<ETag>&quot;abc&quot;</ETag>") != std::string::npos);
            assert(std::find(r.headers.begin(), r.headers.end(), "If-None-Match: *") != r.headers.end());
            s.body = "<CompleteMultipartUploadResult><ETag>&quot;def-1&quot;</ETag></"
                     "CompleteMultipartUploadResult>";
        }
        return true;
    };
    assert(backend.BeginUpload("example", "key", "text/plain", 5, WriteCondition::CreateOnly, "", session) ==
           Error::Ok);
    assert(backend.UploadChunk(session, 0, 5, "hello", true, m) == Error::Ok && calls == 3 &&
           m.revision == "\"def-1\"");

    // Transport failure on a mutation must not be reported as a definite failure.
    respond = [](const HttpRequest &, HttpResponse &) { return false; };
    assert(backend.Delete("example", "key", "\"abc\"") == Error::OutcomeUnknown);
    assert(backend.Read("example", "key", "bad\r\n", 0, 1, session) == Error::InvalidArgument);
    respond = [](const HttpRequest &r, HttpResponse &s) {
        assert(r.url.ends_with("?continuation-token=a%2B&list-type=2&max-keys=2&prefix=a"));
        s.status = 200;
        s.body = "<ListBucketResult><Contents><Key>a&amp;b</Key><ETag>&quot;abc&quot;</"
                 "ETag><Size>9</Size></Contents><IsTruncated>true</"
                 "IsTruncated><NextContinuationToken>next</NextContinuationToken></"
                 "ListBucketResult>";
        return true;
    };
    std::vector<gcs::ObjectMetadata> objects;
    std::string next;
    assert(backend.List("example", "a", "a+", 2, objects, next) == Error::Ok && objects[0].name == "a&b" &&
           next == "next");
    respond = [](const HttpRequest &, HttpResponse &s) {
        s.status = 200;
        s.body = "<ListBucketResult><IsTruncated>true</IsTruncated></ListBucketResult>";
        return true;
    };
    assert(backend.List("example", "", "", 2, objects, next) == Error::Internal);

    // Buffer many IPC chunks into one legal non-final S3 part, then complete.
    calls = 0;
    respond = [&](const HttpRequest &r, HttpResponse &s) {
        ++calls;
        s.status = 200;
        if (calls == 1)
            s.body = "<UploadId>id</UploadId>";
        else if (calls == 2 || calls == 3) {
            assert(r.method == "PUT");
            assert(r.body.size() == (calls == 2 ? 8 * 1024 * 1024 : 1));
            s.headers = {"ETag: \"abc\""};
        } else {
            assert(calls == 4 && r.body.find("<PartNumber>2</PartNumber>") != std::string::npos);
            s.body = "<CompleteMultipartUploadResult><ETag>&quot;abc-2&quot;</ETag></"
                     "CompleteMultipartUploadResult>";
        }
        return true;
    };
    const std::uint64_t total = 8 * 1024 * 1024 + 1;
    assert(backend.BeginUpload("example", "key", "", total, WriteCondition::Replace, "", session) ==
           Error::Ok);
    const std::string block(256 * 1024, 'x');
    for (std::uint64_t offset = 0; offset < total - 1; offset += block.size())
        assert(backend.UploadChunk(session, offset, total, block, false, m) == Error::Ok);
    assert(calls == 2);
    assert(backend.UploadChunk(session, total - 1, total, "z", true, m) == Error::Ok && calls == 4);

    // HTTP 200 can contain a failed completion; never acknowledge that commit.
    calls = 0;
    respond = [&](const HttpRequest &, HttpResponse &s) {
        ++calls;
        s.status = 200;
        if (calls == 1)
            s.body = "<UploadId>id</UploadId>";
        if (calls == 2)
            s.headers = {"ETag: \"abc\""};
        if (calls == 3)
            s.body = "<Error><Code>InternalError</Code></Error>";
        return true;
    };
    assert(backend.BeginUpload("example", "key", "", 1, WriteCondition::Replace, "", session) == Error::Ok);
    assert(backend.UploadChunk(session, 0, 1, "x", true, m) == Error::OutcomeUnknown);
    assert(backend.BeginUpload("example", "key", "", 1ULL << 40, WriteCondition::Replace, "", session) ==
           Error::Unsupported);

    // Explicit credentials work without a metadata service and never fall back to it.
    metadata_available = false;
    const auto connections = metadata_connections;
    expected_key = "CONFIGKEY";
    expected_secret = "configured/secret+=";
    expected_token.clear();
    s3::Backend configured("eu-west-2", {expected_key, expected_secret, ""});
    respond = [](const HttpRequest &r, HttpResponse &s) {
        const auto token_header = std::find_if(r.headers.begin(), r.headers.end(), [](const auto &h) {
            return h.starts_with("x-amz-security-token:");
        });
        assert((token_header == r.headers.end()) == expected_token.empty());
        if (token_header != r.headers.end())
            assert(*token_header == "x-amz-security-token: " + expected_token);
        assert((canonical.find("x-amz-security-token:") == std::string::npos) == expected_token.empty());
        s.status = 200;
        s.headers = {"ETag: \"abc\"", "Content-Length: 0"};
        return true;
    };
    assert(configured.Stat("example", "key", m) == Error::Ok);
    expected_token = "configured/session+=";
    s3::Backend temporary("eu-west-2", {expected_key, expected_secret, expected_token});
    assert(temporary.Stat("example", "key", m) == Error::Ok);
    assert(metadata_connections == connections);
    respond = [](const HttpRequest &, HttpResponse &s) {
        s.status = 403;
        return true;
    };
    assert(temporary.Stat("example", "key", m) == Error::AccessDenied);
    assert(metadata_connections == connections);
    s3::Backend invalid("eu-west-2", {expected_key, "bad\r\nsecret", ""});
    assert(invalid.Stat("example", "key", m) == Error::Unauthenticated);
    assert(metadata_connections == connections);
    assert(backend.Stat("example", "key", m) == Error::Unavailable);
}
