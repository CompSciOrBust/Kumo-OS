#include "gcs_request.hpp"
#include <cassert>
int main() {
    using namespace bucket;
    using namespace bucket::gcs;
    assert(EncodeComponent("a/b?% \xc3\xa9") == "a%2Fb%3F%25%20%C3%A9");
    assert(ObjectPath("a", "x/y") == "/storage/v1/b/a/o/x%2Fy");
    assert(ListPath("a", "x/", "a+b=", 10) ==
           "/storage/v1/b/a/o?prefix=x%2F&maxResults=10&pageToken=a%2Bb%3D");
    assert(UploadPath("a", "x/y", WriteCondition::CreateOnly, "") ==
           "/upload/storage/v1/b/a/o?uploadType=resumable&name=x%2Fy&ifGenerationMatch=0");
    assert(UploadPath("a", "x", WriteCondition::MatchRevision, "123").find("ifGenerationMatch=123") !=
           std::string::npos);
    assert(UploadPath("a", "x", WriteCondition::MatchRevision, "0").empty());
    assert(UploadPath("a", "x", WriteCondition::MatchRevision, "1&x=y").empty());
}
