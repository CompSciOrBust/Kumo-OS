#pragma once
#include "locked_client.hpp"
#include "routes.hpp"
#include <array>
#include <atomic>
#include <charconv>
#include <cerrno>
#include <cstdlib>
#include <cmath>
#include <concepts>
#include <limits>
#include <string_view>
#include <utility>

namespace agw::sdk {
inline std::span<const std::byte> Bytes(std::string_view text) {
  return std::as_bytes(std::span(text));
}

// Views refer to the worker's input buffer and remain valid only during the
// handler. Parameter() uses the registered route template, and
// IntegerParameter() requires the entire segment to be a base-10 integer
// representable by the destination type.
class HttpContext {
public:
  Request request{};
  std::string_view Parameter(std::string_view name) const {
    auto pattern = route_path_;
    auto path = request.path;
    while (!pattern.empty() && !path.empty()) {
      auto pn = pattern.find('/', 1), vn = path.find('/', 1);
      auto p = pattern.substr(1, pn == pattern.npos ? pn : pn - 1);
      auto v = path.substr(1, vn == path.npos ? vn : vn - 1);
      if (p.size() >= 2 && p.front() == '{' && p.back() == '}' &&
          p.substr(1, p.size() - 2) == name)
        return v;
      if (pn == pattern.npos || vn == path.npos)
        break;
      pattern.remove_prefix(pn);
      path.remove_prefix(vn);
    }
    return {};
  }
  template <class Integer>
  bool IntegerParameter(std::string_view name, Integer &value) const {
    auto text = Parameter(name);
    if (text.empty())
      return false;
    Integer parsed{};
    auto result =
        std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size())
      return false;
    value = parsed;
    return true;
  }
  // Decimal parsing uses the process's numeric locale, as does strtold.
  template <std::floating_point Float>
  bool FloatParameter(std::string_view name, Float &value) const {
    auto text = Parameter(name);
    if (text.empty() || text.size() > 64) return false;
    std::size_t i = 0;
    if (text[i] == '-') ++i;
    bool digits = false;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') { digits = true; ++i; }
    if (i < text.size() && text[i] == '.') {
      ++i;
      while (i < text.size() && text[i] >= '0' && text[i] <= '9') { digits = true; ++i; }
    }
    if (!digits) return false;
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
      ++i;
      if (i < text.size() && text[i] == '-') ++i;
      auto first = i;
      while (i < text.size() && text[i] >= '0' && text[i] <= '9') ++i;
      if (i == first) return false;
    }
    if (i != text.size()) return false;
    std::array<char, 65> buffer{};
    for (std::size_t j = 0; j < text.size(); ++j) buffer[j] = text[j];
    const int saved_errno = errno;
    errno = 0;
    char *end = nullptr;
    const long double parsed = std::strtold(buffer.data(), &end);
    const int parse_errno = errno;
    errno = saved_errno;
    if (parse_errno == ERANGE || end != buffer.data() + text.size() || !std::isfinite(parsed)) return false;
    const auto maximum = static_cast<long double>(std::numeric_limits<Float>::max());
    if (parsed > maximum || parsed < -maximum) return false;
    const auto converted = static_cast<Float>(parsed);
    if (!std::isfinite(converted) || (parsed != 0 && converted == 0)) return false;
    value = converted;
    return true;
  }
  // Accept lowercase true/false and 1/0; leave the output unchanged otherwise.
  bool BoolParameter(std::string_view name, bool &value) const {
    auto text = Parameter(name);
    if (text == "true" || text == "1") { value = true; return true; }
    if (text == "false" || text == "0") { value = false; return true; }
    return false;
  }
  Result Send(std::uint16_t status, std::string_view type,
              std::span<const std::byte> body) {
    if (finished_ || streaming_)
      return InvalidArgument;
    auto rc = client_->Call([&](Client &c) {
      return c.Generation()
                 ? c.Complete(request.sequence, status, type, body, scratch_)
                 : Unavailable;
    });
    if (R_SUCCEEDED(rc) || rc == StaleRequest)
      finished_ = true;
    return rc;
  }
  Result Send(std::uint16_t status, std::span<const Header> headers, std::span<const std::byte> body) {
    if (finished_ || streaming_) return InvalidArgument;
    auto rc = client_->Call([&](Client &c) { return c.Generation() ? c.Complete(request.sequence, status, headers, body, scratch_) : Unavailable; });
    if (R_SUCCEEDED(rc) || rc == StaleRequest) finished_ = true;
    return rc;
  }
  Result Send(std::uint16_t status, std::span<const Header> headers, std::string_view body) {
    return Send(status, headers, Bytes(body));
  }
  Result Send(std::uint16_t status, std::string_view type,
              std::string_view body) {
    return Send(status, type, Bytes(body));
  }
  Result Json(std::uint16_t status, std::string_view body) {
    return Send(status, "application/json", body);
  }
  // A cooperative shutdown request is visible even after the session closes.
  bool StopRequested() const { return stop_requested_ && stop_requested_->load(std::memory_order_acquire); }
  // ReadBody returns WouldBlock while no chunk is available; callers may retry.
  Result ReadBody(std::span<std::byte> buffer, std::size_t &size, bool &end) {
    if (!request.streaming_body || finished_) return InvalidArgument;
    auto rc = client_->Call([&](Client &c) {
      return c.Generation() ? c.ReadBody(request.sequence, buffer, size, end) : Unavailable;
    });
    if (R_SUCCEEDED(rc) && end) input_done_ = true;
    return rc;
  }
  Result AbandonBody() {
    if (!request.streaming_body || finished_) return InvalidArgument;
    auto rc = client_->Call([&](Client &c) {
      return c.Generation() ? c.AbandonBody(request.sequence) : Unavailable;
    });
    if (R_SUCCEEDED(rc)) input_done_ = true;
    return rc;
  }
  Result Cancelled(bool &cancelled) {
    if (StopRequested()) { cancelled = true; return 0; }
    return client_->Call([&](Client &c) {
      return c.Generation() ? c.CheckClaim(request.sequence, cancelled)
                            : Unavailable;
    });
  }
  Result BeginStream(std::uint16_t status, std::string_view type,
                     std::uint64_t length, bool chunked = false,
                     std::string_view filename = {}) {
    if (finished_ || streaming_)
      return InvalidArgument;
    auto rc = client_->Call([&](Client &c) {
      return c.Generation() ? c.BeginStream(request.sequence, status, type,
                                            length, chunked, filename)
                            : Unavailable;
    });
    if (R_SUCCEEDED(rc))
      streaming_ = true;
    if (rc == StaleRequest)
      finished_ = true;
    return rc;
  }
  Result BeginStream(std::uint16_t status, std::span<const Header> headers, std::uint64_t length, bool chunked = false) {
    if (finished_ || streaming_) return InvalidArgument;
    auto rc = client_->Call([&](Client &c) { return c.Generation() ? c.BeginStream(request.sequence, status, headers, length, chunked) : Unavailable; });
    if (R_SUCCEEDED(rc)) streaming_ = true;
    if (rc == StaleRequest) finished_ = true;
    return rc;
  }
  // WouldBlock is returned to the producer; it controls retry and cancellation.
  Result WriteStream(std::span<const std::byte> block) {
    if (!streaming_)
      return InvalidArgument;
    return client_->Call([&](Client &c) {
      return c.Generation() ? c.WriteStream(request.sequence, block)
                            : Unavailable;
    });
  }
  Result EndStream(bool abort = false) {
    if (!streaming_)
      return InvalidArgument;
    auto rc = client_->Call([&](Client &c) {
      return c.Generation() ? c.EndStream(request.sequence, abort)
                            : Unavailable;
    });
    if (R_SUCCEEDED(rc) || rc == StaleRequest) {
      streaming_ = false;
      finished_ = true;
    }
    return rc;
  }

