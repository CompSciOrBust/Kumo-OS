#pragma once
#include "client.hpp"
#include <array>

namespace agw::sdk {
// HTTP handlers receive a controller-defined context, which owns the request
// and any resources needed to respond. WebSocket routes have no HTTP handler.
template <class Context> struct RouteHandler {
    Route route;
    void (*handler)(Context &);
};

template <class Context, std::size_t Count> class RouteRegistry {
    static_assert(Count > 0 && Count <= MaxRoutesPerController,
                  "route count must be within MaxRoutesPerController");

  public:
    constexpr explicit RouteRegistry(std::array<RouteHandler<Context>, Count> entries)
        : entries_(entries) {
        for (std::size_t i = 0; i < Count; ++i)
            routes_[i] = entries_[i].route;
    }

    constexpr std::span<const Route> Routes() const { return routes_; }

    // Returns false for an unknown route or a route without an HTTP handler.
    bool Dispatch(std::uint32_t route_id, Context &context) const {
        for (const auto &entry : entries_)
            if (entry.route.id == route_id && entry.handler) {
                entry.handler(context);
                return true;
            }
        return false;
    }

  private:
    std::array<RouteHandler<Context>, Count> entries_;
    std::array<Route, Count> routes_{};
};

template <class Context, class... Entries>
constexpr auto MakeRouteRegistry(RouteHandler<Context> first, Entries... rest) {
    return RouteRegistry<Context, 1 + sizeof...(rest)>(
        std::array<RouteHandler<Context>, 1 + sizeof...(rest)>{first, rest...});
}
} // namespace agw::sdk

// Define HandlerContext in the enclosing scope before declaring handlers. Each
// declaration creates a <name>_route entry for an explicit route registry.
#define AGW_DETAIL_ROUTE(id, method, path, max_body, name)                                  \
    void name(HandlerContext &context);                                                    \
    constexpr ::agw::sdk::RouteHandler<HandlerContext> name##_route{                        \
        {id, method, ::agw::sdk::RouteKind::Http, path, max_body}, &name};                 \
    void name(HandlerContext &context)
#define AGW_GET(id, path, name) AGW_DETAIL_ROUTE(id, ::agw::Method::Get, path, 0, name)
#define AGW_POST(id, path, max_body, name) AGW_DETAIL_ROUTE(id, ::agw::Method::Post, path, max_body, name)
#define AGW_PUT(id, path, max_body, name) AGW_DETAIL_ROUTE(id, ::agw::Method::Put, path, max_body, name)
#define AGW_PATCH(id, path, max_body, name) AGW_DETAIL_ROUTE(id, ::agw::Method::Patch, path, max_body, name)
#define AGW_DELETE(id, path, name) AGW_DETAIL_ROUTE(id, ::agw::Method::Delete, path, 0, name)

// Streaming request bodies are read through HttpContext::ReadBody.
#define AGW_DETAIL_STREAM_ROUTE(id, method, path, max_body, name)                         \
    void name(HandlerContext &context);                                                    \
    constexpr ::agw::sdk::RouteHandler<HandlerContext> name##_route{                        \
        {id, method, ::agw::sdk::RouteKind::Http, path, max_body, true}, &name};            \
    void name(HandlerContext &context)
#define AGW_POST_STREAM(id, path, max_body, name) AGW_DETAIL_STREAM_ROUTE(id, ::agw::Method::Post, path, max_body, name)
#define AGW_PUT_STREAM(id, path, max_body, name) AGW_DETAIL_STREAM_ROUTE(id, ::agw::Method::Put, path, max_body, name)
#define AGW_PATCH_STREAM(id, path, max_body, name) AGW_DETAIL_STREAM_ROUTE(id, ::agw::Method::Patch, path, max_body, name)

// WebSocket events are dispatched through the runtime's shared callback.
#define AGW_WEBSOCKET(id, path, name)                                                     \
    constexpr ::agw::sdk::RouteHandler<HandlerContext> name{                             \
        {id, ::agw::Method::Get, ::agw::sdk::RouteKind::WebSocket, path, 0}, nullptr}
