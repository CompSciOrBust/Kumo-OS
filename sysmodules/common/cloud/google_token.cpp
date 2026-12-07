#include <kumo/cloud/google_token.hpp>
#include <rapidjson/document.h>
#include <cstring>

namespace kumo::cloud {
bool ParseAccessToken(const char *data, std::size_t size, AccessToken &out) {
    if (!data || !size || size > 16384 || std::memchr(data, 0, size))
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag>(data, size);
    if (doc.HasParseError() || !doc.IsObject())
        return false;
    for (auto a = doc.MemberBegin(); a != doc.MemberEnd(); ++a)
        for (auto b = doc.MemberBegin(); b != a; ++b)
            if (a->name.GetStringLength() == b->name.GetStringLength() &&
                !std::memcmp(a->name.GetString(), b->name.GetString(), a->name.GetStringLength()))
                return false;
    auto token = doc.FindMember("access_token"), type = doc.FindMember("token_type"),
         expiry = doc.FindMember("expires_in");
    if (token == doc.MemberEnd() || !token->value.IsString() || token->value.GetStringLength() == 0 ||
        token->value.GetStringLength() > 8192 || type == doc.MemberEnd() || !type->value.IsString() ||
        type->value.GetStringLength() != 6 || std::memcmp(type->value.GetString(), "Bearer", 6) ||
        expiry == doc.MemberEnd() || !expiry->value.IsUint() || expiry->value.GetUint() < 60 ||
        expiry->value.GetUint() > 86400)
        return false;
    for (size_t i = 0; i < token->value.GetStringLength(); ++i) {
        unsigned char c = token->value.GetString()[i];
        if (c < 0x21 || c > 0x7e)
            return false;
    }
    AccessToken result;
    result.value.assign(token->value.GetString(), token->value.GetStringLength());
    result.expires_in = expiry->value.GetUint();
    out = std::move(result);
    return true;
}
} // namespace kumo::cloud
