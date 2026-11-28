#include <agw/routes.hpp>
#include <cassert>

namespace {
struct HandlerContext { int called = 0; };
AGW_GET(1, "/items", GetItems) { context.called = 1; }
AGW_POST(2, "/items", 1024, CreateItem) { context.called = 2; }
AGW_PUT(3, "/items/{id}", 2048, PutItem) { context.called = 3; }
AGW_PATCH(4, "/items/{id}", 512, PatchItem) { context.called = 4; }
AGW_DELETE(5, "/items/{id}", DeleteItem) { context.called = 5; }
AGW_WEBSOCKET(6, "/ws", socket);
constexpr auto registry = agw::sdk::MakeRouteRegistry(
    GetItems_route, CreateItem_route, PutItem_route, PatchItem_route, DeleteItem_route, socket);
constexpr auto maximum_entries = [] {
    std::array<agw::sdk::RouteHandler<HandlerContext>, agw::MaxRoutesPerController> entries{};
    for (std::size_t i = 0; i < entries.size(); ++i)
        entries[i] = {{static_cast<std::uint32_t>(i + 1), agw::Method::Get, agw::sdk::RouteKind::Http, "/api/v1/x", 0},
                      &GetItems};
    return entries;
}();
constexpr agw::sdk::RouteRegistry<HandlerContext, agw::MaxRoutesPerController> maximum_registry(maximum_entries);
static_assert(maximum_registry.Routes().size() == agw::MaxRoutesPerController);
static_assert(registry.Routes().size() == 6);
static_assert(static_cast<std::uint8_t>(agw::Method::Unknown) == 0);
static_assert(static_cast<std::uint8_t>(agw::Method::Get) == 1);
static_assert(static_cast<std::uint8_t>(agw::Method::Post) == 2);
static_assert(static_cast<std::uint8_t>(agw::Method::Put) == 3);
static_assert(static_cast<std::uint8_t>(agw::Method::Patch) == 4);
static_assert(static_cast<std::uint8_t>(agw::Method::Delete) == 5);
static_assert(registry.Routes()[1].method == agw::Method::Post && registry.Routes()[1].max_body == 1024);
static_assert(registry.Routes()[5].kind == agw::sdk::RouteKind::WebSocket);
static_assert(registry.Routes()[5].method == agw::Method::Get);
static_assert(registry.Routes()[5].path == "/ws" && registry.Routes()[5].max_body == 0);
static_assert(static_cast<std::uint8_t>(agw::sdk::RouteKind::Http) == 0);
static_assert(static_cast<std::uint8_t>(agw::sdk::RouteKind::WebSocket) == 1);
static_assert(static_cast<std::uint8_t>(agw::sdk::WebSocketEventType::Open) == 1);
static_assert(static_cast<std::uint8_t>(agw::sdk::WebSocketEventType::Message) == 2);
static_assert(static_cast<std::uint8_t>(agw::sdk::WebSocketEventType::Closed) == 3);
static_assert(static_cast<std::uint8_t>(agw::sdk::WebSocketOpcode::None) == 0);
static_assert(static_cast<std::uint8_t>(agw::sdk::WebSocketOpcode::Text) == 1);
static_assert(static_cast<std::uint8_t>(agw::sdk::WebSocketOpcode::Binary) == 2);
}
int main() {
    HandlerContext context;
    for (unsigned id = 1; id <= 5; ++id) {
        assert(registry.Dispatch(id, context));
        assert(context.called == static_cast<int>(id));
    }
    assert(!registry.Dispatch(6, context));
    assert(!registry.Dispatch(99, context));
    assert(context.called == 5);
    assert(maximum_registry.Dispatch(agw::MaxRoutesPerController, context));
    assert(context.called == 1);
}
