#include "config.hpp"
#include <cassert>
#include <cstring>
#include <string>
int main() {
    const char *valid =
        R"({"version":1,"buckets":[{"name":"docs","provider":"gcs","bucket":"test-bucket","credential":"main"}],"credentials":[{"name":"main","type":"gcs_service_account_file","path":"system:/bucket/key.json"}]})";
    bucket::Config config;
    const char *error = nullptr;
    assert(bucket::ParseConfig(valid, std::strlen(valid), config, error));
    assert(config.buckets.size() == 1 && config.buckets[0].name == "docs" && !error);
    auto check = [&](std::string s) {
        assert(!bucket::ParseConfig(s.data(), s.size(), config, error));
        assert(config.buckets[0].name == "docs");
    };
    const char *instance =
        R"({"version":1,"buckets":[{"name":"docs","provider":"gcs","bucket":"test-bucket","credential":"main"}],"credentials":[{"name":"main","type":"gce_instance"}]})";
    assert(bucket::ParseConfig(instance, std::strlen(instance), config, error));
    assert(config.credentials[0].type == "gce_instance" && config.credentials[0].path.empty());
    check(std::string(valid) + "x");
    check(std::string(valid) + std::string("\0", 1));
    std::string bad(valid);
    auto p = bad.find("system:/bucket/key.json");
    bad.replace(p, 23, "system:/bucket/../key");
    check(bad);
    bad = valid;
    p = bad.find("\"version\":1");
    bad.insert(p, "\"version\":1,");
    check(bad);
    bad = valid;
    p = bad.find("\"credential\":\"main\"");
    bad.replace(p, 19, "\"credential\":\"missing\"");
    check(bad);
}
