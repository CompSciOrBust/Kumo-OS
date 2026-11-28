#include "../http/http.hpp"
#include "../limits.hpp"
#include "../websocket/websocket.hpp"
#include "controller.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>

namespace agw::dispatch {
namespace {
constexpr std::size_t MaxSessions = 16, MaxSlots = limits::MaxConnections, MaxStreams = 8,
                      MaxChannels = 8, MessageLimit = 16384;
static_assert(MaxRequestsPerController > 0 && MaxRequestsPerController <= MaxSlots);
static_assert(MaxClaimsPerController > 0 && MaxClaimsPerController <= MaxRequestsPerController);
struct ClaimEntry {
    Sequence sequence{};
    bool cancelled{}, stream{}, released{};
};
struct Session {
    std::uint64_t session{}, pid{}, generation{};
    std::array<ClaimEntry, MaxClaimsPerController> claims{};
};
enum class Phase {
    Empty,
    Queued,
    Claimed,
    Buffered,
    Stream,
    UpgradePending,
    UpgradeAccepted,
    WebSocket,
    Failed
};
struct SlotState {
    Phase phase{};
    Request request{};
    Reply reply{};
    std::uint64_t order{};
    int resource{-1};
    bool open_claimed{};
    int input{-1};
};
struct BlockData {
    std::array<std::byte, StreamBlockLimit> data{};
    std::size_t size{};
};
struct Stream {
    bool used{}, sealed{}, aborted{}, committed{}, borrowed{};
    Slot slot{};
    std::uint64_t owner{}, length{}, accepted{};
    bool chunked{};
    Tick producer_deadline{};
    std::array<BlockData, 2> blocks{};
    unsigned head{}, count{};
};
struct InputStream {
    bool used{}, ended{}, consumed_end{}, abandoned{};
    Slot slot{};
    std::uint64_t owner{};
    std::array<BlockData, 2> blocks{};
    unsigned head{}, count{};
};
struct Message {
    std::array<std::byte, MessageLimit> data{};
    std::size_t size{};
    std::uint8_t opcode{};
};
struct Channel {
    bool used{}, opened{}, closed{}, close_pending{}, output_borrowed{};
    Slot slot{};
    std::uint64_t owner{};
    Sequence sequence{};
    std::uint16_t close_code{};
    std::array<Message, 2> incoming{}, outgoing{};
    unsigned in_head{}, in_count{}, out_head{}, out_count{};
    std::array<std::byte, 123> reason{};
    std::size_t reason_size{};
};
std::mutex mutex;
routing::Registry registry;
std::array<Session, MaxSessions> sessions;
std::array<SlotState, MaxSlots> slots;
std::array<Stream, MaxStreams> streams;
std::array<InputStream, 8> inputs;
std::array<Channel, MaxChannels> channels;
Notify notifier{};
void *notify_context{};
Tick stream_timeout{};
bool serving{};
std::uint64_t next_generation{}, next_order{};
Session *find_session(std::uint64_t id) {
    for (auto &s : sessions)
        if (s.session == id)
            return &s;
    return nullptr;
}
Session *authenticate(std::uint64_t id, std::uint64_t pid, std::uint64_t gen) {
    auto *s = find_session(id);
    return s && s->pid == pid && s->generation == gen ? s : nullptr;
}
ClaimEntry *find_claim(Session &s, Sequence seq) {
    for (auto &c : s.claims)
        if (c.sequence == seq)
            return &c;
    return nullptr;
}
SlotState *find_slot(Sequence seq) {
    for (auto &s : slots)
        if (s.phase != Phase::Empty && s.request.sequence == seq)
            return &s;
    return nullptr;
}
Tick deadline(Tick now) {
    return now > std::numeric_limits<Tick>::max() - stream_timeout
               ? std::numeric_limits<Tick>::max()
               : now + stream_timeout;
}
void signal(Session &s) {
    if (!notifier)
        return;
    bool ready = false;
    unsigned claims = 0;
    for (auto &c : s.claims)
        claims += c.sequence != 0;
    for (auto &slot : slots)
        if (slot.phase == Phase::Queued && slot.request.route.owner == s.session &&
            (slot.request.kind == routing::Kind::WebSocket || claims < MaxClaimsPerController))
            ready = true;
    for (auto &c : channels)
        if (c.used && c.owner == s.session && (c.in_count || c.closed))
            ready = true;
    notifier(notify_context, s.session, ready);
}
void fail_slot(SlotState &s, Failure why) {
    s.phase = Phase::Failed;
    s.reply = {};
    s.reply.state = ReplyState::Failed;
    s.reply.failure = why;
}
void cancel(SlotState &s, Failure why) {
    if (auto *owner = find_session(s.request.route.owner))
        if (auto *c = find_claim(*owner, s.request.sequence))
            c->cancelled = true;
    if (s.phase == Phase::Stream && s.resource >= 0) {
        auto &st = streams[s.resource];
        st.aborted = true;
    }
    fail_slot(s, why);
}
void expire(SlotState &s, Tick now) {
    if ((s.phase == Phase::Queued || s.phase == Phase::Claimed ||
         s.phase == Phase::UpgradePending) &&
        now >= s.request.deadline)
        cancel(s, Failure::Timeout);
}
void put16(std::byte *p, std::uint16_t x) {
    p[0] = std::byte(x);
    p[1] = std::byte(x >> 8);
}
void put32(std::byte *p, std::uint32_t x) {
    for (int i = 0; i < 4; i++)
        p[i] = std::byte(x >> (i * 8));
}
void put64(std::byte *p, std::uint64_t x) {
    for (int i = 0; i < 8; i++)
        p[i] = std::byte(x >> (i * 8));
}
std::uint16_t get16(const std::byte *p) {
    return std::to_integer<unsigned>(p[0]) | (std::to_integer<unsigned>(p[1]) << 8);
}
std::uint32_t get32(const std::byte *p) {
    std::uint32_t x = 0;
    for (int i = 3; i >= 0; i--)
        x = (x << 8) | std::to_integer<unsigned>(p[i]);
    return x;
}
std::uint64_t get64(const std::byte *p) {
    std::uint64_t x = 0;
    for (int i = 7; i >= 0; i--)
        x = (x << 8) | std::to_integer<unsigned>(p[i]);
    return x;
}
std::size_t envelope_size(const Request &r) {
    std::size_t size = 0;
    for (auto h : r.headers) size += 4 + h.name.size() + h.value.size();
    return 52 + r.path.size() + r.query.size() + size + r.body.size();
}
void write_request(std::span<std::byte> out, const Request &r) {
    std::fill_n(out.data(), 52, std::byte{});
    put64(out.data(), r.sequence); put64(out.data() + 8, r.deadline);
    std::copy(r.request_id.begin(), r.request_id.end(), out.begin() + 16);
    put32(out.data() + 32, r.route.id);
    out[36] = std::byte(static_cast<unsigned>(r.method)); out[37] = std::byte(r.secure ? 2 : 1);
    out[38] = std::byte(r.route.streaming ? 1 : 0);
    put16(out.data() + 40, r.path.size()); put16(out.data() + 42, r.query.size());
    put16(out.data() + 44, r.headers.size()); put32(out.data() + 48, r.body.size());
    std::size_t pos = 52;
    auto append = [&](auto v) { if (!v.empty()) std::memcpy(out.data() + pos, v.data(), v.size()); pos += v.size(); };
    append(r.path); append(r.query);
    std::size_t size = 0;
    (void)sdk::EncodeHeaders(r.headers, out.subspan(pos), size, true);
    put16(out.data() + 46, size); pos += size; append(r.body);
}
bool response_headers(std::span<const std::byte> bytes, unsigned count, unsigned status, std::size_t body, bool streaming) {
    std::array<sdk::Header, sdk::MaxHeaders> fields{};
    if (!sdk::DecodeHeaders(bytes, count, fields)) return false;
    bool type = false, challenge = false;
    for (const auto &h : std::span(fields).first(count)) {
        auto eq = [&](std::string_view name) { return sdk::HeaderNameEquals(h.name, name); };
        if (eq("connection") || eq("keep-alive") || eq("proxy-connection") || eq("transfer-encoding") ||
            eq("content-length") || eq("te") || eq("trailer") || eq("upgrade") || eq("date") ||
            eq("x-request-id") || eq("cache-control") || eq("proxy-authenticate") ||
            (h.name.size() >= 14 && sdk::HeaderNameEquals(h.name.substr(0, 14), "sec-websocket-"))) return false;
        if (eq("content-type")) {
            if (type || !http::valid_media_type(h.value)) return false;
            type = true;
        }
        if (eq("www-authenticate") && !h.value.empty()) challenge = true;
    }
    return (!(body || streaming) || type) &&
           (!(status == 204 || status == 205 || status == 304) || (!body && !type)) &&
           (status != 401 || challenge);
}
bool status_ok(unsigned s) {
    return s >= 200 && s <= 599 && s != 206 && s != 405 && s != 407 && s != 416 &&
           s != 426;
}
} // namespace
void Initialize(Notify n, void *context, Tick timeout) {
    std::lock_guard lock(mutex);
    notifier = n;
    notify_context = context;
    stream_timeout = timeout;
    serving = false;
    registry = {};
    sessions = {};
    slots = {};
    for (auto &stream : streams)
        std::construct_at(&stream);
    for (auto &channel : channels)
        std::construct_at(&channel);
    for (auto &input : inputs)
        std::construct_at(&input);
    next_generation = next_order = 0;
}
void SetServing(bool value) {
    std::lock_guard lock(mutex);
    serving = value;
}
bool IsServing() {
    std::lock_guard lock(mutex);
    return serving;
}
routing::Registry::Match Lookup(std::string_view path, routing::Method method, routing::Kind kind) {
    std::lock_guard lock(mutex);
    return registry.match(path, method, kind);
}
Registration Register(std::uint64_t id, std::uint64_t pid, std::span<const routing::Route> routes) {
    std::lock_guard lock(mutex);
    if (!serving)
        return {Result::Unavailable, 0};
    if (!id || !pid || find_session(id))
        return {Result::AlreadyRegistered, 0};
    for (auto &s : sessions)
        if (s.pid == pid)
            return {Result::AlreadyRegistered, 0};
    Session *free = nullptr;
    for (auto &s : sessions)
        if (!s.session) {
            free = &s;
            break;
        }
    if (!free)
        return {Result::Unavailable, 0};
    if (next_generation == UINT64_MAX)
        __builtin_trap();
    auto gen = next_generation + 1;
    auto result = registry.add(id, gen, routes);
    if (result != routing::Registry::AddResult::Ok)
        return {result == routing::Registry::AddResult::Conflict ? Result::RouteConflict
                : result == routing::Registry::AddResult::Full   ? Result::Unavailable
                                                                 : Result::InvalidArgument,
                0};
    *free = {};
    free->session = id;
    free->pid = pid;
    free->generation = gen;
    next_generation = gen;
    signal(*free);
    return {Result::Ok, gen};
}
void Withdraw(std::uint64_t id) {
    std::lock_guard lock(mutex);
    auto *s = find_session(id);
    if (!s)
        return;
    registry.remove(id);
    for (auto &slot : slots)
        if (slot.phase != Phase::Empty && slot.request.route.owner == id) {
            if (slot.phase == Phase::Buffered ||
                (slot.phase == Phase::Stream && slot.resource >= 0 &&
                 streams[slot.resource].sealed))
                continue;
            if (slot.phase == Phase::WebSocket) {
                if (slot.resource >= 0) {
                    auto &c = channels[slot.resource];
                    c.close_pending = true;
                    c.close_code = 1011;
                }
            } else
                cancel(slot, Failure::Unavailable);
        }
    for (auto &c : channels)
        if (c.used && c.owner == id && c.closed)
            std::construct_at(&c);
    if (notifier)
        notifier(notify_context, id, true);
    *s = {};
}
Result Unregister(std::uint64_t id, std::uint64_t pid, std::uint64_t gen) {
    {
        std::lock_guard lock(mutex);
        if (!authenticate(id, pid, gen))
            return Result::NotRegistered;
    }
    Withdraw(id);
    return Result::Ok;
}
Admission Submit(Slot index, const Request &r) {
    std::lock_guard lock(mutex);
    if (index >= slots.size() || slots[index].phase != Phase::Empty || !r.sequence ||
        r.path.size() > 128 || r.query.size() > 512 || r.headers.size() > sdk::MaxHeaders ||
        envelope_size(r) > 52 + 128 + 512 + sdk::MaxHeaderBytes + 65536 ||
        r.body.size() > 65536 || r.response.size() < ResponseLimit)
        return Admission::Unavailable;
    std::size_t header_bytes = 0;
    for (const auto &h : r.headers) {
        if (!sdk::HeaderToken(h.name) || !sdk::HeaderValue(h.value) ||
            h.name.size() > sdk::MaxHeaderBytes || h.value.size() > sdk::MaxHeaderBytes ||
            4 + h.name.size() + h.value.size() > sdk::MaxHeaderBytes - header_bytes)
            return Admission::Unavailable;
        header_bytes += 4 + h.name.size() + h.value.size();
    }
    auto *owner = find_session(r.route.owner);
    if (!serving || !owner || owner->generation != r.route.generation)
        return Admission::Unavailable;
    std::size_t owned = 0;
    for (const auto &s : slots)
        if (s.phase != Phase::Empty && s.request.route.owner == owner->session)
            ++owned;
    if (owned >= MaxRequestsPerController)
        return Admission::Full;
    int channel = -1;
    if (r.kind == routing::Kind::WebSocket) {
        unsigned total = 0, worker = 0, own = 0;
        for (auto &c : channels)
            if (c.used) {
                total++;
                worker += c.slot / limits::ConnectionsPerWorker == index / limits::ConnectionsPerWorker;
                own += c.owner == owner->session;
            }
        if (total >= 8 || worker >= 4 || own >= 2)
            return Admission::Full;
        for (unsigned i = 0; i < channels.size(); i++)
            if (!channels[i].used) {
                channel = i;
                break;
            }
        if (channel < 0)
            return Admission::Full;
        std::construct_at(&channels[channel]);
        channels[channel].used = true;
        channels[channel].slot = index;
        channels[channel].owner = owner->session;
        channels[channel].sequence = r.sequence;
    }
    int input = -1;
    if (r.route.streaming) {
        unsigned worker = 0, own = 0;
        for (const auto &in : inputs) if (in.used) {
            worker += in.slot / limits::ConnectionsPerWorker == index / limits::ConnectionsPerWorker;
            own += in.owner == owner->session;
        }
        if (worker >= 4 || own >= 2) return Admission::Full;
        for (unsigned i = 0; i < inputs.size(); ++i) if (!inputs[i].used) { input = i; break; }
        if (input < 0) return Admission::Full;
        inputs[input] = {};
        inputs[input].used = true;
        inputs[input].slot = index;
        inputs[input].owner = owner->session;
    }
    auto &s = slots[index];
    s = {};
    s.input = input;
    s.phase = Phase::Queued;
    s.request = r;
    s.resource = channel;
    if (next_order == UINT64_MAX)
        __builtin_trap();
    s.order = ++next_order;
    signal(*owner);
    return Admission::Accepted;
}

bool CancelInput(Slot index, Sequence seq) {
    std::lock_guard lock(mutex);
    if (index < slots.size()) {
        auto &s = slots[index];
        if (s.request.sequence == seq && s.input >= 0) {
            if (s.phase == Phase::Buffered || s.phase == Phase::Stream) return false;
            if (s.phase != Phase::Empty && s.phase != Phase::Failed)
                cancel(s, Failure::Unavailable);
        }
    }
    return true;
}
InputState InputCapacity(Slot index, Sequence seq) {
    std::lock_guard lock(mutex);
    if (index >= slots.size()) return InputState::Gone;
    auto &s = slots[index];
    if (s.phase == Phase::Empty || s.phase == Phase::Failed || s.request.sequence != seq || s.input < 0)
        return InputState::Gone;
    if (inputs[s.input].abandoned) return InputState::Abandoned;
    return inputs[s.input].count == 2 ? InputState::Full : InputState::Ready;
}
bool PushInput(Slot index, Sequence seq, std::span<const std::byte> bytes, bool end, Tick now) {
    std::lock_guard lock(mutex);
    if (index >= slots.size() || bytes.size() > StreamBlockLimit) return false;
    auto &s = slots[index];
    if (s.phase == Phase::Empty || s.phase == Phase::Failed || s.request.sequence != seq || s.input < 0) return false;
    auto &in = inputs[s.input];
    if (in.ended || in.abandoned || (bytes.size() && in.count == 2)) return false;
    if (!bytes.empty()) {
        auto &block = in.blocks[(in.head + in.count) % 2];
        std::copy(bytes.begin(), bytes.end(), block.data.begin());
        block.size = bytes.size(); ++in.count;
    }
    if (end) { in.ended = true; if (s.phase == Phase::Claimed) s.request.deadline = deadline(now); }
    return true;
}
ClaimResult ReadInput(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Sequence seq,
                      Tick now, std::span<std::byte> output, bool &end) {
    std::lock_guard lock(mutex);
    end = false;
    auto *owner = authenticate(id, pid, gen);
    if (!owner) return {Result::NotRegistered, 0};
    auto *claim = find_claim(*owner, seq);
    if (!claim) return {Result::StaleRequest, 0};
    auto *s = find_slot(seq);
    if (s) expire(*s, now);
    if (claim->cancelled || !s) return {Result::StaleRequest, 0};
    if (s->input < 0 || output.empty()) return {Result::InvalidArgument, 0};
    auto &in = inputs[s->input];
    if (in.abandoned) return {Result::InvalidArgument, 0};
    if (!in.count) {
        if (!in.ended) return {Result::WouldBlock, 0};
        end = true;
        in.consumed_end = true;
        return {Result::Ok, 0};
    }
    auto &block = in.blocks[in.head];
    if (output.size() < block.size) return {Result::InvalidArgument, 0};
    std::copy_n(block.data.data(), block.size, output.data());
    auto size = block.size;
    in.head = (in.head + 1) % 2; --in.count;
    return {Result::Ok, size};
}

Result AbandonInput(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Sequence seq, Tick now) {
    std::lock_guard lock(mutex);
    auto *owner = authenticate(id, pid, gen);
    if (!owner) return Result::NotRegistered;
    auto *claim = find_claim(*owner, seq);
    if (!claim) return Result::StaleRequest;
    auto *s = find_slot(seq);
    if (s) expire(*s, now);
    if (claim->cancelled || !s) return Result::StaleRequest;
    if (s->input < 0) return Result::InvalidArgument;
    auto &in = inputs[s->input];
    if (in.consumed_end || in.abandoned) return Result::InvalidArgument;
    in.count = 0;
    in.abandoned = in.consumed_end = true;
    s->request.deadline = deadline(now);
    return Result::Ok;
}

Reply Poll(Slot index, Sequence seq, Tick now) {
    std::lock_guard lock(mutex);
    if (index >= slots.size() || slots[index].phase == Phase::Empty ||
        slots[index].request.sequence != seq)
        return {.state = ReplyState::Failed, .failure = Failure::Unavailable};
    auto &s = slots[index];
    expire(s, now);
    if (s.phase == Phase::Stream) {
        auto &st = streams[s.resource];
        if (!st.sealed && !st.aborted && now >= st.producer_deadline &&
            (st.count < 2 || (!st.chunked && st.accepted == st.length))) {
            st.aborted = true;
            cancel(s, Failure::Timeout);
        }
    }
    if (s.phase == Phase::Buffered)
        return s.reply;
    if (s.phase == Phase::Stream)
        return s.reply;
    if (s.phase == Phase::UpgradeAccepted || s.phase == Phase::WebSocket)
        return {.state = ReplyState::UpgradeAccepted};
    if (s.phase == Phase::Failed)
        return s.reply;
    return {};
}
ClaimResult Claim(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Tick now,
                  std::span<std::byte> out, bool ws, Sequence excluded_channel) {
    std::lock_guard lock(mutex);
    auto *owner = authenticate(id, pid, gen);
    if (!owner)
        return {Result::NotRegistered, 0};
    if (ws) {
        for (auto &c : channels)
            if (c.used && c.owner == id && c.sequence != excluded_channel && (c.in_count || c.closed)) {
                std::size_t n = c.in_count ? c.incoming[c.in_head].size : 0;
                if (out.size() < 16 + n)
                    return {Result::InvalidArgument, 0};
                std::fill_n(out.data(), 16, std::byte{});
                put64(out.data(), c.sequence);
                out[8] = std::byte(c.in_count ? 2 : 3);
                if (c.in_count) {
                    auto &m = c.incoming[c.in_head];
                    out[9] = std::byte(m.opcode);
                    put32(out.data() + 12, n);
                    std::copy_n(m.data.data(), n, out.data() + 16);
                    c.in_head = (c.in_head + 1) % 2;
                    c.in_count--;
                } else {
                    put16(out.data() + 10, c.close_code);
                    std::construct_at(&c);
                }
                signal(*owner);
                return {Result::Ok, 16 + n};
            }
    }
    ClaimEntry *claim = nullptr;
    if (!ws) {
        for (auto &c : owner->claims)
            if (!c.sequence) {
                claim = &c;
                break;
            }
        if (!claim)
            return {Result::WouldBlock, 0};
    }
    SlotState *selected = nullptr;
    for (auto &s : slots) {
        if (s.phase == Phase::Queued && s.request.route.owner == id) {
            expire(s, now);
            if (s.phase == Phase::Queued && (s.request.kind == routing::Kind::WebSocket) == ws &&
                (!ws || s.request.sequence != excluded_channel) &&
                (!selected || s.order < selected->order))
                selected = &s;
        }
    }
    if (!selected) {
        signal(*owner);
        return {Result::WouldBlock, 0};
    }
    auto n = envelope_size(selected->request);
    auto prefix = ws ? 16u : 0u;
    if (out.size() < prefix + n)
        return {Result::InvalidArgument, 0};
    if (ws) {
        std::fill_n(out.data(), 16, std::byte{});
        put64(out.data(), selected->request.sequence);
        out[8] = std::byte{1};
        put32(out.data() + 12, n);
        selected->phase = Phase::UpgradePending;
        selected->open_claimed = true;
    } else {
        claim->sequence = selected->request.sequence;
        selected->phase = Phase::Claimed;
        if (selected->input >= 0) selected->request.deadline = inputs[selected->input].ended ? deadline(now) : UINT64_MAX;
    }
    write_request(out.subspan(prefix), selected->request);
    signal(*owner);
    return {Result::Ok, prefix + n};
}
Result Complete(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Sequence seq, Tick now,
                std::span<const std::byte> data) {
    std::lock_guard lock(mutex);
    auto *owner = authenticate(id, pid, gen);
    if (!owner)
        return Result::NotRegistered;
    auto *claim = find_claim(*owner, seq);
    if (!claim)
        return Result::StaleRequest;
    auto *s = find_slot(seq);
    if (s)
        expire(*s, now);
    if (claim->cancelled || !s) {
        *claim = {};
        signal(*owner);
        return Result::StaleRequest;
    }
    if (claim->stream || (s->input >= 0 && !inputs[s->input].consumed_end))
        return Result::InvalidArgument;
    bool valid = data.size() >= 12;
    unsigned status = valid ? get16(data.data()) : 0;
    std::size_t count = valid ? get16(data.data() + 2) : 0;
    std::size_t hb = valid ? get16(data.data() + 4) : 0;
    std::size_t body = valid ? get32(data.data() + 8) : 0;
    valid = valid && !get16(data.data() + 6) && status_ok(status) && hb <= sdk::MaxHeaderBytes &&
            body <= ResponseLimit && data.size() == 12 + hb + body &&
            response_headers(data.subspan(12, hb), count, status, body, false);
    *claim = {};
    signal(*owner);
    if (!valid) { fail_slot(*s, Failure::InvalidResponse); return Result::InvalidArgument; }
    std::copy_n(data.data() + 12 + hb, body, s->request.response.data());
    s->reply = {};
    s->reply.state = ReplyState::Buffered; s->reply.status = status; s->reply.length = body;
    s->reply.header_count = count; s->reply.header_bytes = hb;
    std::copy_n(data.data() + 12, hb, s->reply.headers.data());
    s->phase = Phase::Buffered;
    return Result::Ok;
}
Result CheckClaim(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Sequence seq, Tick now,
                  bool &cancelled) {
    std::lock_guard lock(mutex);
    auto *s = authenticate(id, pid, gen);
    if (!s)
        return Result::NotRegistered;
    auto *c = find_claim(*s, seq);
    if (!c)
        return Result::StaleRequest;
    if (auto *slot = find_slot(seq))
        expire(*slot, now);
    cancelled = c->cancelled;
    return Result::Ok;
}
Result BeginStream(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Sequence seq, Tick now,
                   std::span<const std::byte> data) {
    std::lock_guard lock(mutex);
    auto *owner = authenticate(id, pid, gen);
    if (!owner)
        return Result::NotRegistered;
    auto *claim = find_claim(*owner, seq);
    if (!claim)
        return Result::StaleRequest;
    auto *s = find_slot(seq);
    if (s)
        expire(*s, now);
    if (claim->cancelled || !s) {
        // A stale BeginStream ends the controller's attempt, just like a
        // stale Complete; acknowledge it so the claim credit is reusable.
        *claim = {};
        signal(*owner);
        return Result::StaleRequest;
    }
    if (claim->stream || (s->input >= 0 && !inputs[s->input].consumed_end))
        return Result::InvalidArgument;
    if (!serving)
        return Result::Unavailable;
    if (data.size() < 16)
        return Result::InvalidArgument;
    auto length = get64(data.data());
    unsigned status = get16(data.data() + 8), mode = std::to_integer<unsigned>(data[10]),
             reserved = std::to_integer<unsigned>(data[11]);
    auto count = get16(data.data() + 12), hb = get16(data.data() + 14);
    if (hb > sdk::MaxHeaderBytes || data.size() != 16u + hb || !status_ok(status) ||
        status == 204 || status == 205 || status == 304 || mode > 1 || reserved ||
        (mode == 0 && !length) || (mode == 1 && length) ||
        !response_headers(data.subspan(16, hb), count, status, 0, true)) return Result::InvalidArgument;
    unsigned own = 0, worker = 0;
    int idx = -1;
    auto slot = static_cast<Slot>(s - slots.data());
    for (unsigned i = 0; i < streams.size(); i++) {
        auto &st = streams[i];
        if (st.used) {
            own += st.owner == id;
            worker += st.slot / limits::ConnectionsPerWorker == slot / limits::ConnectionsPerWorker;
        } else if (idx < 0)
            idx = i;
    }
    if (idx < 0 || own >= 2 || worker >= 4)
        return Result::WouldBlock;
    auto &st = streams[idx];
    std::construct_at(&st);
    st.used = true;
    st.owner = id;
    st.slot = slot;
    st.length = length;
    st.chunked = mode;
    st.producer_deadline = deadline(now);
    s->phase = Phase::Stream;
    s->resource = idx;
    s->reply = {};
    s->reply.state = ReplyState::Stream;
    s->reply.status = status;
    s->reply.length = length;
    s->reply.chunked = mode;
    s->reply.header_count = count; s->reply.header_bytes = hb;
    std::copy_n(data.data() + 16, hb, s->reply.headers.data());
    claim->stream = true;
    return Result::Ok;
}
Result WriteStream(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Sequence seq, Tick now,
                   std::span<const std::byte> bytes) {
    std::lock_guard lock(mutex);
    auto *owner = authenticate(id, pid, gen);
    if (!owner)
        return Result::NotRegistered;
    auto *claim = find_claim(*owner, seq);
    if (!claim)
        return Result::StaleRequest;
    auto *s = find_slot(seq);
    if (claim->cancelled || !s)
        return Result::StaleRequest;
    if (!claim->stream || s->phase != Phase::Stream)
        return Result::InvalidArgument;
    auto &st = streams[s->resource];
    if (st.sealed || st.aborted)
        return Result::StaleRequest;
    if (now >= st.producer_deadline &&
        (st.count < 2 || (!st.chunked && st.accepted == st.length))) {
        st.aborted = true;
        cancel(*s, Failure::Timeout);
        return Result::StaleRequest;
    }
    if (bytes.empty() || bytes.size() > StreamBlockLimit ||
        st.accepted > UINT64_MAX - bytes.size() ||
        (!st.chunked && bytes.size() > st.length - st.accepted))
        return Result::InvalidArgument;
    if (st.count == 2)
        return Result::WouldBlock;
    auto &b = st.blocks[(st.head + st.count) % 2];
    std::copy(bytes.begin(), bytes.end(), b.data.begin());
    b.size = bytes.size();
    st.count++;
    st.accepted += bytes.size();
    st.producer_deadline = deadline(now);
    return Result::Ok;
}
Result EndStream(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Sequence seq, Tick now,
                 bool abort) {
    std::lock_guard lock(mutex);
    auto *owner = authenticate(id, pid, gen);
    if (!owner)
        return Result::NotRegistered;
    auto *claim = find_claim(*owner, seq);
    if (!claim)
        return Result::StaleRequest;
    auto *s = find_slot(seq);
    if (!claim->stream)
        return Result::InvalidArgument;
    if (claim->released)
        return Result::StaleRequest;
    if (claim->cancelled || !s) {
        *claim = {};
        signal(*owner);
        return Result::StaleRequest;
    }
    if (s->phase != Phase::Stream)
        return Result::InvalidArgument;
    auto &st = streams[s->resource];
    if (st.sealed || st.aborted)
        return Result::StaleRequest;
    if (now >= st.producer_deadline &&
        (st.count < 2 || (!st.chunked && st.accepted == st.length))) {
        st.aborted = true;
        cancel(*s, Failure::Timeout);
        *claim = {};
        signal(*owner);
        return Result::StaleRequest;
    }
    if (abort || (!st.chunked && st.accepted != st.length)) {
        st.aborted = true;
        cancel(*s, Failure::InvalidResponse);
        claim->released = true;
        return abort ? Result::Ok : Result::InvalidArgument;
    }
    st.sealed = true;
    return Result::Ok;
}
Block ReadStreamBlock(Slot index, Sequence seq, Tick now, std::span<std::byte> out) {
    std::lock_guard lock(mutex);
    if (index >= slots.size())
        return {BlockState::Aborted, 0};
    auto &s = slots[index];
    if (s.request.sequence != seq || s.resource < 0 || s.phase != Phase::Stream)
        return {BlockState::Aborted, 0};
    auto &st = streams[s.resource];
    if (st.aborted)
        return {BlockState::Aborted, 0};
    if (!st.sealed && now >= st.producer_deadline &&
        (st.count < 2 || (!st.chunked && st.accepted == st.length))) {
        st.aborted = true;
        cancel(s, Failure::Timeout);
        return {BlockState::Aborted, 0};
    }
    if (st.count) {
        auto &b = st.blocks[st.head];
        if (!st.chunked && !st.sealed && st.accepted == st.length && st.count == 1)
            return {BlockState::Wait, 0};
        if (out.size() < b.size)
            return {BlockState::Aborted, 0};
        std::copy_n(b.data.data(), b.size, out.data());
        st.borrowed = true;
        return {BlockState::Data, b.size};
    }
    return {st.sealed ? BlockState::End : BlockState::Wait, 0};
}
void ConsumeStreamBlock(Slot index, Sequence seq, Tick now) {
    std::lock_guard lock(mutex);
    if (index >= slots.size())
        return;
    auto &s = slots[index];
    if (s.request.sequence != seq || s.phase != Phase::Stream || s.resource < 0)
        return;
    auto &st = streams[s.resource];
    if (st.borrowed && st.count) {
        bool was_full = st.count == 2;
        st.borrowed = false;
        st.head = (st.head + 1) % 2;
        st.count--;
        if (was_full && !st.sealed)
            st.producer_deadline = deadline(now);
    }
}
bool CommitStreamHeaders(Slot index, Sequence seq, Tick now) {
    std::lock_guard lock(mutex);
    if (index >= slots.size())
        return false;
    auto &s = slots[index];
    if (s.request.sequence != seq || s.phase != Phase::Stream || s.resource < 0)
        return false;
    auto &st = streams[s.resource];
    if (st.aborted || (!st.sealed && now >= st.producer_deadline &&
                       (st.count < 2 || (!st.chunked && st.accepted == st.length)))) {
        cancel(s, Failure::Timeout);
        return false;
    }
    st.committed = true;
    return true;
}
Result ResolveWebSocket(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Sequence seq,
                        Tick now, bool accept) {
    std::lock_guard lock(mutex);
    if (!authenticate(id, pid, gen))
        return Result::NotRegistered;
    auto *s = find_slot(seq);
    if (!s || s->request.route.owner != id)
        return Result::StaleRequest;
    expire(*s, now);
    if (s->phase != Phase::UpgradePending)
        return Result::StaleRequest;
    if (!accept) {
        fail_slot(*s, Failure::Rejected);
        return Result::Ok;
    }
    s->phase = Phase::UpgradeAccepted;
    return Result::Ok;
}
bool OpenWebSocket(Slot index, Sequence seq) {
    std::lock_guard lock(mutex);
    if (index >= slots.size())
        return false;
    auto &s = slots[index];
    if (s.request.sequence != seq || s.phase != Phase::UpgradeAccepted || s.resource < 0)
        return false;
    s.phase = Phase::WebSocket;
    channels[s.resource].opened = true;
    return true;
}
Incoming PushWebSocket(Slot index, Sequence seq, std::uint8_t opcode,
                       std::span<const std::byte> bytes) {
    std::lock_guard lock(mutex);
    if (index >= slots.size())
        return Incoming::Closed;
    auto &s = slots[index];
    if (s.request.sequence != seq || s.phase != Phase::WebSocket || s.resource < 0)
        return Incoming::Closed;
    auto &c = channels[s.resource];
    if (c.close_pending || c.closed)
        return Incoming::Closed;
    if (c.in_count == 2 || bytes.size() > MessageLimit)
        return Incoming::Full;
    auto &m = c.incoming[(c.in_head + c.in_count) % 2];
    m.size = bytes.size();
    m.opcode = opcode;
    std::copy(bytes.begin(), bytes.end(), m.data.begin());
    c.in_count++;
    if (auto *owner = find_session(c.owner))
        signal(*owner);
    return Incoming::Accepted;
}
Result SendWebSocket(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Sequence seq,
                     std::uint8_t opcode, std::span<const std::byte> bytes) {
    std::lock_guard lock(mutex);
    if (!authenticate(id, pid, gen))
        return Result::NotRegistered;
    auto *s = find_slot(seq);
    if (!s || s->request.route.owner != id || s->resource < 0)
        return Result::StaleRequest;
    if (s->phase == Phase::UpgradeAccepted)
        return Result::WouldBlock;
    if (s->phase != Phase::WebSocket)
        return Result::StaleRequest;
    auto &c = channels[s->resource];
    if (c.close_pending)
        return Result::StaleRequest;
    if ((opcode != 1 && opcode != 2) || bytes.size() > MessageLimit ||
        (opcode == 1 && !websocket::ValidUtf8(bytes)))
        return Result::InvalidArgument;
    if (c.out_count == 2)
        return Result::WouldBlock;
    auto &m = c.outgoing[(c.out_head + c.out_count) % 2];
    m.size = bytes.size();
    m.opcode = opcode;
    std::copy(bytes.begin(), bytes.end(), m.data.begin());
    c.out_count++;
    return Result::Ok;
}
Result CloseWebSocket(std::uint64_t id, std::uint64_t pid, std::uint64_t gen, Sequence seq,
                      std::uint16_t code, std::span<const std::byte> reason) {
    std::lock_guard lock(mutex);
    auto *owner = authenticate(id, pid, gen);
    if (!owner)
        return Result::NotRegistered;
    auto *s = find_slot(seq);
    if (!s || s->request.route.owner != id || s->phase != Phase::WebSocket)
        return Result::StaleRequest;
    if (!(code == 1000 || code == 1001 || code == 1008 || code == 1011 ||
          (code >= 4000 && code <= 4999)) ||
        reason.size() > 123 || !websocket::ValidUtf8(reason))
        return Result::InvalidArgument;
    auto &c = channels[s->resource];
    if (c.close_pending)
        return Result::StaleRequest;
    c.close_pending = true;
    c.close_code = code;
    // Once closing begins, no later inbound message may be delivered after a
    // claimed message was lost or the controller requested closure.
    c.in_count = 0;
    c.reason_size = reason.size();
    std::copy(reason.begin(), reason.end(), c.reason.begin());
    signal(*owner);
    return Result::Ok;
}
WebSocketOutput ReadWebSocket(Slot index, Sequence seq, std::span<std::byte> out) {
    std::lock_guard lock(mutex);
    if (index >= slots.size())
        return {};
    auto &s = slots[index];
    if (s.request.sequence != seq || s.phase != Phase::WebSocket || s.resource < 0)
        return {};
    auto &c = channels[s.resource];
    if (c.close_pending && !c.output_borrowed) {
        if (out.size() < c.reason_size)
            return {};
        std::copy_n(c.reason.data(), c.reason_size, out.data());
        return {WebSocketOutput::State::Close, 0, c.close_code, c.reason_size};
    }
    if (!c.out_count)
        return {};
    auto &m = c.outgoing[c.out_head];
    if (out.size() < m.size)
        return {};
    std::copy_n(m.data.data(), m.size, out.data());
    c.output_borrowed = true;
    return {WebSocketOutput::State::Message, m.opcode, 0, m.size};
}
void ConsumeWebSocket(Slot index, Sequence seq) {
    std::lock_guard lock(mutex);
    if (index >= slots.size())
        return;
    auto &s = slots[index];
    if (s.request.sequence != seq || s.phase != Phase::WebSocket || s.resource < 0)
        return;
    auto &c = channels[s.resource];
    if (c.output_borrowed && c.out_count) {
        c.output_borrowed = false;
        c.out_head = (c.out_head + 1) % 2;
        c.out_count--;
    }
}
void Detach(Slot index, Sequence seq, std::uint16_t ws_result) {
    std::lock_guard lock(mutex);
    if (index >= slots.size())
        return;
    auto &s = slots[index];
    if (s.phase == Phase::Empty || s.request.sequence != seq)
        return;
    auto *owner = find_session(s.request.route.owner);
    if (owner)
        if (auto *claim = find_claim(*owner, seq)) {
            if (claim->released ||
                (s.phase == Phase::Stream && s.resource >= 0 && streams[s.resource].sealed))
                *claim = {};
            else
                claim->cancelled = true;
        }
    if (s.input >= 0) inputs[s.input] = {};
    if (s.resource >= 0) {
        if (s.request.kind == routing::Kind::WebSocket) {
            auto &c = channels[s.resource];
            if (s.open_claimed && owner) {
                c.in_count = 0;
                c.closed = true;
                c.close_code = ws_result;
            } else
                std::construct_at(&c);
        } else
            std::construct_at(&streams[s.resource]);
    }
    s = {};
    if (owner)
        signal(*owner);
}
} // namespace agw::dispatch
