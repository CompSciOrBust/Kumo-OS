#pragma once

#include <switch.h>
#include <string_view>
#include <utility>

namespace kumo::detail {
inline constexpr Result BadInput = MAKERESULT(Module_Libnx, LibnxError_BadInput);
inline constexpr Result BadReply = MAKERESULT(Module_Libnx, LibnxError_IoError);

inline std::string_view BoundedText(const char *text, size_t maximum) {
    if (!text)
        return {};
    size_t size = 0;
    while (size <= maximum && text[size])
        ++size;
    return {text, size};
}

inline void CloseSession(Service &session) {
    if (serviceIsActive(&session))
        serviceClose(&session);
}

struct LocalSession {
    Service session{};

    LocalSession() = default;
    LocalSession(const LocalSession &) = delete;
    LocalSession &operator=(const LocalSession &) = delete;
    ~LocalSession() { CloseSession(session); }
    Service Release() { return std::exchange(session, {}); }
};
} // namespace kumo::detail
