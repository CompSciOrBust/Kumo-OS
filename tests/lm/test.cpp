#include "packet.hpp"
#include "cloud_payload.hpp"
#include "routing.hpp"
#include <cassert>
#include <string>
#include <vector>

using namespace lm;

int main() {
  rapidjson::Document config, names;
  names.Parse(R"({"0000000000000001":"one","0000000000000002":"two"})");
  assert(Resolve(config, names, 1).console);

  config.Parse("{");
  assert(Resolve(config, names, 1).console);

  config.Parse(R"({"default":{"destinations":["file"]},"programs":{
        "one":{"destinations":[]},
        "two":{"destinations":["console","file"]},
        "0x0000000000000002":{"destinations":["console"]},
        "0x0000000000000003":{"destinations":["file"],"file":"system:/../bad"}
    }})");

  auto one = Resolve(config, names, 1);
  assert(!one.console && !one.path[0]);

  auto two = Resolve(config, names, 2);
  assert(two.console && !two.path[0]);
  assert(Resolve(config, names, 3).console);

  auto four = Resolve(config, names, 4);
  assert(!four.console &&
         !strcmp(four.path, "system:/logs/0000000000000004.log"));

  config.Parse(R"({"default":{"destinations":[]},"programs":{
    "0x0000000000000000":{"destinations":["console"]},
    "one":{"destinations":["file","serial"]}
  }})");
  assert(!Resolve(config, names, 0).console);

  auto invalid = Resolve(config, names, 1);
  assert(invalid.console && !invalid.path[0]);

  config.Parse(R"({"default":{"destinations":["cloud"]},"programs":{
    "one":{"destinations":["console","file","cloud"]},
    "two":{"destinations":["file"]}
  }})");
  auto cloud = Resolve(config, names, 0);
  assert(cloud.cloud && !cloud.console && !cloud.path[0]);
  one = Resolve(config, names, 1);
  assert(one.cloud && one.console && one.path[0]);
  two = Resolve(config, names, 2);
  assert(!two.cloud && !two.console && two.path[0]);

  const CloudEntry entries[] = {{{'a', '\n', 0xff}, 3, false},
                                {{0xc3, 0xa9}, 2, false}};
  rapidjson::StringBuffer body;
  WriteCloudWatchBatch(body, "/horizon/lm", "test-stream", 1797338899000,
                       std::span<const CloudEntry>(entries, 2));
  rapidjson::Document batch;
  assert(!batch.Parse<rapidjson::kParseValidateEncodingFlag>(body.GetString()).HasParseError());
  assert(Text(batch["logGroupName"]) == "/horizon/lm");
  assert(Text(batch["logStreamName"]) == "test-stream");
  assert(!batch.HasMember("sequenceToken"));
  const auto events = batch["logEvents"].GetArray();
  assert(events.Size() == 2);
  assert(events[0]["timestamp"].GetUint64() == 1797338899000);
  assert(events[1]["timestamp"].GetUint64() == events[0]["timestamp"].GetUint64());
  assert(Text(events[0]["message"]) == "a\n\xef\xbf\xbd");
  assert(Text(events[1]["message"]) == "\xc3\xa9");

  Parser parser;
  std::string text;
  auto send = [&](uint64_t tid, uint8_t flags, std::vector<uint8_t> payload) {
    Header h{0, tid, flags, 0, 0, 0, static_cast<uint32_t>(payload.size())};
    std::vector<uint8_t> bytes(sizeof(h));
    memcpy(bytes.data(), &h, sizeof(h));
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return parser.Parse(bytes, [&](Bytes data) {
      text.append(reinterpret_cast<const char *>(data.data()), data.size());
    });
  };

  assert(send(1, 5, {6, 1, 'm', 2, 3, 'a'}));
  assert(send(2, 7, {2, 1, 'b'}));
  assert(send(1, 6, {'c', 'd'}));
  assert(text == "abcd");

  assert(!send(1, 6, {'e'}));
  assert(!send(1, 7, {2, 128}));
  assert(!send(1, 7, std::vector<uint8_t>(12, 255)));

  std::vector<uint8_t> long_text{2, 128, 1};
  long_text.resize(131, 'x');
  assert(send(3, 7, long_text));
  assert(text.size() == 132);
}
