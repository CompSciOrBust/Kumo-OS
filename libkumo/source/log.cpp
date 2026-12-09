#include <algorithm>
#include <cstddef>
#include <cstring>
#include <kumo/log.h>
#include <switch.h>

namespace {
Service logger{};
}

bool logInit() {
  if (serviceIsActive(&logger))
    return true;
  const auto name = smEncodeName("lm");
  u8 present = 0;
  constexpr u32 HasService = 65100;
  if (R_FAILED(tipcDispatchInOut(smGetServiceSessionTipc(), HasService, name,
                                 present)) ||
      !present)
    return false;
  Service root{};
  if (R_FAILED(smGetService(&root, "lm")))
    return false;
  Result rc = serviceDispatch(&root, 0, .in_send_pid = true,
                              .out_num_objects = 1, .out_objects = &logger);
  serviceClose(&root);
  return R_SUCCEEDED(rc);
}

void logWrite(const char *text, size_t size) {
  if (size == 0)
    return;
  struct Packet {
    u64 pid, tid;
    u8 flags, pad, severity, verbosity;
    u32 payload;
    u8 bytes[515];
  } packet{};
  static_assert(offsetof(Packet, bytes) == 24);
  if (serviceIsActive(&logger)) {
    svcGetThreadId(&packet.tid, CUR_THREAD_HANDLE);
    bool head = true;
    while (size) {
      auto count = std::min<size_t>(512, size);
      packet.flags = 4 | (head ? 1 : 0) | (size == count ? 2 : 0);
      packet.severity = 1;
      packet.bytes[0] = 2; // text chunk
      packet.bytes[1] = count;
      size_t offset = 2;
      if (count >= 128) {
        packet.bytes[1] |= 128;
        packet.bytes[offset++] = count >> 7;
      }
      memcpy(packet.bytes + offset, text, count);
      packet.payload = offset + count;
      if (R_FAILED(serviceDispatch(
              &logger, 0,
              .buffer_attrs = {SfBufferAttr_In | SfBufferAttr_HipcAutoSelect},
              .buffers = {{&packet, 24 + packet.payload}})))
        break;
      head = false;
      text += count;
      size -= count;
    }
    if (!size)
      return;
  }
  svcOutputDebugString(text, size);
}
