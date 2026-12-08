#pragma once

#include <utility>

namespace kumo::detail {
template <class Handle, void (*Close)(Handle *)>
class OwnedHandle {
public:
    OwnedHandle() = default;
    OwnedHandle(const OwnedHandle &) = delete;
    OwnedHandle &operator=(const OwnedHandle &) = delete;
    OwnedHandle(OwnedHandle &&other) noexcept : handle_(std::exchange(other.handle_, {})) {}
    OwnedHandle &operator=(OwnedHandle &&other) noexcept {
        if (this != &other) {
            Close(&handle_);
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }
    ~OwnedHandle() { Close(&handle_); }

protected:
    Handle handle_{};
};
} // namespace kumo::detail
