#include "gcs_backend.hpp"
#include "gcs_request.hpp"
#include "presign.hpp"
#include <switch.h>

namespace bucket::gcs {
Error Backend::Presign(std::string_view bucket, std::string_view key, std::string_view signer,
                       std::uint32_t expires_in, bool upload, bool allow_overwrite, SignedRequest &result) {
    if (!ValidPresignKey(key) || bucket == "." || bucket == "..")
        return Error::InvalidArgument;
    const auto local_signer = token_.SignerEmail();
    if (!local_signer.empty())
        signer = local_signer;
    if (signer.empty())
        return Error::Unsupported;

#ifdef BUCKET_TEST_HTTP
    const u64 wall = 1767225600;
#else
    u64 wall = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) || wall > INT64_MAX)
        return Error::Unauthenticated;
#endif
    std::string stamp;
    if (!FormatSigningTime(wall, stamp))
        return Error::Unauthenticated;

    const std::string host = "storage.googleapis.com";
    const auto path = "/" + EncodeComponent(bucket) + EncodeObjectPath(key);
    const bool create_only = upload && !allow_overwrite;
    const std::string_view header = create_only ? "x-goog-if-generation-match: 0" : "";
    const std::string headers = "host:" + host + (create_only ? "\nx-goog-if-generation-match:0\n" : "\n");
    const std::string_view names = create_only ? "host;x-goog-if-generation-match" : "host";
    const auto scope = stamp.substr(0, 8) + "/auto/storage/goog4_request";
    // IAM rotates its signing keys. Google guarantees their availability for at least 12 hours.
    if (local_signer.empty() && expires_in > 12 * 60 * 60)
        return Error::InvalidArgument;
    const auto query = "X-Goog-Algorithm=GOOG4-RSA-SHA256&X-Goog-Credential=" +
                       EncodeComponent(std::string(signer) + "/" + scope) + "&X-Goog-Date=" + stamp +
                       "&X-Goog-Expires=" + std::to_string(expires_in) +
                       "&X-Goog-SignedHeaders=" + EncodeComponent(names);
    const auto canonical = CanonicalSignedRequest(upload, path, query, headers, names);
    unsigned char digest[32]{};
    sha256CalculateHash(digest, canonical.data(), canonical.size());
    const auto hash = SignatureHex({reinterpret_cast<const char *>(digest), sizeof(digest)});
    const auto input = "GOOG4-RSA-SHA256\n" + stamp + "\n" + scope + "\n" + hash;
    std::string auth, signature;
    if (local_signer.empty()) {
        const auto error = Authorize(auth);
        if (error != Error::Ok)
            return error;
    }
    const auto error = token_.Sign(signer, input, auth, signature);
    if (error != Error::Ok)
        return error;
    result = {"https://" + host + path + "?" + query + "&X-Goog-Signature=" + SignatureHex(signature),
              std::string(header)};
    return Error::Ok;
}
} // namespace bucket::gcs
