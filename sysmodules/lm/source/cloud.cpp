#include "cloud.hpp"
#include "cloud_payload.hpp"

#include <cloud_metadata/client.hpp>
#include <curl/curl.h>
#include <kumo/cloud/aws_query_signing.hpp>
#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud/credential_config.hpp>
#include <kumo/cloud/credential_file.hpp>
#include <kumo/cloud/credential_secret.hpp>
#include <kumo/cloud/google_auth.hpp>
#include <kumo/mutex.hpp>
#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include <psa/crypto_driver_random.h>

#include <array>
#include <cstdio>
#include <memory>
#include <mutex>
#include <switch.h>

extern "C" int mbedtls_platform_get_entropy(psa_driver_get_entropy_flags_t flags,
                                             size_t *bits, unsigned char *out, size_t size) {
  if (flags != PSA_DRIVER_GET_ENTROPY_FLAGS_NONE)
    return PSA_ERROR_NOT_SUPPORTED;
  if (size && R_FAILED(csrngGetRandomBytes(out, size)))
    return PSA_ERROR_INSUFFICIENT_ENTROPY;
  *bits = size * 8;
  return PSA_SUCCESS;
}

namespace lm {
namespace {
namespace cloud = kumo::cloud;

constexpr size_t BatchSize = 16;
constexpr u64 Millisecond = 1'000'000;

struct Failure {
  const char *stage = nullptr;
  CURLcode curl_code = CURLE_OK;
  long http_status = 0;

