#include "provider.hpp"
#include "response.hpp"

#include <cloud_metadata/aws_signing.hpp>
#include <cloud_metadata/client.hpp>
#include <kumo/cloud/credential_file.hpp>
#include <kumo/cloud/google_auth.hpp>
#include <kumo/mutex.hpp>

#include <curl/curl.h>
#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include <psa/crypto_driver_random.h>
#include <rapidjson/writer.h>
#include <switch.h>

#include <array>
#include <ctime>
#include <mutex>

extern "C" {
int mbedtls_platform_get_entropy(psa_driver_get_entropy_flags_t flags, size_t *bits,
                                 unsigned char *output, size_t size) {
    *bits = 0;
    if (flags != PSA_DRIVER_GET_ENTROPY_FLAGS_NONE)
        return PSA_ERROR_NOT_SUPPORTED;
    if (R_FAILED(csrngGetRandomBytes(output, size)))
        return PSA_ERROR_INSUFFICIENT_ENTROPY;
    *bits = size * 8;
    return PSA_SUCCESS;
}

mbedtls_ms_time_t mbedtls_ms_time() { return armTicksToNs(armGetSystemTick()) / 1'000'000; }
}

namespace secrets {
using namespace kumo::cloud;

struct Identity {
    AwsCredentials aws;
    std::unique_ptr<GoogleServiceAccountToken> google;
    kumo::Mutex mutex;

    ~Identity() {
        EraseSecret(aws.secret_access_key);
        EraseSecret(aws.session_token);
    }
};

namespace {
constexpr char CloudPlatformScope[] = "https://www.googleapis.com/auth/cloud-platform";
constexpr std::size_t MaxResponseBytes = 512 * 1024;

struct HttpResponse {
    long code = 0;
    std::string body;
    bool overflow = false;
    ~HttpResponse() { EraseSecret(body); }
};

struct Headers {
    curl_slist *list = nullptr;

    ~Headers() {
        for (auto *entry = list; entry; entry = entry->next)
            for (volatile char *ch = entry->data; *ch; ++ch)
                *ch = 0;
        curl_slist_free_all(list);
    }

    bool Add(std::string header) {
        auto *next = curl_slist_append(list, header.c_str());
        EraseSecret(header);
        if (!next)
            return false;
        list = next;
        return true;
    }
};

std::size_t ReadBody(char *data, std::size_t size, std::size_t count, void *context) {
    auto &reply = *static_cast<HttpResponse *>(context);
    if (size && count > (MaxResponseBytes - reply.body.size()) / size) {
        reply.overflow = true;
        return 0;
    }
    const auto bytes = size * count;
    if (reply.body.empty() && bytes)
        reply.body.reserve(MaxResponseBytes);
    reply.body.append(data, bytes);
    return bytes;
}

bool Request(const std::string &url, const Headers &headers, const std::string *body, HttpResponse &out) {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), &curl_easy_cleanup);
    if (!curl ||
        curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str()) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS, long(CURLPROTO_HTTPS)) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_PROXY, "") != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK ||
        // Horizon SSL currently supports only SslSessionCacheMode_None.
        curl_easy_setopt(curl.get(), CURLOPT_SSL_SESSIONID_CACHE, 0L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 4L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 6L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.list) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, ReadBody) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &out) != CURLE_OK)
        return false;
    if (body &&
        (curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body->data()) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(body->size())) != CURLE_OK))
        return false;
    return curl_easy_perform(curl.get()) == CURLE_OK &&
           curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &out.code) == CURLE_OK;
}

bool ExchangeToken(const std::string &form, std::string &out) {
    Headers headers;
    HttpResponse response;
    if (!headers.Add("Content-Type: application/x-www-form-urlencoded") ||
        !Request(GoogleTokenUrl, headers, &form, response) || response.code != 200)
        return false;
    out = std::move(response.body);
    return true;
}

