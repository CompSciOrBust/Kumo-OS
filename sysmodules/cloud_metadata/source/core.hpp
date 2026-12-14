#pragma once

#include <cloud_metadata/protocol.hpp>
#include <mutex>
#include <string>

namespace cloud_metadata {
class Core {
  public:
    void Detect();
    ProviderReply GetProvider();
    Error GetSetting(std::string_view key, std::string &out);
    Error GetField(Field field, std::string &out);
    Error GetToken(std::string &out, std::uint32_t &remaining);
    Error GetAwsCredentials(std::string &out, std::uint32_t &remaining);

  private:
    struct CachedField {
        std::string value;
        std::uint64_t until = 0;
    };

    std::mutex mutex_, work_, settings_work_;

    Provider provider_ = Provider::Other;
    Detection detection_ = Detection::Pending;

    CachedField fields_[static_cast<std::size_t>(Field::Count)];
    std::string token_;
    std::uint64_t refresh_at_ = 0;

    std::string aws_credentials_;
    std::uint64_t aws_refresh_at_ = 0;
};
} // namespace cloud_metadata
