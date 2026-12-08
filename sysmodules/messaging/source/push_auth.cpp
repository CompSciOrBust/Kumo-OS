#include "push_auth.hpp"

#include "gcp_pubsub.hpp"

#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include <psa/crypto_driver_random.h>
#include <rapidjson/document.h>

#include <algorithm>
#include <charconv>
#include <mutex>
#include <set>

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

} // extern "C"

namespace messaging {
namespace {

constexpr u64 Second = 1'000'000'000;
constexpr u64 ClockSkewSeconds = 60;
constexpr u64 MaxTokenLifetime = 3600 + ClockSkewSeconds;
constexpr std::size_t MaxTokenBytes = 8192;

int InitMutex(Mutex *value) { mutexInit(value); return 0; }
void FreeMutex(Mutex *) {}
int LockMutex(Mutex *value) { mutexLock(value); return 0; }
int UnlockMutex(Mutex *value) { mutexUnlock(value); return 0; }
int InitCondition(CondVar *value) { condvarInit(value); return 0; }
void FreeCondition(CondVar *) {}
int SignalCondition(CondVar *value) { return condvarWakeOne(value); }
int BroadcastCondition(CondVar *value) { return condvarWakeAll(value); }
int WaitCondition(CondVar *value, Mutex *mutex) { return condvarWait(value, mutex); }

bool DecodeUrl(std::string_view input, std::string &output) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    if (input.empty() || input.size() % 4 == 1)
        return false;
    unsigned bits = 0;
    unsigned value = 0;
    for (const char ch : input) {
        const auto digit = alphabet.find(ch);
        if (digit == alphabet.npos)
            return false;
        value = (value << 6) | digit;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            output.push_back(static_cast<char>(value >> bits));
        }
    }
    return (value & ((1u << bits) - 1)) == 0;
}

bool ParseObject(rapidjson::Document &doc, std::string_view json) {
    if (json.empty() || json.contains('\0'))
        return false;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(json.data(), json.size());
    return !doc.HasParseError() && doc.IsObject();
}

bool UniqueFields(const rapidjson::Value &object) {
    std::set<std::string_view> fields;
    for (const auto &member : object.GetObject()) {
        const std::string_view name(member.name.GetString(), member.name.GetStringLength());
        if (name.contains('\0') || !fields.insert(name).second)
            return false;
    }
    return true;
}

std::string_view String(const rapidjson::Value &object, const char *field) {
    const auto it = object.FindMember(field);
    if (it == object.MemberEnd() || !it->value.IsString())
        return {};
    return {it->value.GetString(), it->value.GetStringLength()};
}

std::string DerField(char tag, std::string_view value) {
    std::string encoded(1, tag);
    const auto length = value.size();
    if (length < 128) {
        encoded.push_back(static_cast<char>(length));
    } else if (length < 256) {
        encoded.push_back(static_cast<char>(0x81));
        encoded.push_back(static_cast<char>(length));
    } else {
        encoded.push_back(static_cast<char>(0x82));
        encoded.push_back(static_cast<char>(length >> 8));
        encoded.push_back(static_cast<char>(length));
    }
    encoded.append(value);
    return encoded;
}

std::string DerInteger(std::string_view value) {
    if (static_cast<unsigned char>(value.front()) & 0x80)
        return DerField(0x02, std::string(1, '\0') + std::string(value));
    return DerField(0x02, value);
}

std::string_view Trim(std::string_view value) {
    constexpr std::string_view spaces = " \t\r\n";
    const auto first = value.find_first_not_of(spaces);
    return first == value.npos ? std::string_view{} : value.substr(first, value.find_last_not_of(spaces) - first + 1);
}

bool Number(std::string_view value, u64 &out) {
    if (value.empty())
        return false;
    const auto converted = std::from_chars(value.data(), value.data() + value.size(), out);
    return converted.ec == std::errc{} && converted.ptr == value.data() + value.size();
}

