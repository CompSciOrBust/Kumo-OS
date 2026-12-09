#include <algorithm>
#include <cstddef>
#include <cstring>
#include <kumo/log.h>
#include <switch.h>

namespace {
Service logger{};
Service reader{};

Result OpenRegisteredService(Service *service, const char *name) {
  const auto encoded = smEncodeName(name);
  u8 present = 0;
  constexpr u32 HasService = 65100;
  const Result rc = tipcDispatchInOut(smGetServiceSessionTipc(), HasService,
                                      encoded, present);
  if (R_FAILED(rc))
    return rc;
  if (!present)
    return MAKERESULT(Module_Libnx, LibnxError_NotFound);
  return smGetService(service, name);
}
} // namespace

bool logInit() {
  if (serviceIsActive(&logger))
    return true;
  Service root{};
  if (R_FAILED(OpenRegisteredService(&root, "lm")))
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

Result logReaderStart() {
  if (serviceIsActive(&reader))
    return 0;

  Result rc = OpenRegisteredService(&reader, "lm:get");
  if (R_FAILED(rc))
    return rc;

  rc = serviceDispatch(&reader, 0);
  if (R_FAILED(rc))
    serviceClose(&reader);
  return rc;
}

Result logReaderGet(void *buffer, size_t capacity, size_t *size, u32 *drops) {
  if (!buffer || !capacity || !size || !drops)
    return MAKERESULT(Module_Libnx, LibnxError_BadInput);
  if (!serviceIsActive(&reader))
    return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

  struct {
    u32 drops;
    u32 padding;
    s64 size;
  } reply{};
  static_assert(sizeof(reply) == 16 && offsetof(decltype(reply), size) == 8);

  const Result rc = serviceDispatchOut(
      &reader, 2, reply,
      .buffer_attrs = {SfBufferAttr_Out | SfBufferAttr_HipcAutoSelect},
      .buffers = {{buffer, capacity}});
  if (R_FAILED(rc))
    return rc;
  if (reply.size < 0 || static_cast<u64>(reply.size) > capacity)
    return MAKERESULT(Module_Libnx, LibnxError_BadInput);

  *size = static_cast<size_t>(reply.size);
  *drops = reply.drops;
  return 0;
}

Result logReaderStop() {
  if (!serviceIsActive(&reader))
    return 0;

  const Result rc = serviceDispatch(&reader, 1);
  serviceClose(&reader);
  return rc;
}
