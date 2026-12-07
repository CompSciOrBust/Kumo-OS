#pragma once

#include <kumo/cloud/aws_credentials.hpp>

namespace bucket::s3 {
using Credentials = kumo::cloud::AwsCredentials;
inline bool ValidCredentials(const Credentials &credentials) {
    return kumo::cloud::ValidAwsCredentials(credentials);
}
} // namespace bucket::s3
