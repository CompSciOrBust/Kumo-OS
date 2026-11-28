#include "../../sysmodules/asset_controller/source/assets.hpp"
#include <cassert>
#include <string>
#include <string_view>

int main() {
    assets::Config config;
    assert(assets::ParseConfig(R"({"base_path":"sdmc:/www", "index_file":"pages/home.html"})",
                               config));
    assert(config.volume == "sdmc");
    assert(config.not_found_file.empty());
    assets::Config configured;
    assert(assets::ParseConfig(
        R"({"base_path":"user:/web","index_file":"index.html","not_found_file":"errors/404.html"})",
        configured));
    assert(configured.not_found_file == "errors/404.html");
    assert(!assets::ParseConfig(
        R"({"base_path":"user:/web","index_file":"index.html","not_found_file":"../secret"})",
        configured));
    assert(!assets::ParseConfig(
        R"({"base_path":"user:/web","index_file":"index.html","not_found_file":1})", configured));
    std::string path;
    assert(assets::Resolve(config, "/", path) && path == "sdmc:/www/pages/home.html");
    assert(assets::Resolve(config, "/images/logo.png", path) &&
           path == "sdmc:/www/images/logo.png");
    assert(assets::Resolve(config, "/api/missing", path) && path == "sdmc:/www/api/missing");
    assert(!assets::Resolve(config, "/../secret", path));
    assert(!assets::Resolve(config, "/images//logo.png", path));
    assert(!assets::Resolve(config, "relative", path));
    assert(!assets::Resolve(config, "/images/%2e%2e/secret", path));
    assert(assets::ParseConfig(R"({"base_path":"system:/", "index_file":"index.html"})", config));
    assert(assets::Resolve(config, "/", path) && path == "system:/index.html");
    for (auto volume : {"system", "user", "safe", "prodinfof", "sdmc"}) {
        auto json =
            std::string("{\"base_path\":\"") + volume + ":/www\",\"index_file\":\"index.html\"}";
        assert(assets::ParseConfig(json, config));
    }
    for (auto invalid : {R"({})", R"({"base_path":"www","index_file":"index.html"})",
                         R"({"base_path":"other:/www","index_file":"index.html"})",
                         R"({"base_path":"user:/../www","index_file":"index.html"})",
                         R"({"base_path":"user:/www","index_file":"../index.html"})",
                         R"({"base_path":"user:/www/","index_file":"index.html"})",
                         R"({"base_path":"user:/www","index_file":1})", "{"})
        assert(!assets::ParseConfig(invalid, config));
    assert(std::string_view(assets::MediaType("site/index.html")) == "text/html; charset=utf-8");
    assert(std::string_view(assets::MediaType("site/logo.png")) == "image/png");
    assert(std::string_view(assets::MediaType("site/main.js")) == "text/javascript; charset=utf-8");
    assert(std::string_view(assets::MediaType("site/file.unknown")) == "application/octet-stream");
}
