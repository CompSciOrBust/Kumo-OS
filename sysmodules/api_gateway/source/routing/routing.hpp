#pragma once
#include <agw/method.hpp>
#include <agw/limits.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
namespace agw::routing {
using ::agw::Method;
enum class Kind : std::uint8_t { Http, WebSocket };
struct Target {
    std::string_view path, query;
};
bool parse_target(std::string_view raw, Target &out);
struct Route {
    std::uint32_t id;
    Method method;
    Kind kind;
    std::string_view path;
    std::uint64_t max_body;
    bool streaming{};
};
bool valid_route(const Route &route);
bool overlaps(std::string_view a, std::string_view b);
// Registry owns template bytes; caller synchronizes access and generation.
class Registry {
  public:
    enum class AddResult { Ok, Invalid, Conflict, Full };
    AddResult add(std::uint64_t owner, std::uint64_t generation, std::span<const Route> routes);
    void remove(std::uint64_t owner);
    struct Match {
        enum class Result { NotFound, MethodNotAllowed, Found } result{};
        std::uint64_t owner{}, generation{};
        std::uint32_t id{};
        std::uint64_t max_body{};
        bool streaming{};
        std::array<char, 32> allow{};
        std::size_t allow_size{};
    };
    Match match(std::string_view path, Method method, Kind kind) const;

  private:
    struct Entry {
        std::uint64_t owner{}, generation{};
        std::uint32_t id{};
        std::uint64_t max_body{};
        bool streaming{};
        Method method{};
        Kind kind{};
        std::array<char, 128> path{};
        std::uint8_t size{};
    };
    std::array<Entry, MaxRoutesTotal> entries_{};
    std::size_t count_{};
};
} // namespace agw::routing