  explicit operator bool() const { return stage != nullptr; }
};

void ReportFailure(cloud::Cloud provider, Failure failure) {
  const char *name = provider == cloud::Cloud::Aws ? "CloudWatch Logs" : "Google Cloud Logging";
  char curl_detail[128]{};
  char http_detail[32]{};
  if (failure.curl_code != CURLE_OK)
    std::snprintf(curl_detail, sizeof(curl_detail), " (cURL %d: %s)",
                  static_cast<int>(failure.curl_code), curl_easy_strerror(failure.curl_code));
  if (failure.http_status)
    std::snprintf(http_detail, sizeof(http_detail), " (HTTP %ld)", failure.http_status);

  char line[320];
  const int size = std::snprintf(line, sizeof(line),
      "[lm] cloud write failed for %s: %s%s%s. Pausing uploads for 5 seconds\n",
      name, failure.stage, curl_detail, http_detail);
  if (size > 0)
    svcOutputDebugString(line, std::min<size_t>(size, sizeof(line) - 1));
}

std::array<CloudEntry, 64> queue;
size_t head, count;
kumo::Mutex mutex;
CondVar ready{};
Thread worker;
bool started, disabled;
rapidjson::Document cloud_config;

u64 Now() { return armTicksToNs(armGetSystemTick()); }

bool HasService(const char *name) {
  constexpr u32 HasServiceCommand = 65100;
  const auto encoded = smEncodeName(name);
  u8 present = 0;
  return R_SUCCEEDED(tipcDispatchInOut(smGetServiceSessionTipc(), HasServiceCommand,
                                      encoded, present)) && present;
}

bool OpenMetadataAuth(Service &service) {
  return HasService(cloud_metadata::AuthServiceName) &&
         R_SUCCEEDED(cloud_metadata::client::ConnectAuth(service));
}

bool MetadataToken(std::string &token) {
  Service service{};
  if (!OpenMetadataAuth(service))
    return false;

  std::array<char, 8192> bytes{};
  cloud_metadata::Output output{};
  const auto rc = cloud_metadata::client::GetGcpAccessToken(service, bytes.data(), bytes.size(), output);
  serviceClose(&service);
  const bool valid = R_SUCCEEDED(rc) && !output.status && output.extra &&
      output.bytes_written && output.bytes_written <= bytes.size() &&
      std::all_of(bytes.begin(), bytes.begin() + output.bytes_written,
                  [](char ch) { return ch >= '!' && ch <= '~'; });
  if (valid)
    token.assign(bytes.data(), output.bytes_written);
  for (volatile char &ch : bytes)
    ch = 0;
  return valid;
}

bool MetadataAwsCredentials(cloud::AwsCredentials &credentials) {
  Service service{};
  if (!OpenMetadataAuth(service))
    return false;

  std::array<char, 16384> bytes{};
  cloud_metadata::Output output{};
  const auto rc = cloud_metadata::client::GetAwsCredentials(service, bytes.data(), bytes.size(), output);
  serviceClose(&service);
  rapidjson::Document doc;
  const bool received = R_SUCCEEDED(rc) && !output.status && output.extra &&
                        output.bytes_written && output.bytes_written <= bytes.size();
  if (received)
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
        bytes.data(), output.bytes_written);
  for (volatile char &ch : bytes)
    ch = 0;
  if (!received || doc.HasParseError() ||
      !cloud::HasFields(doc, {"AccessKeyId", "SecretAccessKey", "Token"},
                        {"Code", "LastUpdated", "Type", "Expiration"}))
    return false;
  credentials = {std::string(cloud::AsString(doc["AccessKeyId"])),
                 std::string(cloud::AsString(doc["SecretAccessKey"])),
                 std::string(cloud::AsString(doc["Token"]))};
  return !credentials.session_token.empty() && cloud::ValidAwsCredentials(credentials);
}

size_t ReadResponse(char *bytes, size_t size, size_t count, void *context) {
  auto &out = *static_cast<std::string *>(context);
  if (size && count > (16 * 1024 - out.size()) / size)
    return 0;
  out.append(bytes, size * count);
  return size * count;
}

Failure Post(const char *stage, const char *url, const char *body, size_t size,
             std::initializer_list<const char *> headers, std::string &response) {
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> list(nullptr, curl_slist_free_all);
  for (const auto *header : headers) {
    if (!header)
      continue;
    auto *updated = curl_slist_append(list.get(), header);
    if (!updated)
      return {"HTTP header allocation"};
    list.release();
    list.reset(updated);
  }
  const bool configured = curl &&
      curl_easy_setopt(curl.get(), CURLOPT_URL, url) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_PROXY, "") == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_SSL_SESSIONID_CACHE, 0L) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 15L) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, list.get()) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, ReadResponse) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body) == CURLE_OK &&
      curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(size)) == CURLE_OK;
  if (!configured)
    return {"HTTP request setup"};

  const auto transfer = curl_easy_perform(curl.get());
  long status = 0;
  const auto info = curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
  if (transfer != CURLE_OK)
    return {stage, transfer, status};
  if (info != CURLE_OK || status != 200)
    return {stage, info, status};
  return {};
}

// The token helper takes a plain callback. Only the cloud worker uses it.
Failure token_exchange_failure;

bool ExchangeToken(const std::string &form, std::string &response) {
  token_exchange_failure = Post("OAuth token exchange", cloud::GoogleTokenUrl,
                                form.data(), form.size(),
                                {"Content-Type: application/x-www-form-urlencoded"}, response);
  return !token_exchange_failure;
}

struct Destination {
  cloud::Cloud provider = cloud::Cloud::Gcp;
  std::string project, log_name;
  std::string region, group, stream, host;
  cloud::CredentialConfig credential;
  std::unique_ptr<cloud::GoogleServiceAccountToken> identity;

