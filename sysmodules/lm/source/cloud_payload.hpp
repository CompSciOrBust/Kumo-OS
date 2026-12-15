#pragma once

#include "packet.hpp"

#include <array>
#include <rapidjson/memorystream.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <string>
#include <string_view>

namespace lm {

struct CloudEntry {
  std::array<uint8_t, 2048> data;
  size_t size;
  bool console_on_failure;
};

// IPC text can contain arbitrary bytes or end partway through a UTF-8 sequence.
inline void WriteText(rapidjson::Writer<rapidjson::StringBuffer> &json, Bytes data) {
  const auto *text = reinterpret_cast<const char *>(data.data());
  std::string clean;
  clean.reserve(data.size());
  size_t offset = 0;
  while (offset < data.size()) {
    rapidjson::MemoryStream input(text + offset, data.size() - offset);
    unsigned codepoint = 0;
    if (rapidjson::UTF8<>::Decode(input, &codepoint) &&
        input.Tell() <= data.size() - offset) {
      clean.append(text + offset, input.Tell());
      offset += input.Tell();
    } else {
      clean.append("\xef\xbf\xbd", 3);
      ++offset;
    }
  }
  json.String(clean.data(), clean.size());
}

inline void WriteCloudWatchBatch(rapidjson::StringBuffer &body, std::string_view group,
                                 std::string_view stream, uint64_t timestamp,
                                 std::span<const CloudEntry> batch) {
  rapidjson::Writer<rapidjson::StringBuffer> json(body);
  json.StartObject();
  json.Key("logGroupName");
  json.String(group.data(), group.size());
  json.Key("logStreamName");
  json.String(stream.data(), stream.size());
  json.Key("logEvents");
  json.StartArray();
  for (const auto &entry : batch) {
    json.StartObject();
    json.Key("timestamp");
    json.Uint64(timestamp);
    json.Key("message");
    WriteText(json, {entry.data.data(), entry.size});
    json.EndObject();
  }
  json.EndArray();
  json.EndObject();
}

} // namespace lm
