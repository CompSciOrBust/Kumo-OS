#include "gcs_credentials.hpp"
#include <cassert>
#include <cstring>
#include <string>
int main() {
    using namespace bucket::gcs;
    assert(Base64Url("") == "");
    assert(Base64Url("f") == "Zg");
    assert(Base64Url("fo") == "Zm8");
    assert(Base64Url("foo") == "Zm9v");
    assert(Base64Url("\xfb\xff") == "-_8");
    const char *json =
        R"({"type":"service_account","client_email":"a@example.com","private_key_id":"123","private_key":"-----BEGIN PRIVATE KEY-----\nabc\n-----END PRIVATE KEY-----\n","token_uri":"https://evil.example/"})";
    ServiceAccount account;
    assert(ParseServiceAccount(json, std::strlen(json), account));
    std::string input;
    assert(BuildJwtInput(account, 1700000000, input));
    assert(input.find('.') != std::string::npos);
    assert(input.find("evil") == std::string::npos);
    assert(!BuildJwtInput(account, 0, input));
    std::string bad = std::string(json) + std::string("\0", 1);
    assert(!ParseServiceAccount(bad.data(), bad.size(), account));
    bad = R"({"type":"service_account","type":"service_account"})";
    assert(!ParseServiceAccount(bad.data(), bad.size(), account));
}
