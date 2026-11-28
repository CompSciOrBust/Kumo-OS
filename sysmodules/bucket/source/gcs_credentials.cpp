#include "gcs_credentials.hpp"
#include <bucket/protocol.hpp>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <cstring>
#include <limits>

namespace bucket::gcs {

namespace {
bool Field(const rapidjson::Value &v, const char *name, std::string &out, size_t max) {
    auto member = v.FindMember(name);
    if (member == v.MemberEnd() || !member->value.IsString())
        return false;
    const auto &s = member->value;
    if (!s.GetStringLength() || s.GetStringLength() > max || !ValidUtf8(s.GetString(), s.GetStringLength()))
        return false;
    out.assign(s.GetString(), s.GetStringLength());
    return true;
}
} // namespace

bool ParseServiceAccount(const char *data, std::size_t size, ServiceAccount &out) {
    if (!data || !size || size > 32768 || std::memchr(data, 0, size))
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag>(data, size);
    if (doc.HasParseError() || !doc.IsObject())
        return false;
    // Reject duplicate members, including optional Google-generated fields.
    for (auto a = doc.MemberBegin(); a != doc.MemberEnd(); ++a)
        for (auto b = doc.MemberBegin(); b != a; ++b)
            if (a->name.GetStringLength() == b->name.GetStringLength() &&
                !std::memcmp(a->name.GetString(), b->name.GetString(), a->name.GetStringLength()))
                return false;
    ServiceAccount candidate;
    std::string type;
    if (!Field(doc, "type", type, 32) || type != "service_account" ||
        !Field(doc, "client_email", candidate.email, 320) ||
        !Field(doc, "private_key_id", candidate.private_key_id, 128) ||
        !Field(doc, "private_key", candidate.private_key, 16384))
        return false;
    // Parse and validate the PEM cryptographically when initializing the signer.
    if (candidate.private_key.find("-----BEGIN PRIVATE KEY-----") != 0)
        return false;
    out = std::move(candidate);
    return true;
}

std::string Base64Url(std::string_view bytes) {
    static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const auto a = static_cast<unsigned char>(bytes[i]);
        const auto b = i + 1 < bytes.size() ? static_cast<unsigned char>(bytes[i + 1]) : 0;
        const auto c = i + 2 < bytes.size() ? static_cast<unsigned char>(bytes[i + 2]) : 0;
        out += alphabet[a >> 2];
        out += alphabet[((a & 3) << 4) | (b >> 4)];
        if (i + 1 < bytes.size())
            out += alphabet[((b & 15) << 2) | (c >> 6)];
        if (i + 2 < bytes.size())
            out += alphabet[c & 63];
    }
    return out;
}

bool BuildJwtInput(const ServiceAccount &account, std::int64_t now, std::string &out) {
    if (account.email.empty() || account.private_key_id.empty() || now <= 0 ||
        now > std::numeric_limits<std::int64_t>::max() - 3600)
        return false;
    rapidjson::StringBuffer header, claims;
    rapidjson::Writer<rapidjson::StringBuffer> h(header), c(claims);
    h.StartObject();
    h.Key("alg");
    h.String("RS256");
    h.Key("typ");
    h.String("JWT");
    h.Key("kid");
    h.String(account.private_key_id.data(), account.private_key_id.size());
    h.EndObject();
    c.StartObject();
    c.Key("iss");
    c.String(account.email.data(), account.email.size());
    c.Key("scope");
    c.String("https://www.googleapis.com/auth/devstorage.read_write");
    c.Key("aud");
    c.String("https://oauth2.googleapis.com/token");
    c.Key("iat");
    c.Int64(now);
    c.Key("exp");
    c.Int64(now + 3600);
    c.EndObject();
    out = Base64Url({header.GetString(), header.GetSize()}) + "." +
          Base64Url({claims.GetString(), claims.GetSize()});
    return true;
}
} // namespace bucket::gcs
