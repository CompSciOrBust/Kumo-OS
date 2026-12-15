#include "cloud.hpp"
#include "packet.hpp"
#include "routing.hpp"
#include <algorithm>
#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>
#include <kumo/prelude.hpp>
#include <switch.h>
#include <sys/stat.h>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
  alignas(16) static char heap[2 * 1024 * 1024];
  extern char *fake_heap_start, *fake_heap_end;
  fake_heap_start = heap;
  fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
  SecmonArgs version{{0xC3000002, 65011}};
  svcCallSecureMonitor(&version);
  if (!version.X[0])
    hosversionSet(BIT(31) | static_cast<u32>(version.X[1] >> 8));
  KUMO_ABORT_RESULT(smInitialize());
}

void __appExit() { smExit(); }

void __libnx_exit(int) { svcExitProcess(); }
}

namespace lm {
using namespace kumo::ipc;
rapidjson::Document config, names;
bool have_pm, have_writer;

void Load(const char *path, rapidjson::Document &doc) {
  static char bytes[16385];
  if (auto file = fopen(path, "rb")) {
    size_t n = fread(bytes, 1, sizeof(bytes), file);
    if (n < sizeof(bytes) && !ferror(file) && !memchr(bytes, 0, n))
      doc.Parse<rapidjson::kParseIterativeFlag>(bytes, n);
    fclose(file);
  }
}

struct Entry {
  Route route;
  size_t size;
  uint8_t data[2048];
};

Entry queue[64];
size_t first, used;
kumo::Mutex lock;
UEvent ready;
Thread writer;

void WriteFiles(void *) {
  for (;;) {
    waitSingle(waiterForUEvent(&ready), UINT64_MAX);
    for (;;) {
      Entry entry;
      {
        std::scoped_lock guard(lock);
        if (!used)
          break;
        entry = queue[first];
        first = (first + 1) % std::size(queue);
        --used;
      }
      bool ok = false;
      if (auto file = fopen(entry.route.path, "ab")) {
        auto n = fwrite(entry.data, 1, entry.size, file);
        ok = fclose(file) == 0 && n == entry.size;
      }
      if (!ok && !entry.route.console)
        svcOutputDebugString(reinterpret_cast<char *>(entry.data), entry.size);
    }
  }
}

bool Enqueue(const Route &route, Bytes data) {
  if (!have_writer)
    return false;
  std::scoped_lock guard(lock);
  if (used == std::size(queue))
    return false;
  auto &entry = queue[(first + used++) % std::size(queue)];
  entry.route = route;
  entry.size = data.size();
  memcpy(entry.data, data.data(), entry.size);
  ueventSignal(&ready);
  return true;
}
// IPC dispatch is single threaded. Capture is independent of configured
// outputs.
bool capturing;
uint8_t capture[32768];
size_t captured;
u32 dropped;

void Output(const Route &route, Bytes data) {
  if (capturing) {
    auto n = std::min(data.size(), sizeof(capture) - captured);
    memcpy(capture + captured, data.data(), n);
    captured += n;
    if (n < data.size())
      ++dropped;
  }
  while (!data.empty()) {
    auto part = data.first(std::min(data.size(), sizeof(Entry::data)));
    const bool file_queued = route.path[0] && Enqueue(route, part);
    const bool cloud_queued = route.cloud &&
        EnqueueCloud(part, !route.console && !route.path[0]);
    const bool fallback = (route.path[0] && !file_queued) ||
                          (route.cloud && !cloud_queued && !file_queued);
    if (route.console || fallback)
      svcOutputDebugString(reinterpret_cast<const char *>(part.data()),
                           part.size());
    data = data.subspan(part.size());
  }
}

struct Logger : ServiceObject {
  Parser parser;
  Route route;

  explicit Logger(Route r) : route(r) {}

  static Result Log(Logger &self, const NoData &, NoData &,
                    Arguments<1, 0> &a) {
    auto b = a.In(0);
    self.parser.Parse({b.GetPointer(), b.GetSize()},
                      [&](Bytes text) { Output(self.route, text); });
    return 0;
  }

