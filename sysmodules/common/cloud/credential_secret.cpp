#include <kumo/cloud/credential_secret.hpp>
#include <kumo/secrets.hpp>
#include <secrets/protocol.hpp>

namespace kumo::cloud {
namespace {
constexpr u64 Second = 1'000'000'000;
constexpr u64 StartupTimeout = 30 * Second;

u64 Now() { return armTicksToNs(armGetSystemTick()); }

bool SecretsPortPresent() {
    constexpr u32 AtmosphereHasService = 65100;
    const auto name = smEncodeName(secrets::ServiceName);
    u8 present = 0;
    return R_SUCCEEDED(tipcDispatchInOut(smGetServiceSessionTipc(), AtmosphereHasService, name, present)) &&
           present;
}

template<class Parse>
bool LoadSecret(std::string_view alias, std::size_t capacity, Parse parse) {
    std::string bytes(capacity, '\0');
    const auto deadline = Now() + StartupTimeout;
    while (Now() < deadline) {
        if (SecretsPortPresent()) {
            kumo::SecretRequest request;
            Result result = request.BeginGet(alias);
            SecretReadResult reply{};
            if (R_SUCCEEDED(result)) {
                const auto now = Now();
                result = now < deadline
                    ? request.Wait(std::chrono::nanoseconds(deadline - now))
                    : MAKERESULT(secrets::ResultModule, static_cast<u32>(secrets::Status::Expired));
                if (R_SUCCEEDED(result))
                    result = request.ReadInto(std::as_writable_bytes(std::span(bytes)), reply);
            }
            if (R_SUCCEEDED(result) && reply.status == SecretsOk) {
                const bool loaded = reply.bytes_written && parse(std::string_view(bytes.data(), reply.bytes_written));
                EraseSecret(bytes);
                return loaded;
            }
            // Metadata detection and clock synchronization can still be in progress at boot.
            if (R_FAILED(result) && result != MAKERESULT(secrets::ResultModule,
                                                        static_cast<u32>(secrets::Status::Busy)))
                break;
            if (R_SUCCEEDED(result) && reply.status != SecretsUnavailable)
                break;
        }
        const auto now = Now();
        if (now < deadline)
            svcSleepThread(std::min(Second, deadline - now));
    }
    EraseSecret(bytes);
    return false;
}
} // namespace

bool LoadAwsSecretCredential(std::string_view alias, std::string_view profile, AwsCredentials &out) {
    return LoadSecret(alias, secrets::MaxValueBytes,
                      [&](std::string_view text) { return ParseAwsCredentials(text, profile, out); });
}

bool LoadGoogleSecretCredential(std::string_view alias, ServiceAccount &out) {
    return LoadSecret(alias, 32768, [&](std::string_view text) { return ValidateGoogleServiceAccount(text, out); });
}

} // namespace kumo::cloud
