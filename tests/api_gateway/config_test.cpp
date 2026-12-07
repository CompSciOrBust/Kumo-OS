#include "../../sysmodules/api_gateway/source/config/config.hpp"
#include <cassert>
#include <string>

int main() {
    agw::Config config;
    assert(agw::ParseConfig(R"({"version":1,"http":{"port":8080}})", config));
    assert(config.http.enabled && config.http.port == 8080 && !config.https.enabled);
    assert(config.http.host.view() == "*");
    assert(agw::ParseConfig(R"({"version":1,"http":{"port":8080,"host":"*"}})", config));
    assert(config.http.host.view() == "*");
    assert(!agw::ParseConfig(R"({"version":1,"http":{"port":8080,"host":"*.example.com"}})", config));
    assert(agw::ParseConfig(R"({"version":1,"https":{"port":443,"bind":"primary","host":"example.com","certificate":"cert.pem","private_key":"key.pem"}})", config));
    assert(config.https.enabled && config.https.primary && config.https.port == 443);
    assert(config.certificate.view() == "cert.pem");

    assert(!agw::ParseConfig(R"({"version":1,"version":1,"http":{"port":8080}})", config));
    assert(!agw::ParseConfig(R"({"version":1,"http":{"port":8080,"port":8081}})", config));
    assert(!agw::ParseConfig(R"({"version":1,"http":{"port":8080,"unknown":{}}})", config));
    assert(!agw::ParseConfig(R"({"version":1,"http":{"port":0}})", config));
    assert(!agw::ParseConfig(R"({"version":1,"http":{"port":8080},"https":{"port":8080,"certificate":"a","private_key":"b"}})", config));
    assert(!agw::ParseConfig(R"({"version":1,"http":{"port":8080},"extra":[[]]})", config));
    assert(!agw::ParseConfig("{\"version\":1,\"http\":{\"port\":8080},\"x\":\"\xff\"}", config));
    assert(!agw::ParseConfig(std::string(128 * 1024 + 1, ' '), config));
    // Failed parses do not overwrite the last valid configuration.
    assert(config.https.enabled && config.https.port == 443);
}