  bool Configure() {
    if (!cloud::MakeConfigSettings().Resolve(cloud_config))
      return false;
    const auto &sink = cloud_config["cloud"];
    cloud::CredentialMap credentials;
    if (!sink.IsObject() || !sink.HasMember("provider") ||
        !cloud::ParseCredentialMap(cloud_config, credentials))
      return false;
    const auto name = cloud::AsString(sink["provider"]);
    if (name == "aws") {
      provider = cloud::Cloud::Aws;
      return ConfigureAws(sink) &&
             cloud::ResolveCredential(sink, credentials, provider, credential, true);
    }
    if (name != "gcp" ||
        !cloud::HasFields(sink, {"provider", "project", "log"}, {"credential"}) ||
        !cloud::ResolveCredential(sink, credentials, provider, credential, true))
      return false;

    project = cloud::AsString(sink["project"]);
    auto log = cloud::AsString(sink["log"]);
    if (project.empty() || project.size() > 63 ||
        project.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != project.npos ||
        log.empty() || log.size() > 128 ||
        log.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_./") != log.npos)
      return false;

    log_name = "projects/" + project + "/logs/";
    for (char ch : log) {
      if (ch == '/')
        log_name += "%2F";
      else
        log_name += ch;
    }
    return true;
  }

  bool ConfigureAws(const rapidjson::Value &sink) {
    if (!cloud::HasFields(sink, {"provider", "region", "log_group", "log_stream"}, {"credential"}))
      return false;
    region = cloud::AsString(sink["region"]);
    group = cloud::AsString(sink["log_group"]);
    stream = cloud::AsString(sink["log_stream"]);
    if (region.empty() || region.size() > 32 || region.front() == '-' || region.back() == '-' ||
        region.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != region.npos ||
        group.empty() || group.size() > 512 ||
        group.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_./#") != group.npos ||
        stream.empty() || stream.size() > 512 ||
        std::any_of(stream.begin(), stream.end(), [](unsigned char ch) {
          return ch < ' ' || ch == 127 || ch == ':' || ch == '*';
        }))
      return false;
    rapidjson::MemoryStream input(stream.data(), stream.size());
    while (input.Tell() < stream.size()) {
      unsigned codepoint = 0;
      if (!rapidjson::UTF8<>::Decode(input, &codepoint))
        return false;
    }
    host = "logs." + region + (region.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com");
    return true;
  }

  bool GetAwsCredentials(cloud::AwsCredentials &out) const {
    switch (credential.type) {
    case cloud::CredentialType::Ec2Instance:
      return MetadataAwsCredentials(out);
    case cloud::CredentialType::AwsCredentialsFile:
      return cloud::LoadAwsCredentials(credential.path, credential.profile, out);
    case cloud::CredentialType::AwsSecretRef:
      return cloud::LoadAwsSecretCredential(credential.alias, credential.profile, out);
    default:
      return false;
    }
  }

  Failure GetToken(std::string &token) {
    if (credential.type == cloud::CredentialType::GceInstance)
      return MetadataToken(token) ? Failure{} : Failure{"metadata access-token retrieval"};
    if (!identity) {
      cloud::ServiceAccount account;
      const bool loaded = credential.type == cloud::CredentialType::GcpSecretRef
          ? cloud::LoadGoogleSecretCredential(credential.alias, account)
          : cloud::LoadGoogleServiceAccount(credential.path, account);
      if (!loaded)
        return {"service-account credential loading"};
      identity = std::make_unique<cloud::GoogleServiceAccountToken>(
          std::move(account), "https://www.googleapis.com/auth/logging.write");
    }
    u64 wall = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) ||
        wall < 1577836800 || wall > INT64_MAX)
      return {"network clock unavailable"};

    token_exchange_failure = {};
    if (identity->Get(wall, Now() / 1'000'000'000, ExchangeToken, token))
      return {};
    return token_exchange_failure ? token_exchange_failure : Failure{"OAuth token acquisition"};
  }
};

Failure SendGoogle(Destination &dest, std::span<const CloudEntry> batch) {
  std::string token;
  if (const auto failure = dest.GetToken(token))
    return failure;

  rapidjson::StringBuffer body;
  rapidjson::Writer<rapidjson::StringBuffer> json(body);
  json.StartObject();
  json.Key("logName");
  json.String(dest.log_name.c_str());
  json.Key("resource");
  json.StartObject();
  json.Key("type");
  json.String("global");
  json.Key("labels");
  json.StartObject();
  json.Key("project_id");
  json.String(dest.project.c_str());
  json.EndObject();
  json.EndObject();
  json.Key("entries");
  json.StartArray();
  for (const auto &entry : batch) {
    json.StartObject();
    json.Key("textPayload");
    WriteText(json, {entry.data.data(), entry.size});
    json.EndObject();
  }
  json.EndArray();
  json.EndObject();

  const auto auth = "Authorization: Bearer " + token;
  std::string response;
  return Post("entries.write", "https://logging.googleapis.com/v2/entries:write",
              body.GetString(), body.GetSize(), {"Content-Type: application/json", auth.c_str()}, response);
}

Failure SendAws(const Destination &dest, std::span<const CloudEntry> batch) {
  u64 wall = 0;
  if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) ||
      wall < 1577836800 || wall > INT64_MAX / 1000)
    return {"network clock unavailable"};
  const u64 timestamp = wall * 1000;