u64 Freshness(std::string_view control, std::string_view age) {
    u64 maximum = 0;
    u64 elapsed = 0;
    bool seen_max = false;
    while (!control.empty()) {
        const auto comma = control.find(',');
        const auto directive = Trim(control.substr(0, comma));
        if (directive == "no-store" || directive == "no-cache")
            return 0;
        if (directive.starts_with("max-age=")) {
            if (seen_max || !Number(directive.substr(8), maximum))
                return 0;
            seen_max = true;
        }
        if (comma == control.npos)
            break;
        control.remove_prefix(comma + 1);
    }
    if ((!age.empty() && !Number(Trim(age), elapsed)) || elapsed >= maximum)
        return 0;
    return std::min<u64>(maximum - elapsed, 3600) * Second;
}

bool CheckClaims(const rapidjson::Value &claims, const PushConfig &config, u64 now) {
    const auto issuer = String(claims, "iss");
    const auto exp = claims.FindMember("exp");
    const auto iat = claims.FindMember("iat");
    const auto verified = claims.FindMember("email_verified");
    return (issuer == "https://accounts.google.com" || issuer == "accounts.google.com") &&
           String(claims, "aud") == config.audience && String(claims, "email") == config.service_account_email &&
           verified != claims.MemberEnd() && verified->value.IsTrue() &&
           exp != claims.MemberEnd() && exp->value.IsUint64() && exp->value.GetUint64() > now &&
           iat != claims.MemberEnd() && iat->value.IsUint64() && iat->value.GetUint64() <= now + ClockSkewSeconds &&
           exp->value.GetUint64() >= iat->value.GetUint64() &&
           exp->value.GetUint64() - iat->value.GetUint64() <= MaxTokenLifetime;
}

} // namespace

bool PushAuth::LoadKeys(std::vector<Key> &out, u64 &valid_for) {
    std::string body, cache_control, age;
    if (!FetchGoogleKeys(body, cache_control, age))
        return false;
    valid_for = Freshness(cache_control, age);
    rapidjson::Document document;
    if (!valid_for || !ParseObject(document, body) || !UniqueFields(document) || !document.HasMember("keys"))
        return false;
    const auto &keys = document["keys"];
    if (!keys.IsArray() || keys.Empty() || keys.Size() > 16)
        return false;

    std::set<std::string_view> ids;
    for (const auto &key : keys.GetArray()) {
        if (!key.IsObject() || !UniqueFields(key))
            return false;
        if (String(key, "kty") != "RSA" || String(key, "alg") != "RS256" || String(key, "use") != "sig")
            continue;
        const auto id = String(key, "kid");
        std::string modulus, exponent;
        if (id.empty() || id.size() > 128 || id.contains('\0') || !ids.insert(id).second ||
            !DecodeUrl(String(key, "n"), modulus) || !DecodeUrl(String(key, "e"), exponent) ||
            modulus.size() < 256 || modulus.size() > 512 || !(static_cast<unsigned char>(modulus.front()) & 0x80) ||
            exponent.size() > 4 || !exponent.front())
            return false;
        out.push_back({std::string(id), DerField(0x30, DerInteger(modulus) + DerInteger(exponent)), modulus.size()});
    }
    return !out.empty();
}