private:
  template <class Registry, std::size_t Workers> friend class Runtime;
  LockedClient *client_{};
  const std::atomic<bool> *stop_requested_{};
  std::span<std::byte> scratch_{};
  std::string_view route_path_{};
  bool finished_{}, streaming_{}, input_done_{};
};

class WebSocketContext {
public:
  WebSocketEvent event{};
  bool StopRequested() const { return stop_requested_ && stop_requested_->load(std::memory_order_acquire); }
  Result DecodeOpen(Request &request) const {
    return Client::DecodeRequest(event.payload, request);
  }
  Result Accept() { return Resolve(true); }
  Result Reject() { return Resolve(false); }
  Result SendText(std::string_view text) { return Send(WebSocketOpcode::Text, Bytes(text)); }
  Result SendBinary(std::span<const std::byte> bytes) { return Send(WebSocketOpcode::Binary, bytes); }
  Result Send(WebSocketOpcode opcode, std::span<const std::byte> bytes) {
    return client_->Call([&](Client &c) {
      return c.Generation() ? c.SendWebSocket(event.channel, opcode, bytes)
                            : Unavailable;
    });
  }
  Result Send(WebSocketOpcode opcode, std::string_view text) {
    return Send(opcode, Bytes(text));
  }
  Result Close(std::uint16_t code, std::string_view reason = {}) {
    return client_->Call([&](Client &c) {
      return c.Generation() ? c.CloseWebSocket(event.channel, code, reason)
                            : Unavailable;
    });
  }

private:
  Result Resolve(bool accept) {
    if (event.event != WebSocketEventType::Open || resolved_)
      return InvalidArgument;
    auto rc = client_->Call([&](Client &c) {
      return c.Generation() ? c.ResolveWebSocket(event.channel, accept)
                            : Unavailable;
    });
    if (R_SUCCEEDED(rc) || rc == StaleRequest)
      resolved_ = true;
    return rc;
  }
  template <class Registry, std::size_t Workers> friend class Runtime;
  LockedClient *client_{};
  const std::atomic<bool> *stop_requested_{};
  bool resolved_{};
};