bool WallTime(u64 &wall) {
    return R_SUCCEEDED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) &&
           wall >= 1577836800 && wall <= INT64_MAX;
}

bool ConnectMetadataAuth(Service &service) {
    // Atmosphère's presence probe avoids a deferred get-service when metadata was omitted.
    constexpr u32 HasService = 65100;
    const auto name = smEncodeName(cloud_metadata::AuthServiceName);
    u8 present = 0;
    return R_SUCCEEDED(tipcDispatchInOut(smGetServiceSessionTipc(), HasService, name, present)) &&
           present && R_SUCCEEDED(cloud_metadata::client::ConnectAuth(service));
}

bool GoogleToken(const Resource &resource, std::string &token) {
    if (resource.identity) {
        u64 wall;
        if (!WallTime(wall))
            return false;
        std::scoped_lock lock(resource.identity->mutex);
        return resource.identity->google->Get(wall, armTicksToNs(armGetSystemTick()) / 1'000'000'000,
                                              ExchangeToken, token);
    }

    Service service{};
    if (!ConnectMetadataAuth(service))
        return false;
    std::array<char, 8192> buffer{};
    cloud_metadata::Output out{};
    const auto result = cloud_metadata::client::GetGcpAccessToken(service, buffer.data(), buffer.size(), out);
    serviceClose(&service);
    if (R_SUCCEEDED(result) && !out.status && out.bytes_written <= buffer.size())
        token.assign(buffer.data(), out.bytes_written);
    for (volatile char &ch : buffer)
        ch = 0;
    return !token.empty() && std::ranges::all_of(token, [](unsigned char ch) { return ch > 32 && ch < 127; });
}

bool GetAwsCredentials(const Resource &resource, AwsCredentials &out) {
    if (resource.identity) {
        out = resource.identity->aws;
        return true;
    }

    Service service{};
    if (!ConnectMetadataAuth(service))
        return false;
    std::array<char, 16384> buffer{};
    cloud_metadata::Output output{};
    const auto result =
        cloud_metadata::client::GetAwsCredentials(service, buffer.data(), buffer.size(), output);
    serviceClose(&service);
    HttpResponse response;
    if (R_SUCCEEDED(result) && !output.status && output.extra && output.bytes_written <= buffer.size())
        response.body.assign(buffer.data(), output.bytes_written);
    for (volatile char &ch : buffer)
        ch = 0;
    return ParseAwsRoleCredentials(response.body, out);
}

bool AwsRequest(const Resource &resource, HttpResponse &response) {
    constexpr std::string_view ContentType = "application/x-amz-json-1.1";
    constexpr std::string_view Target = "secretsmanager.GetSecretValue";
    Identity signing;
    auto &credentials = signing.aws;
    u64 wall;
    if (!WallTime(wall) || !GetAwsCredentials(resource, credentials))
        return false;
    const time_t now = wall;
    tm utc{};
    char stamp[32];
    if (!gmtime_r(&now, &utc) || !std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc))
        return false;

    rapidjson::StringBuffer json;
    rapidjson::Writer writer(json);
    writer.StartObject();
    writer.Key("SecretId");
    writer.String(resource.secret.data(), resource.secret.size());
    if (!resource.version.empty()) {
        writer.Key("VersionId");
        writer.String(resource.version.data(), resource.version.size());
    }
    writer.EndObject();
    const std::string body(json.GetString(), json.GetSize());

    unsigned char digest[32];
    sha256CalculateHash(digest, body.data(), body.size());
    constexpr char Hex[] = "0123456789abcdef";
    std::string hash;
    for (auto byte : digest) {
        hash += Hex[byte >> 4];
        hash += Hex[byte & 15];
    }

    const auto host = "secretsmanager." + resource.region + ".amazonaws.com";
    auto canonical = "POST\n/\n\ncontent-type:" + std::string(ContentType) +
                     "\nhost:" + host + "\nx-amz-date:" + stamp + "\n";
    std::string signed_headers = "content-type;host;x-amz-date";
    if (!credentials.session_token.empty()) {
        canonical += "x-amz-security-token:" + credentials.session_token + "\n";
        signed_headers += ";x-amz-security-token";
    }
    signed_headers += ";x-amz-target";
    canonical += "x-amz-target:" + std::string(Target) + "\n\n" + signed_headers + "\n" + hash;

    std::string authorization;
    const bool signed_ok = cloud_metadata::client::SignAwsV4(
        credentials.access_key_id, credentials.secret_access_key, stamp, resource.region,
        "secretsmanager", canonical, signed_headers, authorization);
    EraseSecret(canonical);

    Headers headers;
    const bool ready = signed_ok && headers.Add("Content-Type: " + std::string(ContentType)) &&
        headers.Add("X-Amz-Target: " + std::string(Target)) && headers.Add("Host: " + host) &&
        headers.Add("X-Amz-Date: " + std::string(stamp)) && headers.Add("Authorization: " + authorization) &&
        (credentials.session_token.empty() || headers.Add("X-Amz-Security-Token: " + credentials.session_token));
    EraseSecret(authorization);
    return ready && Request("https://" + host + "/", headers, &body, response);
}

} // namespace

