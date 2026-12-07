#include <kumo/cloud/google_token.hpp>
#include <cassert>
#include <cstring>
int main() {
    kumo::cloud::AccessToken token;
    const char *ok = R"({"access_token":"abc-123","expires_in":3599,"token_type":"Bearer"})";
    assert(kumo::cloud::ParseAccessToken(ok, std::strlen(ok), token));
    assert(token.value == "abc-123" && token.expires_in == 3599);
    const char *bad = R"({"access_token":"x\r\ny","expires_in":3599,"token_type":"Bearer"})";
    assert(!kumo::cloud::ParseAccessToken(bad, std::strlen(bad), token));
    bad = R"({"access_token":"x","expires_in":1,"token_type":"Bearer"})";
    assert(!kumo::cloud::ParseAccessToken(bad, std::strlen(bad), token));
    bad = R"({"access_token":"x","access_token":"y","expires_in":3599,"token_type":"Bearer"})";
    assert(!kumo::cloud::ParseAccessToken(bad, std::strlen(bad), token));
}
