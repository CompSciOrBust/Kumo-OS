#include <bucket/protocol.hpp>
#include <cassert>
#include <cstring>
#include <string>

int main() {
    using namespace bucket;
    assert(ValidLogicalName("documents", 9));
    assert(!ValidLogicalName("Documents", 9));
    assert(!ValidLogicalName("", 0));
    assert(!ValidLogicalName(std::string(65, 'a').data(), 65));
    assert(ValidKey("../a//b", 7));
    assert(!ValidKey("", 0));
    assert(ValidKey("", 0, true));
    assert(ValidKey("\xf0\x9f\x8c\x8d", 4));
    assert(!ValidKey("\xc0\x80", 2));
    assert(!ValidKey("\xed\xa0\x80", 3));
    assert(!ValidKey("\xf4\x90\x80\x80", 4));
    assert(!ValidKey("\xe2\x82", 2));
    assert(!ValidKey("a\0b", 3));
    assert(!ValidKey(nullptr, 1));
    assert(!ValidKey(std::string(MaxKey + 1, 'a').data(), MaxKey + 1));
}