bool InitializeCrypto() {
    mbedtls_threading_set_alt(
        [](Mutex *value) { mutexInit(value); return 0; }, [](Mutex *) {},
        [](Mutex *value) { mutexLock(value); return 0; },
        [](Mutex *value) { mutexUnlock(value); return 0; },
        [](CondVar *value) { condvarInit(value); return 0; }, [](CondVar *) {},
        [](CondVar *value) -> int { return condvarWakeOne(value); },
        [](CondVar *value) -> int { return condvarWakeAll(value); },
        [](CondVar *value, Mutex *mutex) -> int { return condvarWait(value, mutex); });
    return R_SUCCEEDED(csrngInitialize()) && psa_crypto_init() == PSA_SUCCESS;
}

bool LoadCredentials(Config &config, std::string &invalid_alias) {
    std::vector<std::pair<CredentialConfig, std::shared_ptr<Identity>>> identities;
    for (auto &[alias, resource] : config) {
        const auto &source = resource.credential;
        if (source.type == CredentialType::Ec2Instance || source.type == CredentialType::GceInstance)
            continue;
        const auto existing = std::ranges::find(identities, source, &decltype(identities)::value_type::first);
        if (existing != identities.end()) {
            resource.identity = existing->second;
            continue;
        }
        invalid_alias = alias;
        auto identity = std::make_shared<Identity>();
        if (source.type == CredentialType::AwsCredentialsFile) {
            if (!LoadAwsCredentials(source.path, source.profile, identity->aws))
                return false;
        } else {
            ServiceAccount account;
            if (!LoadGoogleServiceAccount(source.path, account))
                return false;
            identity->google = std::make_unique<GoogleServiceAccountToken>(std::move(account), CloudPlatformScope);
        }
        resource.identity = identity;
        identities.emplace_back(source, std::move(identity));
    }
    invalid_alias.clear();
    return true;
}

void Retrieve(const Resource &resource, ValueResult &out) {
    HttpResponse response;
    bool received = false;
    if (resource.cloud == Cloud::Aws) {
        received = AwsRequest(resource, response);
    } else {
        std::string token;
        Headers headers;
        const bool authorized = GoogleToken(resource, token) && headers.Add("Authorization: Bearer " + token);
        EraseSecret(token);
        if (authorized) {
            const auto url = "https://secretmanager.googleapis.com/v1/" + resource.secret +
                             "/versions/" + resource.version + ":access";
            received = Request(url, headers, nullptr, response);
        }
    }
    if (!received)
        out.status = response.overflow ? Status::TooLarge : Status::Unavailable;
    else
        ParseProviderResponse(resource.cloud, response.code, response.body, out);
}

} // namespace secrets