  rapidjson::StringBuffer body;
  WriteCloudWatchBatch(body, dest.group, dest.stream, timestamp, batch);

  cloud::AwsCredentials credentials;
  if (!dest.GetAwsCredentials(credentials)) {
    cloud::EraseSecret(credentials.secret_access_key);
    return {"AWS credential retrieval"};
  }
  constexpr char content_type[] = "application/x-amz-json-1.1";
  constexpr char target[] = "Logs_20140328.PutLogEvents";
  const std::string payload(body.GetString(), body.GetSize());
  char stamp[32];
  std::string authorization;
  const bool signed_ok = cloud::SignRegionalAwsPost(credentials, dest.host, dest.region, "logs",
                                                    content_type, target, payload, stamp, authorization);
  cloud::EraseSecret(credentials.secret_access_key);
  if (!signed_ok)
    return {"SigV4 signing"};

  const auto url = "https://" + dest.host + "/";
  const auto type_header = std::string("Content-Type: ") + content_type;
  const auto target_header = std::string("X-Amz-Target: ") + target;
  const auto date = std::string("X-Amz-Date: ") + stamp;
  const auto auth = "Authorization: " + authorization;
  const auto session = "X-Amz-Security-Token: " + credentials.session_token;
  std::string response;
  if (const auto failure = Post("PutLogEvents", url.c_str(), payload.data(), payload.size(),
                                {type_header.c_str(), target_header.c_str(), date.c_str(), auth.c_str(),
                                 credentials.session_token.empty() ? nullptr : session.c_str()},
                                response))
    return failure;

  rapidjson::Document result;
  if (result.Parse<rapidjson::kParseIterativeFlag>(response.data(), response.size()).HasParseError() ||
      !result.IsObject())
    return {"invalid PutLogEvents response", CURLE_OK, 200};
  // All events have the same timestamp, so age-based rejection applies to the batch.
  if (result.HasMember("rejectedLogEventsInfo"))
    return {"PutLogEvents rejected events", CURLE_OK, 200};
  return {};
}

Failure InitAuth(cloud::Cloud provider) {
  if (!HasService("time:u") || R_FAILED(timeInitialize()))
    return {"network clock service unavailable"};
  if (provider == cloud::Cloud::Aws)
    return {};
  if (!HasService("csrng") || R_FAILED(csrngInitialize())) {
    timeExit();
    return {"random service initialization"};
  }
  if (psa_crypto_init() != PSA_SUCCESS) {
    csrngExit();
    timeExit();
    return {"credential signing initialization"};
  }
  return {};
}

Failure InitTransport() {
  if (!HasService("bsd:u") || !HasService("sfdnsres") || !HasService("ssl"))
    return {"network or TLS service unavailable"};
  // The cloud worker makes one request at a time. Keep BSD transfer memory
  // within LM's small heap.
  auto sockets = *socketGetDefaultInitConfig();
  sockets.sb_efficiency = 1;
  if (R_FAILED(socketInitialize(&sockets)))
    return {"socket initialization"};
  const auto rc = curl_global_init(CURL_GLOBAL_DEFAULT);
  if (rc == CURLE_OK)
    return {};
  socketExit();
  return {"cURL initialization", rc};
}

