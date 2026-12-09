#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>

namespace lm {

struct Header {
  uint64_t pid, tid;
  uint8_t flags, pad, severity, verbosity;
  uint32_t size;
};
static_assert(sizeof(Header) == 24);

using Bytes = std::span<const uint8_t>;

inline bool ReadNumber(Bytes &data, uint64_t &n) {
  n = 0;
  for (unsigned shift = 0; shift < 64 && !data.empty(); shift += 7) {
    auto b = data.front();
    data = data.subspan(1);
    if (shift == 63 && b > 1)
      return false;
    n |= uint64_t(b & 127) << shift;
    if (!(b & 128))
      return true;
  }
  return false;
}

// One logger can carry interleaved threads. Only chunk bodies can span packets.
class Parser {
  struct State {
    uint64_t tid, key, remaining;
    bool active;
  } streams[16]{};

public:
  template <class Emit> bool Parse(Bytes data, Emit emit) {
    Header h;
    if (data.size() < sizeof(h))
      return false;
    memcpy(&h, data.data(), sizeof(h));
    data = data.subspan(sizeof(h));
    if (h.size != data.size())
      return false;

    State *slot = nullptr;
    for (auto &s : streams) {
      if (s.active && s.tid == h.tid) {
        slot = &s;
        break;
      }
      if (!s.active)
        slot = &s;
    }
    if (!slot || (!(h.flags & 1) && !slot->active))
      return false;

    State current = (h.flags & 1) ? State{h.tid, 0, 0, true} : *slot;
    slot->active = false;

    while (!data.empty()) {
      if (!current.remaining && (!ReadNumber(data, current.key) ||
                                 !ReadNumber(data, current.remaining)))
        return false;
      size_t count = std::min<uint64_t>(current.remaining, data.size());
      if (current.key == 2 && count)
        emit(data.first(count));
      current.remaining -= count;
      data = data.subspan(count);
    }

    if (h.flags & 2)
      return !current.remaining;
    *slot = current;
    return true;
  }
};

} // namespace lm
