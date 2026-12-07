#pragma once

#include "config.hpp"
#include <secrets/protocol.hpp>
#include <vector>

namespace secrets {

struct ValueResult {
    Status status = Status::Unavailable;
    std::vector<unsigned char> bytes;
    ~ValueResult();
};

bool InitializeCrypto();
bool LoadCredentials(Config &config, std::string &invalid_alias);
void Retrieve(const Resource &resource, ValueResult &out);

} // namespace secrets
