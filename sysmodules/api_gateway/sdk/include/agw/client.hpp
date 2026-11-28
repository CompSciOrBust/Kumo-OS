#pragma once
#include "method.hpp"
#include "limits.hpp"
#include "headers.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <switch.h>
namespace agw::sdk {
using ::agw::Method;
constexpr Result InvalidArgument = MAKERESULT(490, 1);
constexpr Result UnsupportedVersion = MAKERESULT(490, 2);
constexpr Result PermissionDenied = MAKERESULT(490, 3);
constexpr Result AlreadyRegistered = MAKERESULT(490, 4);
constexpr Result NotRegistered = MAKERESULT(490, 5);
constexpr Result WouldBlock = MAKERESULT(490, 6);
constexpr Result StaleRequest = MAKERESULT(490, 7);
constexpr Result Unavailable = MAKERESULT(490, 8);
constexpr Result RouteConflict = MAKERESULT(490, 9);
enum class RouteKind : std::uint8_t { Http = 0, WebSocket = 1 };
enum class WebSocketEventType : std::uint8_t { None = 0, Open = 1, Message = 2, Closed = 3 };
enum class WebSocketOpcode : std::uint8_t { None = 0, Text = 1, Binary = 2 };
struct Route {
    std::uint32_t id;
    Method method;
    RouteKind kind;
    std::string_view path;
    std::uint64_t max_body;
    bool streaming{};
};
struct Request {
    std::uint64_t sequence, deadline;
    std::array<std::byte, 16> request_id;
    std::uint32_t route_id;
    Method method;
    std::uint8_t transport;
    std::string_view path, query;
    std::array<Header, MaxHeaders> headers{};
    std::size_t header_count{};
    std::span<const Header> Headers() const { return std::span(headers).first(header_count); }
    std::span<const std::byte> body;
    bool streaming_body{};
};
struct WebSocketEvent {
    std::uint64_t channel;
    WebSocketEventType event;
    WebSocketOpcode opcode;
    std::uint16_t close_code;
    std::span<const std::byte> payload;
};
// One caller serializes access to each Client; callbacks may use separate
// application synchronization. Returned views reference the caller's buffer.
class Client {
  public:
    Client() = default;
    ~Client() { Close(); }
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;
    Client(Client &&) = delete;
    Client &operator=(Client &&) = delete;
    static Result DecodeRequest(std::span<const std::byte> buffer, Request &request);
    Result GetProtocol(std::uint16_t &major, std::uint16_t &minor);
    Result Connect();
    void Close();
    Result Register(std::span<const Route> routes);
    Result Unregister();
    Result Wait(std::uint64_t timeout_ns);
    Result Claim(std::span<std::byte> buffer, Request &request);
    Result ClaimWebSocket(std::span<std::byte> buffer, WebSocketEvent &event,
                          std::uint64_t excluded_channel = 0);
    Result Complete(std::uint64_t sequence, std::uint16_t status, std::string_view type,
                    std::span<const std::byte> body, std::span<std::byte> scratch);
    Result Complete(std::uint64_t sequence, std::uint16_t status, std::span<const Header> headers,
                    std::span<const std::byte> body, std::span<std::byte> scratch);
    Result BeginStream(std::uint64_t sequence, std::uint16_t status, std::span<const Header> headers,
                       std::uint64_t length, bool chunked);
    Result CheckClaim(std::uint64_t sequence, bool &cancelled);
    Result ReadBody(std::uint64_t sequence, std::span<std::byte> buffer, std::size_t &size, bool &end);
    Result AbandonBody(std::uint64_t sequence);
    Result BeginStream(std::uint64_t sequence, std::uint16_t status, std::string_view type,
                       std::uint64_t length, bool chunked, std::string_view filename = {});
    Result WriteStream(std::uint64_t sequence, std::span<const std::byte> block);
    Result EndStream(std::uint64_t sequence, bool abort = false);
    Result ResolveWebSocket(std::uint64_t channel, bool accept);
    Result SendWebSocket(std::uint64_t channel, WebSocketOpcode opcode,
                         std::span<const std::byte> bytes);
    Result CloseWebSocket(std::uint64_t channel, std::uint16_t code, std::string_view reason = {});
    std::uint64_t Generation() const { return generation_; }

  private:
    Service service_{};
    Event event_{};
    std::uint64_t generation_{};
};
} // namespace agw::sdk