  // Routing is owned by the operator, even for clients requesting UART.
  static Result SetDestination(Logger &, const u32 &, NoData &,
                               Arguments<0, 0> &) {
    return 0;
  }

  bool Dispatch(ConcurrentRequest &r, ConcurrentReply &p) override {
    static constexpr CommandTable table(
        {MakeCommand<Logger, NoData, NoData, 1, 0, Log>(0),
         MakeCommand<Logger, u32, NoData, 0, 0, SetDestination>(1)});
    return table.Dispatch(this, r, p);
  }
};

struct Root : ServiceObject {
  static Result Open(Root &, const NoData &, NoData &, Arguments<0, 0> &a) {
    u64 id = 0;
    // Only per-program rules need PM. Retry on a later OpenLogger if absent.
    if (Field(config, "programs")) {
      if (!have_pm) {
        constexpr u32 HasService = 65100;
        const auto name = smEncodeName("pm:info");
        u8 present = 0;
        if (R_SUCCEEDED(tipcDispatchInOut(smGetServiceSessionTipc(), HasService,
                                         name, present)) && present)
          have_pm = R_SUCCEEDED(pminfoInitialize());
      }
      if (have_pm && R_FAILED(pminfoGetProgramId(&id, a.Pid().GetValue())))
        id = 0;
    }
    a.ReturnObject(MakeObject<Logger>(Resolve(config, names, id)));
    return 0;
  }

  bool Dispatch(ConcurrentRequest &r, ConcurrentReply &p) override {
    static constexpr CommandTable table(
        {MakeCommand<Root, NoData, NoData, 0, 0, Open>(0, {.pid = true})});
    return table.Dispatch(this, r, p);
  }
};

struct Getter : ServiceObject {
  struct Counts {
    static constexpr size_t WireBytes = 16;
    u32 drops, pad;
    s64 size;
  };

  static Result Start(Getter &, const NoData &, NoData &, Arguments<0, 0> &) {
    capturing = true;
    return 0;
  }

  static Result Stop(Getter &, const NoData &, NoData &, Arguments<0, 0> &) {
    capturing = false;
    return 0;
  }

  static Result Get(Getter &, const NoData &, Counts &out, Arguments<0, 1> &a) {
    auto b = a.Out(0);
    auto n = std::min(captured, b.GetSize());
    if (n)
      memcpy(b.GetPointer(), capture, n);
    out = {dropped + (n < captured), 0, static_cast<s64>(n)};
    captured = dropped = 0;
    return 0;
  }

  bool Dispatch(ConcurrentRequest &r, ConcurrentReply &p) override {
    static constexpr CommandTable table(
        {MakeCommand<Getter, NoData, NoData, 0, 0, Start>(0),
         MakeCommand<Getter, NoData, NoData, 0, 0, Stop>(1),
         MakeCommand<Getter, NoData, Counts, 0, 1, Get>(2)});
    return table.Dispatch(this, r, p);
  }
};

ObjectServer server({.advertise_pointer_buffer = false});
void Init() {
  FsFileSystem system{};
  if (R_FAILED(fsInitialize()) ||
      R_FAILED(fsOpenBisFileSystem(&system, FsBisPartitionId_System, "")) ||
      fsdevMountDevice("system", system) < 0)
    return;
  Load("system:/lm/config.json", config);
  if (!config.IsObject())
    return;
  Load("system:/lm/programs.json", names);
  StartCloud(config);
  mkdir("system:/logs", 0755);
  ueventCreate(&ready, true);
  have_writer = R_SUCCEEDED(threadCreate(&writer, WriteFiles, nullptr, nullptr,
                                         0x8000, 48, -2)) &&
                R_SUCCEEDED(threadStart(&writer));
}
} // namespace lm
int main(int, char **) {
  using namespace lm;
  Init();
  KUMO_ABORT_RESULT(server.Register(
      {"lm", 42, nullptr, [](void *) { return MakeObject<Root>(); }}));
  KUMO_ABORT_RESULT(server.Register(
      {"lm:get", 1, nullptr, [](void *) { return MakeObject<Getter>(); }}));
  KUMO_ABORT_RESULT(server.Run());
  return 1;
}
