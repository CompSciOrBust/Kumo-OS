#include "response.hpp"

#include <charconv>

namespace secrets {
using namespace kumo::cloud;

ValueResult::~ValueResult() {
    for (volatile unsigned char &byte : bytes)
        byte = 0;
}

namespace {
bool ParseObject(std::string &body, rapidjson::Document &doc) {
    if (body.empty() || body.contains('\0'))
        return false;
    doc.ParseInsitu<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(body.data());
    return !doc.HasParseError() && doc.IsObject();
}

bool UniqueFields(const Value &object) {
    std::set<std::string_view> fields;
    for (const auto &member : object.GetObject()) {
        const auto key = AsString(member.name);
        if (key.contains('\0') || !fields.insert(key).second)
            return false;
    }
    return true;
}

std::string_view Field(const Value &object, const char *key) {
    const auto found = object.FindMember(key);
    return found == object.MemberEnd() ? std::string_view{} : AsString(found->value);
}

Status DecodeBase64(std::string_view data, bool allow_url_alphabet, std::vector<unsigned char> &out) {
    constexpr std::string_view Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto padding = data.find('=');
    const auto encoded = data.substr(0, padding);
    if ((padding != data.npos &&
         (data.size() % 4 || data.size() - padding > 2 ||
          data.substr(padding).find_first_not_of('=') != data.npos)) ||
        encoded.size() % 4 == 1 || (!allow_url_alphabet && data.size() % 4))
        return Status::InvalidResponse;
    const auto bytes = encoded.size() * 6 / 8;
    if (bytes > MaxValueBytes)
        return Status::TooLarge;
    out.reserve(bytes);
    unsigned bits = 0;
    unsigned accumulator = 0;
    for (const char ch : encoded) {
        const auto digit = allow_url_alphabet && ch == '-' ? 62 :
                           allow_url_alphabet && ch == '_' ? 63 : Alphabet.find(ch);
        if (digit == Alphabet.npos)
            return Status::InvalidResponse;
        accumulator = (accumulator << 6) | digit;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<unsigned char>(accumulator >> bits));
        }
    }
    return (accumulator & ((1u << bits) - 1)) == 0 ? Status::Ok : Status::InvalidResponse;
}

Status ParseGcp(const Value &doc, std::vector<unsigned char> &out) {
    const auto payload = doc.FindMember("payload");
    if (payload == doc.MemberEnd() || !payload->value.IsObject() || !UniqueFields(payload->value))
        return Status::InvalidResponse;
    const auto &value = payload->value;
    const auto data = value.FindMember("data");
    if ((data == value.MemberEnd() && !value.HasMember("dataCrc32c")) ||
        (data != value.MemberEnd() && !data->value.IsString()))
        return Status::InvalidResponse;
    const auto status = DecodeBase64(Field(value, "data"), true, out);
    if (status != Status::Ok || !value.HasMember("dataCrc32c"))
        return status;

    const auto checksum = Field(value, "dataCrc32c");
    if (checksum.empty())
        return Status::InvalidResponse;
    std::uint32_t expected = 0;
    const auto end = checksum.data() + checksum.size();
    const auto parsed = std::from_chars(checksum.data(), end, expected);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        return Status::InvalidResponse;
    std::uint32_t crc = UINT32_MAX;
    for (auto byte : out) {
        crc ^= byte;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0x82f63b78u & (0u - (crc & 1u)));
    }
    return (crc ^ UINT32_MAX) == expected ? Status::Ok : Status::InvalidResponse;
}

Status ParseAws(const Value &doc, std::vector<unsigned char> &out) {
    const auto binary = doc.FindMember("SecretBinary");
    const auto text = doc.FindMember("SecretString");
    if ((binary == doc.MemberEnd()) == (text == doc.MemberEnd()))
        return Status::InvalidResponse;
    if (binary != doc.MemberEnd())
        return binary->value.IsString() ? DecodeBase64(AsString(binary->value), false, out)
                                        : Status::InvalidResponse;
    if (!text->value.IsString())
        return Status::InvalidResponse;
    const auto value = AsString(text->value);
    if (value.size() > MaxValueBytes)
        return Status::TooLarge;
    out.assign(value.begin(), value.end());
    return Status::Ok;
}

Status MapError(Cloud cloud, long code, std::string &body) {
    if (code == 401 || code == 403)
        return Status::AccessDenied;
    if (code == 404)
        return Status::NotFound;
    if (code == 408 || code == 429 || code >= 500)
        return Status::Unavailable;
    rapidjson::Document doc;
    if (!ParseObject(body, doc) || !UniqueFields(doc))
        return Status::InvalidResponse;
    if (cloud == Cloud::Gcp) {
        const auto error = doc.FindMember("error");
        if (error != doc.MemberEnd() && error->value.IsObject() &&
            Field(error->value, "status") == "FAILED_PRECONDITION")
            return Status::VersionUnavailable;
    } else {
        auto type = Field(doc, "__type");
        if (const auto delimiter = type.rfind('#'); delimiter != type.npos)
            type.remove_prefix(delimiter + 1);
        if (type == "ResourceNotFoundException")
            return Status::NotFound;
        if (type == "InvalidRequestException")
            return Status::VersionUnavailable;
        if (type == "AccessDeniedException" || type == "DecryptionFailure" ||
            type == "UnrecognizedClientException" || type == "ExpiredTokenException")
            return Status::AccessDenied;
        if (type == "ThrottlingException")
            return Status::Unavailable;
    }
    return Status::InvalidResponse;
}
} // namespace

bool ParseAwsRoleCredentials(std::string &body, AwsCredentials &out) {
    rapidjson::Document doc;
    if (!ParseObject(body, doc) || !UniqueFields(doc))
        return false;
    out.access_key_id = Field(doc, "AccessKeyId");
    out.secret_access_key = Field(doc, "SecretAccessKey");
    out.session_token = Field(doc, "Token");
    return !out.session_token.empty() && ValidAwsCredentials(out);
}

void ParseProviderResponse(Cloud cloud, long code, std::string &body, ValueResult &out) {
    if (code != 200) {
        out.status = MapError(cloud, code, body);
        return;
    }

    rapidjson::Document doc;
    if (!ParseObject(body, doc) || !UniqueFields(doc))
        out.status = Status::InvalidResponse;
    else if (cloud == Cloud::Aws)
        out.status = ParseAws(doc, out.bytes);
    else
        out.status = ParseGcp(doc, out.bytes);
}

} // namespace secrets
