#include "core.hpp"
#include "transport.hpp"
#include <rapidjson/document.h>
#include <switch.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <algorithm>
#include <cstring>
#include <limits>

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

bool DetectAws() {
    Response t;
    if (!Request("PUT", "/latest/api/token",
                 {"X-aws-ec2-metadata-token-ttl-seconds: 60", "Content-Length: 0"}, 4096, t) ||
        t.status != 200 || t.body.empty() || t.body.size() > 1024 ||
        t.body.find_first_of("\r\n\0", 0, 3) != std::string::npos)
        return false;
    Response r;
    if (!Request("GET", "/latest/dynamic/instance-identity/document", {"X-aws-ec2-metadata-token: " + t.body},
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

Error Core::GetField(Field field, std::string &out) {
    const auto field_index = static_cast<unsigned>(field);
    if (field_index >= 5)
        return Error::InvalidArgument;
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
    const auto now = MonotonicSeconds();
    if (!fields_[field_index].value.empty() && now < fields_[field_index].until) {
        out = fields_[field_index].value;
        return Error{};
    }
    static constexpr const char *paths[] = {"id", "name", "zone", "zone", "network-interfaces/0/ip"};
    Response response;
    if (!ReadGoogleMetadata(response, std::string("/computeMetadata/v1/instance/") + paths[field_index],
                            4096))
        return Error::Unavailable;
    if (response.status != 200)
        return MapHttpStatus(response.status);
    auto value = response.body;
    if (!IsValidMetadataText(value))
        return Error::InvalidResponse;
    if (field == Field::Zone || field == Field::Region) {
        auto slash = value.find_last_of('/');
        if (slash == std::string::npos || slash + 1 == value.size())
            return Error::InvalidResponse;
        value = value.substr(slash + 1);
    }
    if (field == Field::Region) {
        auto pos = value.find_last_of('-');
        if (pos == std::string::npos || pos + 2 != value.size() || value.back() < 'a' || value.back() > 'z')
            return Error::Unsupported;
        value.resize(pos);
    }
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
} // namespace cloud_metadata