void Run(void *) {
  Destination dest;
  const bool configured = dest.Configure();
  cloud_config = rapidjson::Document{};
  if (!configured) {
    constexpr std::string_view error = "[lm] invalid or unavailable cloud configuration\n";
    svcOutputDebugString(error.data(), error.size());
    std::scoped_lock guard(mutex);
    disabled = true;
  }

  std::array<CloudEntry, BatchSize> batch;
  bool transport = false;
  bool auth_ready = dest.credential.type == cloud::CredentialType::GceInstance;
  u64 next_attempt = 0;
  for (;;) {
    size_t size = 0;
    {
      std::unique_lock guard(mutex);
      while (!count && !disabled)
        condvarWait(&ready, mutex.native_handle());
      if (!count)
        return;
      const auto deadline = Now() + 200 * Millisecond;
      while (!disabled && count < BatchSize) {
        const auto now = Now();
        if (now >= deadline)
          break;
        condvarWaitTimeout(&ready, mutex.native_handle(), deadline - now);
      }
      size = std::min(count, BatchSize);
      for (size_t i = 0; i < size; ++i)
        batch[i] = queue[(head + i) % queue.size()];
      head = (head + size) % queue.size();
      count -= size;
    }
    const auto entries = std::span(batch).first(size);
    if (configured && Now() >= next_attempt) {
      Failure failure;
      if (!transport) {
        failure = InitTransport();
        transport = !failure;
      }
      if (!failure && !auth_ready) {
        failure = InitAuth(dest.provider);
        auth_ready = !failure;
      }
      if (!failure)
        failure = dest.provider == cloud::Cloud::Aws ? SendAws(dest, entries) : SendGoogle(dest, entries);
      if (!failure)
        continue;
      ReportFailure(dest.provider, failure);
      next_attempt = Now() + 5000 * Millisecond;
    }
    for (const auto &entry : entries)
      if (entry.console_on_failure)
        svcOutputDebugString(reinterpret_cast<const char *>(entry.data.data()), entry.size);
  }
}

} // namespace

void StartCloud(const rapidjson::Document &config) {
  if (!config.HasMember("cloud"))
    return;
  cloud_config.SetObject();
  auto &allocator = cloud_config.GetAllocator();
  for (const auto *key : {"cloud", "credentials"}) {
    if (auto member = config.FindMember(key); member != config.MemberEnd())
      cloud_config.AddMember(rapidjson::Value(key, allocator),
                             rapidjson::Value(member->value, allocator), allocator);
  }

  mbedtls_threading_set_alt(
      [](Mutex *lock) { mutexInit(lock); return 0; },
      [](Mutex *) {},
      [](Mutex *lock) { mutexLock(lock); return 0; },
      [](Mutex *lock) { mutexUnlock(lock); return 0; },
      [](CondVar *condition) { condvarInit(condition); return 0; },
      [](CondVar *) {},
      [](CondVar *condition) { return static_cast<int>(condvarWakeOne(condition)); },
      [](CondVar *condition) { return static_cast<int>(condvarWakeAll(condition)); },
      [](CondVar *condition, Mutex *lock) { return static_cast<int>(condvarWait(condition, lock)); });
  if (R_FAILED(threadCreate(&worker, Run, nullptr, nullptr, 128 * 1024, 48, -2)))
    return;
  started = R_SUCCEEDED(threadStart(&worker));
  if (!started)
    threadClose(&worker);
}

bool EnqueueCloud(Bytes data, bool console_on_failure) {
  if (!started || data.size() > queue.front().data.size())
    return false;
  std::scoped_lock guard(mutex);
  if (disabled || count == queue.size())
    return false;
  auto &entry = queue[(head + count++) % queue.size()];
  entry.size = data.size();
  entry.console_on_failure = console_on_failure;
  std::memcpy(entry.data.data(), data.data(), data.size());
  condvarWakeOne(&ready);
  return true;
}

} // namespace lm
