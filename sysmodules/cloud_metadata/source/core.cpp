#include "core.hpp"
#include "transport.hpp"
#include <rapidjson/document.h>
#include <switch.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <vector>
#include <ctime>
#include <cstdio>

namespace cloud_metadata {

namespace {
u64 MonotonicSeconds() {
    return armTicksToNs(armGetSystemTick()) / 1000000000ULL;
}

bool HasUniqueMembers(const rapidjson::Value &v) {
    if (!v.IsObject())
        return false;
    for (auto a = v.MemberBegin(); a != v.MemberEnd(); ++a)
        for (auto b = v.MemberBegin(); b != a; ++b)
            if (a->name.GetStringLength() == b->name.GetStringLength() &&
                !std::memcmp(a->name.GetString(), b->name.GetString(), a->name.GetStringLength()))
                return false;
    return true;
}

bool ParseJsonObject(const std::string &body, rapidjson::Document &doc) {
    if (body.empty() || std::memchr(body.data(), 0, body.size()))
        return false;
    doc.Parse<rapidjson::kParseValidateEncodingFlag>(body.data(), body.size());
    return !doc.HasParseError() && HasUniqueMembers(doc);
}

bool ReadStringField(const rapidjson::Value &v, const char *key, std::string &out, size_t max) {
    auto i = v.FindMember(key);
    if (i == v.MemberEnd() || !i->value.IsString())
        return false;
    auto n = i->value.GetStringLength();
    const char *p = i->value.GetString();
    if (!n || n > max || std::memchr(p, 0, n))
        return false;
    out.assign(p, n);
    return true;
}

bool ReadGoogleMetadata(Response &r, const std::string &path, size_t max) {
    return Request("GET", path, {"Metadata-Flavor: Google"}, max, r) && HasGoogleFlavor(r);
}

bool DetectGcp() {
    Response r;
    return ReadGoogleMetadata(r, "/computeMetadata/v1/", 4096) && r.status == 200;
}

bool AwsSession(std::string &token) {
    Response t;
    if (!Request("PUT", "/latest/api/token",
                 {"X-aws-ec2-metadata-token-ttl-seconds: 60", "Content-Length: 0"}, 4096, t) ||
        t.status != 200 || t.body.empty() || t.body.size() > 1024 ||
        t.body.find_first_of("\r\n\0", 0, 3) != std::string::npos)
        return false;
    token = std::move(t.body);
    return true;
}

bool DetectAws() {
    std::string token;
    if (!AwsSession(token))
        return false;
    Response r;
    if (!Request("GET", "/latest/dynamic/instance-identity/document", {"X-aws-ec2-metadata-token: " + token},
                 4096, r) ||
        r.status != 200)
        return false;
    rapidjson::Document d;
    std::string id, region, zone;
    return ParseJsonObject(r.body, d) && ReadStringField(d, "instanceId", id, 128) &&
           ReadStringField(d, "region", region, 128) && ReadStringField(d, "availabilityZone", zone, 128);
}

Error MapHttpStatus(long status) {
    if (status == 404)
        return Error::NotFound;
    if (status == 401 || status == 403)
        return Error::Unauthenticated;
    return Error::Unavailable;
}

bool IsValidMetadataText(const std::string &s) {
    if (s.empty() || s.size() > 1024 || std::memchr(s.data(), 0, s.size()))
        return false;
    // RapidJSON's encoding validator accepts a JSON string after escaping its content;
    // validate UTF-8 directly, rejecting overlong sequences, surrogates and NUL.
    for (size_t i = 0; i < s.size();) {
        auto c = static_cast<unsigned char>(s[i++]);
        if (c < 0x80) {
            if (c < 0x20 || c == 0x7f)
                return false;
            continue;
        }
        unsigned n;
        unsigned value, min;
        if (c >= 0xc2 && c <= 0xdf) {
            n = 1;
            value = c & 31;
            min = 0x80;
        } else if (c >= 0xe0 && c <= 0xef) {
            n = 2;
            value = c & 15;
            min = 0x800;
        } else if (c >= 0xf0 && c <= 0xf4) {
            n = 3;
            value = c & 7;
            min = 0x10000;
        } else
            return false;
        if (n > s.size() - i)
            return false;
        while (n--) {
            auto x = static_cast<unsigned char>(s[i++]);
            if ((x & 0xc0) != 0x80)
                return false;
            value = (value << 6) | (x & 63);
        }
        if (value < min || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
            return false;
    }
    return true;
}
} // namespace

void Core::Detect() {
    {
        std::scoped_lock lock(mutex_);
        if (detection_ == Detection::Detected)
            return;
    }
    const bool gcp = DetectGcp();
    const bool aws = DetectAws();
    std::scoped_lock lock(mutex_);
    if (gcp != aws) {
        provider_ = gcp ? Provider::Gcp : Provider::Aws;
        detection_ = Detection::Detected;
    } else {
        provider_ = Provider::Other;
        detection_ = Detection::Inconclusive;
    }
}

ProviderReply Core::GetProvider() {
    std::scoped_lock lock(mutex_);
    return {u32(provider_), u32(detection_), {0, 0}};
}

Error Core::GetSetting(std::string_view key, std::string &out) {
    if (!ValidSettingKey(key))
        return Error::InvalidArgument;
    const auto state = GetProvider();
    if (state.detection != u32(Detection::Detected))
        return Error::Unavailable;
    std::unique_lock lock(settings_work_, std::try_to_lock);
    if (!lock.owns_lock())
        return Error::ResourceExhausted;

    Response response;
    if (state.provider == u32(Provider::Aws)) {
        std::string session;
        if (!AwsSession(session) ||
            !Request("GET", "/latest/meta-data/tags/instance/" + std::string(key),
                     {"X-aws-ec2-metadata-token: " + session}, MaxSettingValueBytes, response))
            return Error::Unavailable;
    } else if (state.provider == u32(Provider::Gcp)) {
        if (!ReadGoogleMetadata(response, "/computeMetadata/v1/instance/attributes/" + std::string(key),
                                MaxSettingValueBytes))
            return Error::Unavailable;
    } else {
        return Error::Unsupported;
    }
    if (response.status != 200)
        return MapHttpStatus(response.status);
    if (!response.body.empty() && !IsValidMetadataText(response.body))
        return Error::InvalidResponse;
    out = std::move(response.body);
    return Error{};
}

Error Core::GetField(Field field, std::string &out) {
    const auto field_index = static_cast<unsigned>(field);
    if (field_index >= static_cast<unsigned>(Field::Count))
        return Error::InvalidArgument;
    Provider provider;
    {
        std::scoped_lock lock(mutex_);
        if (detection_ != Detection::Detected)
            return Error::Unavailable;
        provider = provider_;
    }

    std::unique_lock lock(work_, std::try_to_lock);
    if (!lock.owns_lock())
        return Error::ResourceExhausted;

    const auto now = MonotonicSeconds();
    if (!fields_[field_index].value.empty() && now < fields_[field_index].until) {
        out = fields_[field_index].value;
        return Error{};
    }

    std::string value;
    Response response;
    if (provider == Provider::Aws) {
        std::string session;
        if (!AwsSession(session))
            return Error::Unavailable;
        const auto headers = std::vector<std::string>{"X-aws-ec2-metadata-token: " + session};
        if (field == Field::InstanceName) {
            if (!Request("GET", "/latest/meta-data/tags/instance/Name", headers, 4096, response))
                return Error::Unavailable;
            if (response.status != 200)
                return MapHttpStatus(response.status);
            value = response.body;
        } else {
            if (!Request("GET", "/latest/dynamic/instance-identity/document", headers, 4096, response))
                return Error::Unavailable;
            if (response.status != 200)
                return MapHttpStatus(response.status);
            static constexpr const char *keys[] = {"instanceId", "", "availabilityZone", "region",
                                                   "privateIp", "instanceType"};
            static_assert(std::size(keys) == static_cast<unsigned>(Field::Count));
            rapidjson::Document doc;
            if (!ParseJsonObject(response.body, doc) || !ReadStringField(doc, keys[field_index], value, 1024))
                return Error::InvalidResponse;
        }
    } else {
        static constexpr const char *paths[] = {"id", "name", "zone", "zone",
                                                "network-interfaces/0/ip", "machine-type"};
        static_assert(std::size(paths) == static_cast<unsigned>(Field::Count));
        if (!ReadGoogleMetadata(response, std::string("/computeMetadata/v1/instance/") + paths[field_index],
                                4096))
            return Error::Unavailable;
        if (response.status != 200)
            return MapHttpStatus(response.status);
        value = response.body;
        if (field == Field::Zone || field == Field::Region) {
            auto slash = value.find_last_of('/');
            if (slash == std::string::npos || slash + 1 == value.size())
                return Error::InvalidResponse;
            value = value.substr(slash + 1);
        }
        if (field == Field::InstanceType) {
            // Return the short type name, as vm:use does for GCE.
            if (const auto slash = value.find_last_of('/'); slash != std::string::npos)
                value.erase(0, slash + 1);
        } else if (field == Field::Region) {
            auto pos = value.find_last_of('-');
            if (pos == std::string::npos || pos + 2 != value.size() || value.back() < 'a' ||
                value.back() > 'z')
                return Error::Unsupported;
            value.resize(pos);
        }
    }
    if (!IsValidMetadataText(value))
        return Error::InvalidResponse;
    // Match the length accepted by vm:use's NUL-terminated machine_type.
    if (field == Field::InstanceType && value.size() >= 128)
        return Error::InvalidResponse;
    if (field == Field::PrivateIpv4) {
        in_addr addr{};
        if (inet_pton(AF_INET, value.c_str(), &addr) != 1)
            return Error::InvalidResponse;
        char canonical[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &addr, canonical, sizeof(canonical)))
            return Error::InvalidResponse;
        value = canonical;
    }
    fields_[field_index] = {value, now + 60};
    out = value;
    return Error{};
}

Error Core::GetToken(std::string &out, std::uint32_t &remaining) {
    {
        std::scoped_lock lock(mutex_);
        if (detection_ != Detection::Detected)
            return Error::Unavailable;
        if (provider_ != Provider::Gcp)
            return Error::Unsupported;
    }

    std::unique_lock lock(work_, std::try_to_lock);
    if (!lock.owns_lock())
        return Error::ResourceExhausted;

    auto now = MonotonicSeconds();
    if (!token_.empty() && now < refresh_at_) {
        out = token_;
        remaining = static_cast<u32>(std::min<u64>(refresh_at_ - now, UINT32_MAX));
        return Error{};
    }

    Response r;
    if (!ReadGoogleMetadata(r, "/computeMetadata/v1/instance/service-accounts/default/token", 16384))
        return Error::Unavailable;
    if (r.status != 200)
        return MapHttpStatus(r.status);
    rapidjson::Document doc;
    std::string token, type;
    if (!ParseJsonObject(r.body, doc) || !ReadStringField(doc, "access_token", token, 8192) ||
        !ReadStringField(doc, "token_type", type, 16) || type != "Bearer")
        return Error::InvalidResponse;
    auto expiry = doc.FindMember("expires_in");
    if (expiry == doc.MemberEnd() || !expiry->value.IsUint() || expiry->value.GetUint() <= 60 ||
        expiry->value.GetUint() > 86400)
        return Error::InvalidResponse;
    for (unsigned char c : token)
        if (c < 0x21 || c > 0x7e)
            return Error::InvalidResponse;
    now = MonotonicSeconds();
    refresh_at_ = now + expiry->value.GetUint() - 60;
    token_ = std::move(token);
    out = token_;
    remaining = refresh_at_ - now;
    return Error{};
}

Error Core::GetAwsCredentials(std::string &out, std::uint32_t &remaining) {
    {
        std::scoped_lock lock(mutex_);
        if (detection_ != Detection::Detected)
            return Error::Unavailable;
        if (provider_ != Provider::Aws)
            return Error::Unsupported;
    }

    std::unique_lock lock(work_, std::try_to_lock);
    if (!lock.owns_lock())
        return Error::ResourceExhausted;

    auto now = MonotonicSeconds();
    if (!aws_credentials_.empty() && now < aws_refresh_at_) {
        out = aws_credentials_;
        remaining = static_cast<u32>(std::min<u64>(aws_refresh_at_ - now, UINT32_MAX));
        return Error{};
    }

    // Provider expiration is wall-clock based; cache deadlines use monotonic time.
    u64 wall = 0;
#ifdef CLOUD_METADATA_TEST_HTTP
    // The isolated metadata emulator has no synchronized network clock.
    wall = 1893456000; // 2030-01-01T00:00:00Z
#else
    if (R_FAILED(timeInitialize()))
        return Error::Unavailable;
    const Result time_result = timeGetCurrentTime(TimeType_NetworkSystemClock, &wall);
    timeExit();
    if (R_FAILED(time_result))
        return Error::Unavailable;
#endif

    std::string session;
    if (!AwsSession(session))
        return Error::Unavailable;
    const std::vector<std::string> headers{"X-aws-ec2-metadata-token: " + session};
    Response roles;
    if (!Request("GET", "/latest/meta-data/iam/security-credentials/", headers, 4096, roles))
        return Error::Unavailable;
    if (roles.status != 200)
        return MapHttpStatus(roles.status);

    auto role = roles.body;
    if (!role.empty() && role.back() == '\n')
        role.pop_back();
    if (role.empty() || role.size() > 64)
        return Error::InvalidResponse;
    for (unsigned char c : role)
        if (!(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '+' &&
            c != '=' && c != ',' && c != '.' && c != '@' && c != '_' && c != '-')
            return Error::InvalidResponse;

    Response response;
    if (!Request("GET", "/latest/meta-data/iam/security-credentials/" + role, headers, 16384, response))
        return Error::Unavailable;
    if (response.status != 200)
        return MapHttpStatus(response.status);

    rapidjson::Document doc;
    std::string code, key, secret, token, expiration;
    if (!ParseJsonObject(response.body, doc) || !ReadStringField(doc, "Code", code, 32) ||
        code != "Success" || !ReadStringField(doc, "AccessKeyId", key, 128) ||
        !ReadStringField(doc, "SecretAccessKey", secret, 256) ||
        !ReadStringField(doc, "Token", token, 8192) || !ReadStringField(doc, "Expiration", expiration, 32))
        return Error::InvalidResponse;

    for (const auto *v : {&key, &secret, &token})
        for (unsigned char c : *v)
            if (c < 0x21 || c > 0x7e)
                return Error::InvalidResponse;

    // Validate the fixed UTC timestamp before converting it to epoch seconds.
    if (expiration.size() != 20)
        return Error::InvalidResponse;
    for (size_t i = 0; i < expiration.size(); ++i) {
        const char expected = i == 4 || i == 7     ? '-'
                              : i == 10            ? 'T'
                              : i == 13 || i == 16 ? ':'
                              : i == 19            ? 'Z'
                                                   : 0;
        if (expected ? expiration[i] != expected : expiration[i] < '0' || expiration[i] > '9')
            return Error::InvalidResponse;
    }

    int year, month, day, hour, minute, second, consumed = 0;
    if (std::sscanf(expiration.c_str(), "%4d-%2d-%2dT%2d:%2d:%2dZ%n", &year, &month, &day, &hour, &minute,
                    &second, &consumed) != 6 ||
        consumed != 20 || expiration.size() != 20 || year < 2020 || year > 2100 || month < 1 || month > 12 ||
        day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 ||
        second > 59)
        return Error::InvalidResponse;

    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    static constexpr int month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (day > month_days[month - 1] + (month == 2 && leap))
        return Error::InvalidResponse;

    u64 days = 0;
    for (int y = 1970; y < year; ++y)
        days += 365 + (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    for (int m = 1; m < month; ++m)
        days += month_days[m - 1] + (m == 2 && leap);
    const u64 expiry = ((days + day - 1) * 24 + hour) * 3600 + minute * 60 + second;
    if (expiry <= wall + 60 || expiry > wall + 86400)
        return Error::InvalidResponse;

    // Refresh a minute early, without extending the provider lifetime.
    aws_refresh_at_ = now + expiry - wall - 60;
    now = MonotonicSeconds();
    if (now >= aws_refresh_at_)
        return Error::Unavailable;

    aws_credentials_ = std::move(response.body);
    out = aws_credentials_;
    remaining = static_cast<u32>(aws_refresh_at_ - now);
    return Error{};
}
} // namespace cloud_metadata
