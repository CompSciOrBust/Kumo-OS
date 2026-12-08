#pragma once

#include "provider.hpp"

#include <curl/curl.h>
#include <initializer_list>

namespace kumo::vm {

struct HttpReply {
    VmStatus transport = VmUnavailable;
    long status = 0;
    std::string body;
};

HttpReply Fetch(const std::string &url, const std::string *post,
                std::initializer_list<const char *> headers, size_t limit, long timeout = 8);
bool GetAwsIdentity(const Target &target, cloud::AwsCredentials &out);
bool GetGoogleToken(const Target &target, std::string &out);
bool NetworkTime(u64 &wall);

} // namespace kumo::vm
