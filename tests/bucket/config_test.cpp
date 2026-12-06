#include "config.hpp"
#include <cassert>
#include <cstring>
#include <string>

int main() {
    const char *valid = R"({"version":1,)"
                        R"("buckets":[{"name":"docs",)"
                        R"("provider":"gcs",)"
                        R"("bucket":"test-bucket",)"
                        R"("credential":"main"}],)"
                        R"("credentials":[{"name":"main",)"
                        R"("type":"gcs_service_account_file",)"
                        R"("path":"system:/bucket/key.json"}]})";
    bucket::Config config;
    const char *error = nullptr;
    assert(bucket::ParseConfig(valid, std::strlen(valid), config, error));
    assert(config.buckets.size() == 1 && config.buckets[0].name == "docs" && !error);
    auto check = [&](std::string s) {
        assert(!bucket::ParseConfig(s.data(), s.size(), config, error));
        assert(config.buckets[0].name == "docs");
    };

    const char *instance = R"({"version":1,)"
                           R"("buckets":[{"name":"docs",)"
                           R"("provider":"gcs",)"
                           R"("bucket":"test-bucket",)"
                           R"("credential":"main"}],)"
                           R"("credentials":[{"name":"main",)"
                           R"("type":"gce_instance"}]})";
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

    const std::string aws = R"({"version":1,)"
                            R"("buckets":[{"name":"docs",)"
                            R"("provider":"s3",)"
                            R"("bucket":"test-bucket",)"
                            R"("region":"eu-west-2",)"
                            R"("credential":"main"}],)"
                            R"("credentials":[{"name":"main",)"
                            R"("type":"ec2_instance"}]})";
    assert(bucket::ParseConfig(aws.data(), aws.size(), config, error));
    assert(config.buckets[0].region == "eu-west-2");
    bad = aws;
    bad.replace(bad.find("ec2_instance"), 12, "gce_instance");
    check(bad);
    bad = aws;
    bad.replace(bad.find("eu-west-2"), 9, "eu/evil");
    check(bad);
    bad = aws;
    bad.erase(bad.find("\"region\""), 21);
    check(bad);

    const std::string access_key = R"({"version":1,)"
                                   R"("buckets":[{"name":"docs",)"
                                   R"("provider":"s3",)"
                                   R"("bucket":"test-bucket",)"
                                   R"("region":"eu-west-2",)"
                                   R"("credential":"main"}],)"
                                   R"("credentials":[{"name":"main",)"
                                   R"("type":"aws_access_key",)"
                                   R"("access_key_id":"AKIDEXAMPLE",)"
                                   R"("secret_access_key":"test/secret+key="}]})";
    assert(bucket::ParseConfig(access_key.data(), access_key.size(), config, error));
    assert(config.credentials[0].aws.access_key_id == "AKIDEXAMPLE");
    assert(config.credentials[0].aws.session_token.empty());

    auto temporary = access_key;
    temporary.insert(temporary.find("\"secret_access_key\""), "\"session_token\":\"session/token+=\",");
    assert(bucket::ParseConfig(temporary.data(), temporary.size(), config, error));
    assert(config.credentials[0].aws.session_token == "session/token+=");

    auto replace = [&](const std::string &from, const std::string &to) {
        auto value = access_key;
        value.replace(value.find(from), from.size(), to);
        check(value);
    };
    replace("AKIDEXAMPLE", "bad/key");
    replace("AKIDEXAMPLE", "");
    replace("test/secret+key=", "");
    replace("test/secret+key=", "bad key");
    replace("test/secret+key=", R"(bad\r\nkey)");
    replace("test/secret+key=", R"(bad\u0000key)");
    replace("test/secret+key=", std::string(129, 'a'));
    replace("\"secret_access_key\"", "\"access_key_id\":\"OTHER\",\"secret_access_key\"");
    replace("\"region\":\"eu-west-2\",", "");
    replace("\"provider\":\"s3\"", "\"provider\":\"gcs\"");
    bad = temporary;
    bad.replace(bad.find("session/token+="), 15, "");
    check(bad);
    bad = temporary;
    bad.replace(bad.find("session/token+="), 15, R"(bad\ntoken)");
    check(bad);
    bad = temporary;
    bad.replace(bad.find("session/token+="), 15, std::string(8193, 'a'));
    check(bad);
}
