#include <kumo/cloud/google_auth.hpp>
#include <kumo/cloud/google_signer.hpp>
#include <cassert>
#include <cstring>
#include <string>

namespace {
unsigned exchanges = 0;
std::string claims;

bool Exchange(const std::string &form, std::string &response) {
    ++exchanges;
    assert(form.find("&assertion=") != form.npos && form.find(claims) != form.npos);
    response = R"({"access_token":"fixture","token_type":"Bearer","expires_in":60})";
    return true;
}
} // namespace

bool kumo::cloud::SignJwt(std::string_view, std::string_view, std::string &signature) {
    signature = "signature";
    return true;
}

int main() {
    using namespace kumo::cloud;
    assert(Base64Url("") == "");
    assert(Base64Url("f") == "Zg");
    assert(Base64Url("fo") == "Zm8");
    assert(Base64Url("foo") == "Zm9v");
    assert(Base64Url("\xfb\xff") == "-_8");
    const char *json =
        R"({"type":"service_account","client_email":"a@example.com","private_key_id":"123",)"
        R"("private_key":"-----BEGIN PRIVATE KEY-----\nabc\n-----END PRIVATE KEY-----\n",)"
        R"("token_uri":"https://evil.example/"})";
    ServiceAccount account;
    assert(ParseServiceAccount(json, std::strlen(json), account));
    std::string input;
    assert(BuildJwtInput(account, 1700000000, StorageScope, input));
    assert(input.find('.') != std::string::npos);
    assert(input.find("evil") == std::string::npos);
    assert(!BuildJwtInput(account, 0, StorageScope, input));
    // The requested scope is embedded in the JWT, and each token source caches its own exchange.
    const auto pubsub_claims =
        R"({"iss":"a@example.com","scope":"https://www.googleapis.com/auth/pubsub",)"
        R"("aud":"https://oauth2.googleapis.com/token","iat":1700000000,"exp":1700003600})";
    claims = Base64Url(pubsub_claims);
    GoogleServiceAccountToken pubsub(account, PubSubScope);
    std::string token;
    assert(pubsub.Get(1700000000, 100, Exchange, token));
    assert(token == "fixture" && exchanges == 1);
    assert(pubsub.Get(1700000000, 129, Exchange, token) && exchanges == 1);
    assert(pubsub.Get(1700000000, 130, Exchange, token) && exchanges == 2);
    const auto storage_claims =
        R"({"iss":"a@example.com","scope":"https://www.googleapis.com/auth/devstorage.read_write",)"
        R"("aud":"https://oauth2.googleapis.com/token","iat":1700000000,"exp":1700003600})";
    claims = Base64Url(storage_claims);
    GoogleServiceAccountToken storage(account, StorageScope);
    assert(storage.Get(1700000000, 130, Exchange, token) && exchanges == 3);
    std::string bad = std::string(json) + std::string("\0", 1);
    assert(!ParseServiceAccount(bad.data(), bad.size(), account));
    bad = R"({"type":"service_account","type":"service_account"})";
    assert(!ParseServiceAccount(bad.data(), bad.size(), account));
}
