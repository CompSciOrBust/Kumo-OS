#pragma once

#include <kumo/secrets.h>
#include <kumo/detail_handle.hpp>
#include <chrono>
#include <span>
#include <string_view>

namespace kumo {
class SecretRequest : private detail::OwnedHandle<::SecretRequest, secretsClose> {
public:
    void Close() { secretsClose(&handle_); }
    Result BeginGet(std::string_view alias);
    Event *GetEvent() { return secretsGetEvent(&handle_); }
    Result Wait(std::chrono::nanoseconds timeout) {
        return secretsWait(&handle_, timeout.count() > 0 ? static_cast<u64>(timeout.count()) : 0);
    }
    Result ReadInto(std::span<std::byte> buffer, SecretReadResult &out) {
        return secretsRead(&handle_, buffer.data(), buffer.size(), &out);
    }

};
} // namespace kumo
