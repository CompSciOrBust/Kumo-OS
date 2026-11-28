#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace agw {

template<std::size_t Capacity>
struct Text {
    std::array<char, Capacity + 1> value{};
    std::size_t length{};

    bool assign(std::string_view text) {
        if (text.size() > Capacity) return false;
        text.copy(value.data(), text.size());
        length = text.size();
        value[length] = '\0';
        return true;
    }

    std::string_view view() const { return {value.data(), length}; }
};

struct ListenerConfig {
    bool enabled{};
    bool primary{};
    std::uint16_t port{};
    Text<253> host;
};

struct Config {
    ListenerConfig http;
    ListenerConfig https;
    Text<64> certificate;
    Text<64> private_key;
};

bool ParseConfig(std::string_view json, Config& output);
bool LoadConfig(Config& output);

}
