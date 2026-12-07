#include <kumo/cloud/google_signer.hpp>
#include <kumo/cloud/google_auth.hpp>
#include <mbedtls/pk.h>
#include <psa/crypto.h>
#include <array>

namespace kumo::cloud {
namespace {
bool SignRsaSha256(std::string_view pem, std::string_view input, std::string &signature) {
    if (pem.empty() || pem.size() > 16384 || input.empty())
        return false;
    std::string key(pem);
    mbedtls_pk_context context;
    mbedtls_pk_init(&context);
    auto rc = mbedtls_pk_parse_key(&context, reinterpret_cast<const unsigned char *>(key.c_str()),
                                   key.size() + 1, nullptr, 0);
    std::array<unsigned char, 32> hash{};
    size_t hash_size = 0;
    std::array<unsigned char, MBEDTLS_PK_SIGNATURE_MAX_SIZE> buffer{};
    size_t written = 0;
    bool ok = rc == 0 && mbedtls_pk_get_key_type(&context) == PSA_KEY_TYPE_RSA_KEY_PAIR &&
              psa_hash_compute(PSA_ALG_SHA_256, reinterpret_cast<const unsigned char *>(input.data()),
                               input.size(), hash.data(), hash.size(), &hash_size) == PSA_SUCCESS &&
              mbedtls_pk_sign(&context, MBEDTLS_MD_SHA256, hash.data(), hash_size, buffer.data(),
                              buffer.size(), &written) == 0;
    if (ok)
        signature.assign(reinterpret_cast<const char *>(buffer.data()), written);
    mbedtls_pk_free(&context);
    // Best-effort wipe of the temporary key copy.
    for (volatile char &c : key)
        c = 0;
    return ok;
}
} // namespace

bool SignJwt(std::string_view pem, std::string_view input, std::string &signature) {
    std::string bytes;
    if (!SignRsaSha256(pem, input, bytes))
        return false;
    signature = Base64Url(bytes);
    return true;
}

bool GoogleServiceAccountToken::Sign(std::string_view input, std::string &signature) const {
    return SignRsaSha256(account_.private_key, input, signature);
}
} // namespace kumo::cloud