// CurrentStartupStage() describes the operation currently attempted. The last
// diagnostic is a separate, coherent snapshot of the latest completed failure
// or successful registration; a blocked service open may not produce an error.
enum class StartupStage : std::uint8_t { NotStarted, Connect, CheckProtocol, RegisterRoutes, Finished };
enum class StartupError : std::uint8_t {
  None, ServiceOpenFailed, ProtocolQueryFailed, ProtocolMismatch, InvalidRoutes,
  RouteConflict, PermissionDenied, GatewayUnavailable, AlreadyRegistered, Unknown
};
struct StartupDiagnostic {
  StartupStage stage{StartupStage::NotStarted};
  StartupError error{StartupError::None};
  Result result{}; // Original Result, or 0 when a successful query reveals a mismatch.
  std::uint16_t protocol_major{}, protocol_minor{};
  std::uint64_t attempt{}; // One-based attempt; 0 before the first attempt.
};

// Counters are cumulative for the lifetime of one runtime, including reconnects.
// A snapshot reads each field independently and is not a transactional view.
struct RuntimeStats {
  std::uint64_t http_thread_create_failures{}, http_thread_start_failures{};
  std::uint64_t websocket_thread_create_failures{}, websocket_thread_start_failures{};
  std::uint64_t websocket_pending_closed_dropped_on_disconnect{};
  std::uint64_t websocket_pending_closed_dropped_on_shutdown{};
  std::uint64_t http_all_workers_busy_polls{};
  std::uint32_t http_handlers_running{}, http_handlers_peak{};
  std::uint32_t websocket_handlers_running{}, websocket_handlers_peak{};
};

