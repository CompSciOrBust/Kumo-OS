#include "sns_message.hpp"
#include <mbedtls/x509_crt.h>
#include <mbedtls/pk.h>
#include <psa/crypto.h>
#include <array>
#include <ctime>
#include <tuple>

namespace messaging {
bool VerifySnsSignature(const SnsMessage &message, std::string_view pem, std::uint64_t now) {
    if ((message.signature_version != 1 && message.signature_version != 2) || pem.empty() ||
        pem.size() > 16 * 1024 || pem.contains('\0') || now < 1577836800 || now > INT64_MAX)
        return false;
    mbedtls_x509_crt certificate;
    mbedtls_x509_crt_init(&certificate);
    std::string text(pem);
    const auto parsed = mbedtls_x509_crt_parse(
        &certificate, reinterpret_cast<const unsigned char *>(text.c_str()), text.size() + 1);
    time_t wall = now;
    tm utc{};
    const auto algorithm = message.signature_version == 1 ? PSA_ALG_SHA_1 : PSA_ALG_SHA_256;
    bool valid = parsed == 0 && !certificate.next && gmtime_r(&wall, &utc) &&
                 mbedtls_pk_can_do_psa(&certificate.pk, PSA_ALG_RSA_PKCS1V15_SIGN(algorithm),
                                       PSA_KEY_USAGE_VERIFY_HASH) &&
                 mbedtls_pk_get_bitlen(&certificate.pk) >= 2048 &&
                 mbedtls_pk_get_bitlen(&certificate.pk) <= 4096;
    if (valid) {
        const auto date = [](const mbedtls_x509_time &t) {
            return std::tuple(t.year, t.mon, t.day, t.hour, t.min, t.sec);
        };
        const auto current =
            std::tuple(utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
        valid = date(certificate.valid_from) <= current && current <= date(certificate.valid_to);
    }
    // Certificate provenance is established by verified HTTPS to the exact allowlisted
    // SNS regional host. Redirects are never followed by the shared transport.
    if (valid) {
        const auto md = message.signature_version == 1 ? MBEDTLS_MD_SHA1 : MBEDTLS_MD_SHA256;
        std::array<unsigned char, PSA_HASH_MAX_SIZE> hash{};
        std::size_t length = 0;
        valid =
            psa_hash_compute(algorithm, reinterpret_cast<const unsigned char *>(message.canonical.data()),
                             message.canonical.size(), hash.data(), hash.size(), &length) == PSA_SUCCESS &&
            mbedtls_pk_verify(&certificate.pk, md, hash.data(), length,
                              reinterpret_cast<const unsigned char *>(message.signature.data()),
                              message.signature.size()) == 0;
    }
    mbedtls_x509_crt_free(&certificate);
    return valid;
}
} // namespace messaging