Authentication PushAuth::Verify(std::string_view token, const PushConfig &config) {
    if (token.size() > MaxTokenBytes)
        return Authentication::Invalid;
    const auto first = token.find('.');
    const auto second = first == token.npos ? token.npos : token.find('.', first + 1);
    if (second == token.npos)
        return Authentication::Invalid;
    std::string protected_header, payload, signature;
    if (!DecodeUrl(token.substr(0, first), protected_header) ||
        !DecodeUrl(token.substr(first + 1, second - first - 1), payload) ||
        !DecodeUrl(token.substr(second + 1), signature))
        return Authentication::Invalid;

    rapidjson::Document header, claims;
    if (!ParseObject(header, protected_header) || !UniqueFields(header) || String(header, "alg") != "RS256" ||
        header.HasMember("crit") || header.HasMember("b64") ||
        !ParseObject(claims, payload) || !UniqueFields(claims))
        return Authentication::Invalid;

    u64 now = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &now)))
        return Authentication::Unavailable;
    if (!CheckClaims(claims, config, now))
        return Authentication::Invalid;

    Key key;
    {
        std::scoped_lock lock(mutex_);
        if (armTicksToNs(armGetSystemTick()) >= expires_at_)
            return Authentication::Unavailable;
        const auto match = std::ranges::find(keys_, String(header, "kid"), &Key::id);
        if (match == keys_.end() || signature.size() != match->signature_bytes)
            return Authentication::Invalid;
        key = *match;
    }

    constexpr auto algorithm = PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_256);
    auto attributes = psa_key_attributes_init();
    psa_set_key_type(&attributes, PSA_KEY_TYPE_RSA_PUBLIC_KEY);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&attributes, algorithm);
    mbedtls_svc_key_id_t id{};
    if (psa_import_key(&attributes, reinterpret_cast<const u8 *>(key.der.data()), key.der.size(), &id) != PSA_SUCCESS)
        return Authentication::Unavailable;
    const auto result = psa_verify_message(id, algorithm, reinterpret_cast<const u8 *>(token.data()), second,
                                           reinterpret_cast<const u8 *>(signature.data()), signature.size());
    psa_destroy_key(id);
    return result == PSA_SUCCESS ? Authentication::Valid : Authentication::Invalid;
}

void PushAuth::Refresh() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        std::vector<Key> fresh;
        u64 valid_for = 0;
        const auto request_start = armTicksToNs(armGetSystemTick());
        lock.unlock();
        const bool loaded = LoadKeys(fresh, valid_for);
        lock.lock();
        u64 wait = 5 * Second;
        if (loaded) {
            if (keys_.empty()) {
                constexpr std::string_view message = "[messaging] Google push signing keys loaded\n";
                svcOutputDebugString(message.data(), message.size());
            }
            keys_ = std::move(fresh);
            expires_at_ = request_start + valid_for;
            wait = std::clamp<u64>(valid_for / 2, Second, 300 * Second);
        }
        if (!stopping_)
            condvarWaitTimeout(&changed_, mutex_.native_handle(), wait);
    }
}

Result InitializeMessagingCrypto() {
    // Called on the main thread before starting workers.
    static bool initialized = false;
    if (initialized)
        return 0;
    mbedtls_threading_set_alt(InitMutex, FreeMutex, LockMutex, UnlockMutex, InitCondition, FreeCondition,
                              SignalCondition, BroadcastCondition, WaitCondition);
    if (R_FAILED(timeInitialize()) || R_FAILED(csrngInitialize()) || psa_crypto_init() != PSA_SUCCESS)
        return MAKERESULT(ResultModule, static_cast<u32>(Error::Unavailable));
    initialized = true;
    return 0;
}

Result PushAuth::Start() {
    if (started_)
        return 0;
    if (const auto result = InitializeMessagingCrypto(); R_FAILED(result))
        return result;
    const auto created = threadCreate(&thread_, [](void *context) {
        static_cast<PushAuth *>(context)->Refresh();
    }, this, nullptr, 64 * 1024, 44, -2);
    if (R_FAILED(created))
        return created;
    const auto result = threadStart(&thread_);
    if (R_FAILED(result))
        threadClose(&thread_);
    started_ = R_SUCCEEDED(result);
    return result;
}

PushAuth::~PushAuth() {
    if (!started_)
        return;
    {
        std::scoped_lock lock(mutex_);
        stopping_ = true;
        condvarWakeOne(&changed_);
    }
    threadWaitForExit(&thread_);
    threadClose(&thread_);
}

} // namespace messaging
