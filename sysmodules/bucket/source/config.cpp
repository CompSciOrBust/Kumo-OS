#include "config.hpp"
#include <algorithm>
#include <bucket/protocol.hpp>
#include <cstring>
#include <rapidjson/document.h>

namespace bucket {

namespace {
using Value = rapidjson::Value;

bool Fields(const Value &v, std::initializer_list<const char *> names) {
    if (!v.IsObject() || v.MemberCount() != names.size())
        return false;
    for (auto it = v.MemberBegin(); it != v.MemberEnd(); ++it) {
        bool found = false;
        for (auto name : names)
            if (it->name.GetStringLength() == std::strlen(name) &&
                std::memcmp(it->name.GetString(), name, it->name.GetStringLength()) == 0)
                found = true;
        if (!found)
            return false;
        for (auto prev = v.MemberBegin(); prev != it; ++prev)
            if (prev->name.GetStringLength() == it->name.GetStringLength() &&
                std::memcmp(prev->name.GetString(), it->name.GetString(), it->name.GetStringLength()) == 0)
                return false;
    }
    return true;
}

bool String(const Value &v, const char *key, std::string &out, std::size_t max) {
    auto it = v.FindMember(key);
    if (it == v.MemberEnd() || !it->value.IsString())
        return false;
    auto &s = it->value;
    if (!s.GetStringLength() || s.GetStringLength() > max || !ValidUtf8(s.GetString(), s.GetStringLength()))
        return false;
    out.assign(s.GetString(), s.GetStringLength());
    return true;
}

bool Path(const std::string &s) {
    constexpr char prefix[] = "system:/bucket/";
    if (s.compare(0, sizeof(prefix) - 1, prefix) || s.size() <= sizeof(prefix) - 1)
        return false;
    auto file = s.substr(sizeof(prefix) - 1);
    if (file == "." || file == "..")
        return false;
    for (unsigned char c : file)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
              c == '-' || c == '_'))
            return false;
    return true;
}
} // namespace

bool ParseConfig(const char *json, std::size_t size, Config &out, const char *&error) {
    error = "invalid configuration";
    if (!json || !size || size > 65536 || std::memchr(json, 0, size))
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag>(json, size);
    if (doc.HasParseError() || !Fields(doc, {"version", "buckets", "credentials"}) ||
        !doc["version"].IsUint() || doc["version"].GetUint() != 1 || !doc["buckets"].IsArray() ||
        !doc["credentials"].IsArray() || doc["buckets"].Empty() || doc["credentials"].Empty() ||
        doc["buckets"].Size() > 32 || doc["credentials"].Size() > 32)
        return false;

    Config candidate;
    for (auto &v : doc["credentials"].GetArray()) {
        CredentialConfig c;
        if (!v.IsObject() || !String(v, "name", c.name, MaxLogicalName) ||
            !ValidLogicalName(c.name.data(), c.name.size()) || !String(v, "type", c.type, 64))
            return false;
        if (c.type == "gcs_service_account_file") {
            if (!Fields(v, {"name", "type", "path"}) || !String(v, "path", c.path, 128) || !Path(c.path))
                return false;
        } else if (c.type == "aws_access_key") {
            const bool session = v.HasMember("session_token");
            if (!(session ? Fields(v, {"name", "type", "access_key_id", "secret_access_key", "session_token"})
                          : Fields(v, {"name", "type", "access_key_id", "secret_access_key"})) ||
                !String(v, "access_key_id", c.aws.access_key_id, 128) ||
                !String(v, "secret_access_key", c.aws.secret_access_key, 128) ||
                (session && !String(v, "session_token", c.aws.session_token, 8192)) ||
                !s3::ValidCredentials(c.aws))
                return false;
        } else if (c.type == "gce_instance" || c.type == "ec2_instance") {
            if (!Fields(v, {"name", "type"}))
                return false;
        } else
            return false;
        for (const auto &existing : candidate.credentials)
            if (existing.name == c.name)
                return false;
        candidate.credentials.push_back(c);
    }

    for (auto &v : doc["buckets"].GetArray()) {
        BucketConfig b;

        if (!v.IsObject() || !String(v, "provider", b.provider, 16) ||
            !(b.provider == "gcs" ? Fields(v, {"name", "provider", "bucket", "credential"})
                                  : b.provider == "s3" &&
                                        Fields(v, {"name", "provider", "bucket", "credential", "region"})) ||
            !String(v, "name", b.name, MaxLogicalName) || !ValidLogicalName(b.name.data(), b.name.size()) ||
            !String(v, "bucket", b.provider_bucket, 222) ||
            !String(v, "credential", b.credential, MaxLogicalName))
            return false;
        for (const auto &existing : candidate.buckets)
            if (existing.name == b.name)
                return false;
        if (std::none_of(candidate.credentials.begin(), candidate.credentials.end(),
                         [&](const CredentialConfig &c) { return c.name == b.credential; }))
            return false;
        const auto &credential =
            *std::find_if(candidate.credentials.begin(), candidate.credentials.end(),
                          [&](const CredentialConfig &c) { return c.name == b.credential; });
        if ((b.provider == "s3") !=
            (credential.type == "ec2_instance" || credential.type == "aws_access_key"))
            return false;
        if (b.provider == "s3") {
            if (!String(v, "region", b.region, 64) || b.provider_bucket.size() < 3 ||
                b.provider_bucket.size() > 63)
                return false;
            for (char c : b.region)
                if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
                    return false;
            for (char c : b.provider_bucket)
                if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
                    return false;
            // One regional backend per credential; use distinct names for multiple
            // regions.
            for (const auto &existing : candidate.buckets)
                if (existing.credential == b.credential && existing.region != b.region)
                    return false;
        }
        candidate.buckets.push_back(b);
    }

    out = std::move(candidate);
    error = nullptr;
    return true;
}
} // namespace bucket
