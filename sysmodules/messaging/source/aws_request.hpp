#pragma once
#include "provider_support.hpp"

namespace messaging {
void ConfigureAws(const AwsConfig &config);
// Shared by the SQS JSON protocol and SNS Query protocol.
detail::HttpReply RequestAws(std::string_view host, std::string_view region, std::string_view service,
                             std::string_view content_type, std::string_view target, const std::string &body,
                             long timeout);
std::string BuildAwsMessage(std::string_view payload, std::string_view attributes);
bool ReadAwsMessage(std::string_view body, Delivery &delivery);
} // namespace messaging
