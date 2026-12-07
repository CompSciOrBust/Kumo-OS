#pragma once

#include "gcs_auth.hpp"
#include <bucket/protocol.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace bucket::gcs {
struct ObjectMetadata {
    std::string name, content_type, revision;
    std::uint64_t size = 0;
};

struct SignedRequest {
    std::string url, required_header;
};

class Backend {
  public:
    virtual ~Backend() = default;

    // Release provider-local buffering when a write handle is abandoned.
    virtual void DiscardUpload(std::string_view) {}

    Backend() = default;

    explicit Backend(kumo::cloud::ServiceAccount account) : token_(std::move(account)) {}

    virtual Error Presign(std::string_view bucket, std::string_view key, std::string_view signer,
                          std::uint32_t expires_in, bool upload, bool allow_overwrite,
                          SignedRequest &result);

    virtual Error List(std::string_view bucket, std::string_view prefix, std::string_view page_token,
                       std::uint32_t limit, std::vector<ObjectMetadata> &objects, std::string &next);
    virtual Error Stat(std::string_view bucket, std::string_view key, ObjectMetadata &metadata);
    virtual Error Read(std::string_view bucket, std::string_view key, std::string_view revision,
                       std::uint64_t offset, std::uint32_t length, std::string &bytes);
    virtual Error BeginUpload(std::string_view bucket, std::string_view key, std::string_view content_type,
                              std::uint64_t size, WriteCondition condition, std::string_view revision,
                              std::string &session);
    virtual Error UploadChunk(std::string_view session, std::uint64_t offset, std::uint64_t total,
                              std::string_view data, bool final, ObjectMetadata &metadata);
    virtual Error Delete(std::string_view bucket, std::string_view key, std::string_view revision);

  private:
    Error Authorize(std::string &header);
    TokenSource token_;
};

bool ParseList(const char *data, std::size_t size, std::vector<ObjectMetadata> &objects, std::string &next);
bool ParseMetadata(const char *data, std::size_t size, ObjectMetadata &metadata);
} // namespace bucket::gcs
