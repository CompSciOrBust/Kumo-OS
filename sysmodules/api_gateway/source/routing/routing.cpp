#include "routing.hpp"
#include <algorithm>

namespace agw::routing {
namespace {
bool alpha(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool digit(char c) { return c >= '0' && c <= '9'; }
bool literal(char c) {
    return alpha(c) || digit(c) || c == '.' || c == '_' || c == '~' || c == '-';
}
bool hex(char c) { return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
struct Parts {
    std::array<std::string_view, 8> p{};
    std::size_t n{};
};
bool split(std::string_view path, Parts &out, bool templ) {
    if (path.empty() || path[0] != '/' || path.size() > 128)
        return false;
    std::size_t start = 1;
    while (start < path.size()) {
        auto end = path.find('/', start);
        if (end == path.npos)
            end = path.size();
        auto s = path.substr(start, end - start);
        if (s.empty() || s == "." || s == ".." || out.n == 8)
            return false;
        if (templ && s.front() == '{' && s.back() == '}') {
            auto name = s.substr(1, s.size() - 2);
            if (name.empty() || name.size() > 16 || name[0] < 'a' || name[0] > 'z')
                return false;
            for (char c : name)
                if (!(c >= 'a' && c <= 'z') && !digit(c) && c != '_')
                    return false;
            for (std::size_t i = 0; i < out.n; i++)
                if (out.p[i] == s)
                    return false;
        } else {
            if (s.size() > 64)
                return false;
            for (char c : s)
                if (!literal(c))
                    return false;
        }
        out.p[out.n++] = s;
        if (end == path.size())
            return true;
        start = end + 1;
    }
    return false;
}
bool param(std::string_view s) { return !s.empty() && s.front() == '{'; }
bool same_shape(const Parts &a, const Parts &b) {
    if (a.n != b.n)
        return false;
    for (std::size_t i = 0; i < a.n; i++)
        if (param(a.p[i]) != param(b.p[i]) || (!param(a.p[i]) && a.p[i] != b.p[i]))
            return false;
    return true;
}
std::string_view name(Method m) {
    switch (m) {
    case Method::Unknown:
        return {};
    case Method::Get:
        return "GET";
    case Method::Post:
        return "POST";
    case Method::Put:
        return "PUT";
    case Method::Patch:
        return "PATCH";
    case Method::Delete:
        return "DELETE";
    }
    return {};
}
} // namespace
bool parse_target(std::string_view raw, Target &out) {
    if (raw.size() > 1024)
        return false;
    auto q = raw.find('?');
    auto path = raw.substr(0, q);
    auto query = q == raw.npos ? std::string_view{} : raw.substr(q + 1);
    if (query.size() > 512)
        return false;
    for (std::size_t i = 0; i < query.size(); i++) {
        char c = query[i];
        if (c == '%') {
            if (i + 2 >= query.size() || !hex(query[i + 1]) || !hex(query[i + 2]))
                return false;
            i += 2;
        } else if (!(literal(c) || c == '!' || c == '$' || c == '&' || c == '\'' || c == '(' ||
                     c == ')' || c == '*' || c == '+' || c == ',' || c == ';' || c == '=' ||
                     c == ':' || c == '@' || c == '/' || c == '?'))
            return false;
    }
    if (path != "/" && path != "/healthz" && path != "/readyz") {
        Parts p;
        if (!split(path, p, false))
            return false;
    }
    out = {path, query};
    return true;
}
bool valid_route(const Route &r) {
    if (!r.id || name(r.method).empty() || (r.kind != Kind::Http && r.kind != Kind::WebSocket) ||
        (!r.streaming && r.max_body > 65536) ||
        (r.streaming && (!r.max_body || r.kind != Kind::Http)) ||
        ((r.method == Method::Get || r.method == Method::Delete || r.kind == Kind::WebSocket) &&
         r.max_body) ||
        (r.kind == Kind::WebSocket && r.method != Method::Get))
        return false;
    Parts p;
    if (r.path == "/")
        return r.kind == Kind::Http && r.method == Method::Get;
    return split(r.path, p, true) && p.n >= 2 && p.p[0] == "api";
}
bool overlaps(std::string_view a, std::string_view b) {
    if (a == "/" || b == "/")
        return a == b;
    Parts x, y;
    if (!split(a, x, true) || !split(b, y, true) || x.n != y.n)
        return false;
    for (std::size_t i = 0; i < x.n; i++)
        if (!param(x.p[i]) && !param(y.p[i]) && x.p[i] != y.p[i])
            return false;
    return true;
}
Registry::AddResult Registry::add(std::uint64_t owner, std::uint64_t gen,
                                  std::span<const Route> rs) {
    if (!owner || !gen || rs.empty() || rs.size() > MaxRoutesPerController)
        return AddResult::Invalid;
    if (count_ + rs.size() > entries_.size())
        return AddResult::Full;
    for (std::size_t i = 0; i < rs.size(); i++) {
        if (!valid_route(rs[i]))
            return AddResult::Invalid;
        for (std::size_t j = 0; j < i; j++) {
            if (rs[i].id == rs[j].id)
                return AddResult::Invalid;
            if (rs[i].kind == rs[j].kind) {
                if (rs[i].path == "/" || rs[j].path == "/") {
                    if (rs[i].path == rs[j].path)
                        return AddResult::Conflict;
                    continue;
                }
                Parts a, b;
                split(rs[i].path, a, true);
                split(rs[j].path, b, true);
                if (same_shape(a, b) && (rs[i].path != rs[j].path || rs[i].method == rs[j].method))
                    return AddResult::Conflict;
            }
        }
        for (std::size_t j = 0; j < count_; j++) {
            auto &e = entries_[j];
            if (e.owner == owner)
                return AddResult::Invalid;
            if (e.kind == rs[i].kind && overlaps({e.path.data(), e.size}, rs[i].path))
                return AddResult::Conflict;
        }
    }
    for (auto &r : rs) {
        auto &e = entries_[count_++];
        e.owner = owner;
        e.generation = gen;
        e.id = r.id;
        e.max_body = r.max_body;
        e.streaming = r.streaming;
        e.method = r.method;
        e.kind = r.kind;
        e.size = static_cast<std::uint8_t>(r.path.size());
        std::copy(r.path.begin(), r.path.end(), e.path.begin());
    }
    return AddResult::Ok;
}
void Registry::remove(std::uint64_t owner) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < count_; i++)
        if (entries_[i].owner != owner)
            entries_[n++] = entries_[i];
    count_ = n;
}
Registry::Match Registry::match(std::string_view path, Method method, Kind kind) const {
    Parts target;
    Match out;
    if (path != "/" && !split(path, target, false))
        return out;
    const Entry *winner = nullptr;
    Parts wp;
    for (std::size_t i = 0; i < count_; i++) {
        auto &e = entries_[i];
        if (e.kind != kind)
            continue;
        if (std::string_view(e.path.data(), e.size) == "/")
            continue;
        Parts p;
        split({e.path.data(), e.size}, p, true);
        if (p.n != target.n)
            continue;
        bool matches = true;
        for (std::size_t j = 0; j < p.n; j++)
            if (!param(p.p[j]) && p.p[j] != target.p[j])
                matches = false;
        if (!matches)
            continue;
        bool better = !winner;
        if (winner)
            for (std::size_t j = 0; j < p.n; j++)
                if (param(p.p[j]) != param(wp.p[j])) {
                    better = !param(p.p[j]);
                    break;
                }
        if (better) {
            winner = &e;
            wp = p;
        }
    }
    if (!winner) {
        if (kind == Kind::Http && method == Method::Get)
            for (std::size_t i = 0; i < count_; i++) {
                auto &e = entries_[i];
                if (e.kind == kind && std::string_view(e.path.data(), e.size) == "/") {
                    out.result = Match::Result::Found;
                    out.id = e.id;
                    out.owner = e.owner;
                    out.generation = e.generation;
                    out.max_body = e.max_body;
                    out.streaming = e.streaming;
                    break;
                }
            }
        return out;
    }
    out.result = Match::Result::MethodNotAllowed;
    constexpr Method sorted[] = {Method::Delete, Method::Get, Method::Patch, Method::Post,
                                 Method::Put};
    for (auto m : sorted)
        for (std::size_t i = 0; i < count_; i++) {
            auto &e = entries_[i];
            if (e.kind != kind || e.method != m ||
                std::string_view(e.path.data(), e.size) !=
                    std::string_view(winner->path.data(), winner->size))
                continue;
            auto n = name(m);
            if (out.allow_size) {
                out.allow[out.allow_size++] = ',';
                out.allow[out.allow_size++] = ' ';
            }
            std::copy(n.begin(), n.end(), out.allow.begin() + out.allow_size);
            out.allow_size += n.size();
            if (m == method) {
                out.result = Match::Result::Found;
                out.id = e.id;
                out.owner = e.owner;
                out.generation = e.generation;
                out.max_body = e.max_body;
                out.streaming = e.streaming;
            }
        }
    return out;
}
} // namespace agw::routing
