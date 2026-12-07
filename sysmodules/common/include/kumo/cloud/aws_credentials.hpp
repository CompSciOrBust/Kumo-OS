#pragma once

#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

namespace kumo::cloud {
struct AwsCredentials {
    std::string access_key_id, secret_access_key, session_token;
};

// AwsCredentials can become HTTP header values; reject controls, whitespace and NUL.
inline bool ValidAwsCredentials(const AwsCredentials &credentials) {
    if (credentials.access_key_id.empty() || credentials.access_key_id.size() > 128 ||
        credentials.secret_access_key.empty() || credentials.secret_access_key.size() > 128 ||
        credentials.session_token.size() > 8192)
        return false;
    for (char c : credentials.access_key_id)
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
            return false;
    for (const auto *value : {&credentials.secret_access_key, &credentials.session_token})
        for (unsigned char c : *value)
            if (c <= 32 || c >= 127)
                return false;
    return true;
}
} // namespace kumo::cloud
