#pragma once

#include "packet.hpp"
#include <rapidjson/document.h>

namespace lm {

void StartCloud(const rapidjson::Document &config);
bool EnqueueCloud(Bytes data, bool console_on_failure);

} // namespace lm
