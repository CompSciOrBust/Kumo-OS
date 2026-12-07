#include <kumo/cloud/credential_secret.hpp>
#include <secrets/client.hpp>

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
            Service root{};
            if (R_FAILED(secrets::client::Connect(root)))
                break;
            secrets::ReadReply reply{};
            auto buffer = std::as_writable_bytes(std::span(bytes));
            const auto now = Now();
            const Result result = now < deadline
                ? secrets::client::GetSecret(root, alias, buffer, reply, deadline - now)
                : MAKERESULT(secrets::ResultModule, static_cast<u32>(secrets::Status::Expired));
            serviceClose(&root);
            if (R_SUCCEEDED(result) && reply.status == secrets::Status::Ok) {
                const bool loaded = reply.size && reply.size <= capacity &&
                                    parse(std::string_view(bytes.data(), reply.size));
                EraseSecret(bytes);
                return loaded;
            }
            // Metadata detection and clock synchronization can still be in progress at boot.
            if (R_FAILED(result) && result != MAKERESULT(secrets::ResultModule,
                                                        static_cast<u32>(secrets::Status::Busy)))
                break;
            if (R_SUCCEEDED(result) && reply.status != secrets::Status::Unavailable)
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