// The runtime and registry must outlive Run(). Put the runtime in static
// storage: each HTTP worker reserves 211 KiB plus a 32 KiB thread stack.
template <class Registry, std::size_t Workers = 4> class Runtime {
  static_assert(Workers > 0 && Workers <= MaxClaimsPerController);
  struct HttpJob {
    Thread thread{};
    std::atomic<bool> finished{};
    bool active{};
    Runtime *runtime{};
    HttpContext context{};
    std::array<std::byte, 74 * 1024> input{};
    std::array<std::byte, 137 * 1024> scratch{};
  };
  struct WsJob {
    Thread thread{};
    std::atomic<bool> finished{};
    bool active{}, pending_closed{};
    std::uint64_t retry_started{};
    Runtime *runtime{};
    WebSocketContext context{};
    std::array<std::byte, 17 * 1024> input{};
  };

public:
  using WebSocketHandler = void (*)(WebSocketContext &);
  static constexpr std::size_t WorkerCount = Workers;
  static constexpr std::size_t WebSocketWorkerCount = 2;
  static constexpr std::size_t WorkerStackBytes = 0x8000;
  // The runtime object excludes the registry, thread stacks and platform overhead.
  static constexpr std::size_t ObjectBytes() { return sizeof(Runtime); }
  static constexpr std::size_t MaxThreadStackBytes = (Workers + WebSocketWorkerCount) * WorkerStackBytes;
  explicit Runtime(const Registry &routes, WebSocketHandler websocket = nullptr)
      : routes_(routes), websocket_(websocket) {}
  Runtime(const Runtime &) = delete;
  Runtime &operator=(const Runtime &) = delete;
  // Thread-safe, nonblocking, idempotent, and permanent for this Runtime.
  // Run() withdraws its session and joins handlers before returning 0. This
  // is cooperative: handlers must observe StopRequested() and return.
  void RequestStop() { stop_requested_.store(true, std::memory_order_release); }
  bool StopRequested() const { return stop_requested_.load(std::memory_order_acquire); }
  StartupStage CurrentStartupStage() const { return startup_stage_.load(std::memory_order_acquire); }
  StartupDiagnostic LastStartupError() const {
    mutexLock(&startup_mutex_);
    const auto snapshot = startup_diagnostic_;
    mutexUnlock(&startup_mutex_);
    return snapshot;
  }
  RuntimeStats Stats() const {
    return {http_create_failures_.load(std::memory_order_relaxed),
            http_start_failures_.load(std::memory_order_relaxed),
            ws_create_failures_.load(std::memory_order_relaxed),
            ws_start_failures_.load(std::memory_order_relaxed),
            ws_pending_dropped_.load(std::memory_order_relaxed),
            ws_pending_shutdown_dropped_.load(std::memory_order_relaxed),
            busy_polls_.load(std::memory_order_relaxed),
            http_running_.load(std::memory_order_relaxed),
            http_peak_.load(std::memory_order_relaxed),
            ws_running_.load(std::memory_order_relaxed),
            ws_peak_.load(std::memory_order_relaxed)};
  }
  // Returns 0 after RequestStop(), or an error for a permanent setup failure.
  // Reconnects after connection/transport loss. Call after SM initialization.
  // Only one caller may run this Runtime, and its owner must wait for Run()
  // to return before destroying it. A stopped Runtime cannot be restarted.
  Result Run() {
    for (;;) {
      if (StopRequested()) return 0;
      if (startup_attempt_ != UINT64_MAX) ++startup_attempt_;
      startup_stage_.store(StartupStage::Connect, std::memory_order_release);
      auto rc = client_.Call([](Client &c) { return c.Connect(); });
      if (R_FAILED(rc)) {
        // SM module 21, description 8 is the service ACL rejection.
        const auto error = rc == MAKERESULT(21, 8) ? StartupError::PermissionDenied
                                                    : StartupError::ServiceOpenFailed;
        PublishStartup({StartupStage::Connect, error, rc, 0, 0, startup_attempt_});
        if (StopRequested()) return 0;
        if (error == StartupError::PermissionDenied) return rc;
        svcSleepThread(100'000'000);
        continue;
      }
      if (StopRequested()) {
        client_.Call([](Client &c) { c.Close(); return 0; });
        return 0;
      }
      startup_stage_.store(StartupStage::CheckProtocol, std::memory_order_release);
      std::uint16_t major = 0, minor = 0;
      rc = client_.Call([&](Client &c) { return c.GetProtocol(major, minor); });
      if (R_FAILED(rc)) {
        PublishStartup({StartupStage::CheckProtocol, StartupError::ProtocolQueryFailed,
                        rc, 0, 0, startup_attempt_});
        client_.Call([](Client &c) {
          c.Close();
          return 0;
        });
        svcSleepThread(100'000'000);
        continue;
      }
      if (StopRequested()) {
        client_.Call([](Client &c) { c.Close(); return 0; });
        return 0;
      }
      if (major != 1 || minor != 0) {
        PublishStartup({StartupStage::CheckProtocol, StartupError::ProtocolMismatch,
                        0, major, minor, startup_attempt_});
        client_.Call([](Client &c) {
          c.Close();
          return 0;
        });
        return InvalidArgument;
      }
      startup_stage_.store(StartupStage::RegisterRoutes, std::memory_order_release);
      rc =
          client_.Call([&](Client &c) { return c.Register(routes_.Routes()); });
      if (R_FAILED(rc)) {
        auto error = StartupError::Unknown;
        if (rc == InvalidArgument) error = StartupError::InvalidRoutes;
        else if (rc == RouteConflict) error = StartupError::RouteConflict;
        else if (rc == PermissionDenied) error = StartupError::PermissionDenied;
        else if (rc == Unavailable) error = StartupError::GatewayUnavailable;
        else if (rc == AlreadyRegistered) error = StartupError::AlreadyRegistered;
        else if (rc == UnsupportedVersion) error = StartupError::ProtocolMismatch;
        PublishStartup({StartupStage::RegisterRoutes, error, rc, major, minor, startup_attempt_});
        client_.Call([](Client &c) {
          c.Close();
          return 0;
        });
        if (StopRequested()) return 0;
        if (rc == Unavailable || R_MODULE(rc) != 490) {
          svcSleepThread(100'000'000);
          continue;
        }
        return rc;
      }
      PublishStartup({StartupStage::Finished, StartupError::None, 0, major, minor, startup_attempt_});
      startup_stage_.store(StartupStage::Finished, std::memory_order_release);
      Serve();
      client_.Call([](Client &c) {
        c.Close();
        return 0;
      });
      for (auto &job : jobs_)
        Join(job);
      for (auto &job : ws_) {
        Join(job);
        // A claimed event belongs to the old session. Do not deliver it with
        // a new generation or allow it to block reconnection indefinitely.
        if (job.pending_closed) {
          job.pending_closed = false;
          (StopRequested() ? ws_pending_shutdown_dropped_ : ws_pending_dropped_)
              .fetch_add(1, std::memory_order_relaxed);
        }
      }
      if (StopRequested()) return 0;
      svcSleepThread(100'000'000);
    }
  }

private:
  void PublishStartup(const StartupDiagnostic &diagnostic) {
    mutexLock(&startup_mutex_);
    startup_diagnostic_ = diagnostic;
    mutexUnlock(&startup_mutex_);
  }
  template <class Job> static void Join(Job &job) {
    if (job.active) {
      threadWaitForExit(&job.thread);
      threadClose(&job.thread);
      job.active = false;
    }
  }
  template <class Job> static void Reap(Job &job) {
    if (job.active && job.finished.load(std::memory_order_acquire))
      Join(job);
  }
  template <class Job> static bool Start(Job &job, ThreadFunc fn,
                                          std::atomic<std::uint64_t> &create_failures,
                                          std::atomic<std::uint64_t> &start_failures) {
    job.finished.store(false, std::memory_order_relaxed);
    if (R_FAILED(threadCreate(&job.thread, fn, &job, nullptr, WorkerStackBytes, 45, -2))) {
      create_failures.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    if (R_FAILED(threadStart(&job.thread))) {
      start_failures.fetch_add(1, std::memory_order_relaxed);
      threadClose(&job.thread);
      return false;
    }
    job.active = true;
    return true;
  }
  static void Enter(std::atomic<std::uint32_t> &running,
                    std::atomic<std::uint32_t> &peak) {
    const auto current = running.fetch_add(1, std::memory_order_relaxed) + 1;
    auto previous = peak.load(std::memory_order_relaxed);
    while (previous < current &&
           !peak.compare_exchange_weak(previous, current, std::memory_order_relaxed)) {}
  }
  static void HandleHttp(void *arg) {
    auto &job = *static_cast<HttpJob *>(arg);
    Enter(job.runtime->http_running_, job.runtime->http_peak_);
    auto &ctx = job.context;
    const bool found = job.runtime->routes_.Dispatch(ctx.request.route_id, ctx);
    if (!found && !ctx.finished_) {
      if (ctx.request.streaming_body && !ctx.input_done_) ctx.AbandonBody();
      ctx.Send(500, "text/plain", "unknown route");
    }
    if (ctx.streaming_)
      ctx.EndStream(true);
    if (!ctx.finished_ && !ctx.streaming_) {
      if (ctx.request.streaming_body && !ctx.input_done_) ctx.AbandonBody();
      ctx.Send(500, "text/plain", "handler did not respond");
    }
    job.runtime->http_running_.fetch_sub(1, std::memory_order_relaxed);
    job.finished.store(true, std::memory_order_release);
  }
  static void HandleWs(void *arg) {
    auto &job = *static_cast<WsJob *>(arg);
    Enter(job.runtime->ws_running_, job.runtime->ws_peak_);
    if (job.runtime->websocket_)
      job.runtime->websocket_(job.context);
    if (job.context.event.event == WebSocketEventType::Open && !job.context.resolved_)
      job.context.Reject();
    job.runtime->ws_running_.fetch_sub(1, std::memory_order_relaxed);
    job.finished.store(true, std::memory_order_release);
  }
  void Serve() {
    auto last_health_check = armGetSystemTick();
    for (;;) {
      if (StopRequested()) break;
      for (auto &job : jobs_)
        Reap(job);
      for (auto &job : ws_)
        Reap(job);
      bool all_busy = true;
      for (const auto &job : jobs_)
        all_busy &= job.active;
      if (all_busy)
        busy_polls_.fetch_add(1, std::memory_order_relaxed);
      bool did_work = false;
      Result rc = WouldBlock;
      for (auto &job : jobs_) {
        if (StopRequested()) break;
        if (job.active)
          continue;
        auto &ctx = job.context;
        ctx.client_ = &client_;
        ctx.stop_requested_ = &stop_requested_;
        ctx.scratch_ = job.scratch;
        ctx.finished_ = false;
        ctx.streaming_ = false;
        ctx.input_done_ = false;
        ctx.route_path_ = {};
        rc = client_.Call(
            [&](Client &c) { return c.Claim(job.input, ctx.request); });
        if (R_FAILED(rc) || StopRequested())
          break;
        did_work = true;
        for (const auto &route : routes_.Routes())
          if (route.id == ctx.request.route_id) {
            ctx.route_path_ = route.path;
            break;
          }
        job.runtime = this;
        if (!Start(job, HandleHttp, http_create_failures_, http_start_failures_)) {
          if (ctx.request.streaming_body) ctx.AbandonBody();
          ctx.Send(500, "text/plain", "handler unavailable");
        }
      }
      if (StopRequested() || (R_FAILED(rc) && rc != WouldBlock))
        break;
      // A claimed Closed event stays in its job buffer until a worker can
      // deliver it. Stop claiming WebSocket work while it is pending: there
      // is room for only one deferred event and the protocol excludes only
      // one channel. HTTP work continues as normal.
      bool closed_pending = false;
      for (auto &ws : ws_) {
        if (StopRequested()) break;
        if (!ws.pending_closed) continue;
        closed_pending = true;
        if (armGetSystemTick() - ws.retry_started >= armNsToTicks(10'000'000)) {
          if (Start(ws, HandleWs, ws_create_failures_, ws_start_failures_)) {
            ws.pending_closed = false;
            did_work = true;
          } else {
            ws.retry_started = armGetSystemTick();
          }
        }
      }
      for (auto &ws : ws_) {
        if (StopRequested() || closed_pending) break;
        if (ws.active) continue;
        std::uint64_t excluded = 0;
        for (const auto &other : ws_)
          if (other.active) excluded = other.context.event.channel;
        ws.context.client_ = &client_;
        ws.context.stop_requested_ = &stop_requested_;
        ws.context.resolved_ = false;
        rc = client_.Call([&](Client &c) {
          return c.ClaimWebSocket(ws.input, ws.context.event, excluded);
        });
        if (R_SUCCEEDED(rc)) {
          if (StopRequested()) {
            // The old session is about to be withdrawn. Account for a
            // consumed Closed event that can no longer be delivered.
            if (websocket_ && ws.context.event.event == WebSocketEventType::Closed)
              ws_pending_shutdown_dropped_.fetch_add(1, std::memory_order_relaxed);
            break;
          }
          if (!ws.context.event.channel || ws.context.event.channel == excluded) {
            rc = InvalidArgument;
            break;
          }
          did_work = true;
          ws.runtime = this;
          if (!Start(ws, HandleWs, ws_create_failures_, ws_start_failures_)) {
            // The event has already been consumed. Reject an opening channel
            // or close a channel whose message could not be delivered.
            const auto event = ws.context.event.event;
            if (event == WebSocketEventType::Open)
              rc = ws.context.Reject();
            else if (event == WebSocketEventType::Message)
              rc = ws.context.Close(1011);
            else if (event == WebSocketEventType::Closed) {
              if (websocket_) {
                ws.pending_closed = true;
                ws.retry_started = armGetSystemTick();
                closed_pending = true;
              }
              rc = 0;
            } else {
              rc = InvalidArgument;
              break;
            }
            // A stale channel is already gone. Any other failure withdraws the
            // session so an undeliverable message cannot leave it open.
            if (R_FAILED(rc) && rc != StaleRequest)
              break;
            rc = 0;
          }
        } else {
          break;
        }
      }
      if (StopRequested() || (R_FAILED(rc) && rc != WouldBlock))
        break;
      if (!did_work) {
        bool active = false;
        for (const auto &job : ws_)
          active |= job.active;
        for (const auto &job : jobs_)
          active |= job.active;
        if (active || closed_pending)
          svcSleepThread(10'000'000);
        else {
          rc = client_.Call([](Client &c) { return c.Wait(100'000'000); });
          if (R_FAILED(rc) &&
              R_VALUE(rc) != MAKERESULT(Module_Kernel, KernelError_TimedOut))
            break;
          if (R_FAILED(rc) && !StopRequested() &&
              armGetSystemTick() - last_health_check >= armNsToTicks(1'000'000'000)) {
            std::uint16_t major = 0, minor = 0;
            rc = client_.Call(
                [&](Client &c) { return c.GetProtocol(major, minor); });
            if (R_FAILED(rc) || major != 1 || minor != 0)
              break;
            last_health_check = armGetSystemTick();
          }
        }
      }
    }
  }
  const Registry &routes_;
  WebSocketHandler websocket_;
  LockedClient client_{};
  mutable Mutex startup_mutex_{};
  StartupDiagnostic startup_diagnostic_{};
  std::atomic<StartupStage> startup_stage_{StartupStage::NotStarted};
  std::uint64_t startup_attempt_{}; // Owned by the Run() thread.
  std::atomic<bool> stop_requested_{};
  std::atomic<std::uint64_t> http_create_failures_{}, http_start_failures_{};
  std::atomic<std::uint64_t> ws_create_failures_{}, ws_start_failures_{}, ws_pending_dropped_{}, ws_pending_shutdown_dropped_{}, busy_polls_{};
  std::atomic<std::uint32_t> http_running_{}, http_peak_{}, ws_running_{}, ws_peak_{};
  std::array<HttpJob, Workers> jobs_{};
  std::array<WsJob, WebSocketWorkerCount> ws_{};
};
template <std::size_t Workers = 4, class Registry>
auto MakeRuntime(const Registry &routes,
                 void (*websocket)(WebSocketContext &) = nullptr) {
  return Runtime<Registry, Workers>(routes, websocket);
}
} // namespace agw::sdk
