#pragma once

#include "gcs_backend.hpp"
#include "http.hpp"
#include "s3_credentials.hpp"
#include <map>

namespace bucket::s3 {
class Backend final : public gcs::Backend {
  public:
    void DiscardUpload(std::string_view session) override {
        uploads_.erase(std::string(session));
    }

    explicit Backend(std::string region) : region_(std::move(region)) {}

    Backend(std::string region, Credentials credentials)
        : region_(std::move(region)), credentials_(std::move(credentials)), metadata_(false) {}

    Error Presign(std::string_view, std::string_view, std::string_view, std::uint32_t, bool, bool,
                  gcs::SignedRequest &) override;
    Error Stat(std::string_view, std::string_view, gcs::ObjectMetadata &) override;
    Error Read(std::string_view, std::string_view, std::string_view, std::uint64_t, std::uint32_t,
               std::string &) override;
    Error List(std::string_view, std::string_view, std::string_view, std::uint32_t,
               std::vector<gcs::ObjectMetadata> &, std::string &) override;
    Error Delete(std::string_view, std::string_view, std::string_view) override;
    Error BeginUpload(std::string_view, std::string_view, std::string_view, std::uint64_t, WriteCondition,
                      std::string_view, std::string &) override;
    Error UploadChunk(std::string_view, std::uint64_t, std::uint64_t, std::string_view, bool,
                      gcs::ObjectMetadata &) override;

  private:
    struct Upload {
        std::string bucket, key, type, id, revision, pending;
        std::vector<std::string> parts;
        std::uint64_t size, received = 0;
        WriteCondition condition;
    };

    std::map<std::string, Upload> uploads_;
    std::string region_;
    Credentials credentials_;
    bool metadata_ = true;
    std::uint64_t sequence_ = 0;

    Error GetCredentials(Credentials &credentials, std::uint32_t *remaining = nullptr);

    Error Request(std::string_view, std::string_view, std::string_view, std::string_view, std::string_view,
                  std::vector<std::string>, HttpResponse &, std::size_t = 1024 * 1024);
};
} // namespace bucket::s3
