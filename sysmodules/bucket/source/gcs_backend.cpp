#include "gcs_backend.hpp"
#include "gcs_request.hpp"
#include "http.hpp"
#include <rapidjson/document.h>
#include <chrono>
#include <cstring>
#include <limits>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace bucket::gcs {

namespace {
Error Status(long code) {
    switch (code) {
    case 200:
    case 201:
    case 204:
    case 206:
        return Error::Ok;
    case 401:
        return Error::Unauthenticated;
    case 403:
        return Error::AccessDenied;
    case 404:
        return Error::NotFound;
    case 409:
        return Error::AlreadyExists;
    case 412:
        return Error::PreconditionFailed;
    case 429:
        return Error::ResourceExhausted;
    default:
        return code >= 500 ? Error::Unavailable : Error::Internal;
    }
}

bool Decimal(const char *p, size_t n, std::uint64_t &value) {
    if (!n || n > 20)
        return false;
    std::uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        if (p[i] < '0' || p[i] > '9')
            return false;
        auto digit = unsigned(p[i] - '0');
        if (v > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
            return false;
        v = v * 10 + digit;
    }
    value = v;
    return true;
}

bool Field(const rapidjson::Value &v, const char *name, std::string &out, size_t max) {
    auto it = v.FindMember(name);
    if (it == v.MemberEnd() || !it->value.IsString() || it->value.GetStringLength() > max ||
        !ValidUtf8(it->value.GetString(), it->value.GetStringLength()))
        return false;
    out.assign(it->value.GetString(), it->value.GetStringLength());
    return true;
}
} // namespace

bool ParseMetadata(const char *data, std::size_t size, ObjectMetadata &metadata) {
    if (!data || !size || size > 65536 || std::memchr(data, 0, size))
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag>(data, size);
    if (doc.HasParseError() || !doc.IsObject())
        return false;
    for (auto a = doc.MemberBegin(); a != doc.MemberEnd(); ++a)
        for (auto b = doc.MemberBegin(); b != a; ++b)
            if (a->name.GetStringLength() == b->name.GetStringLength() &&
                !std::memcmp(a->name.GetString(), b->name.GetString(), a->name.GetStringLength()))
                return false;
    ObjectMetadata result;
    std::string raw_size;
    if (!Field(doc, "name", result.name, MaxKey) || !ValidKey(result.name.data(), result.name.size()) ||
        !Field(doc, "size", raw_size, 20) || !Decimal(raw_size.data(), raw_size.size(), result.size) ||
        !Field(doc, "generation", result.revision, 20) || !ValidGeneration(result.revision))
        return false;
    auto type = doc.FindMember("contentType");
    if (type != doc.MemberEnd() && !Field(doc, "contentType", result.content_type, MaxContentType))
        return false;
    metadata = std::move(result);
    return true;
}

bool ParseList(const char *data, std::size_t size, std::vector<ObjectMetadata> &objects, std::string &next) {
    if (!data || !size || size > 1024 * 1024 || std::memchr(data, 0, size))
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag>(data, size);
    if (doc.HasParseError() || !doc.IsObject())
        return false;
    for (auto a = doc.MemberBegin(); a != doc.MemberEnd(); ++a)
        for (auto b = doc.MemberBegin(); b != a; ++b)
            if (a->name.GetStringLength() == b->name.GetStringLength() &&
                !std::memcmp(a->name.GetString(), b->name.GetString(), a->name.GetStringLength()))
                return false;
    std::vector<ObjectMetadata> result;
    std::string token;
    auto t = doc.FindMember("nextPageToken");
    if (t != doc.MemberEnd() && !Field(doc, "nextPageToken", token, MaxContinuation))
        return false;
    auto items = doc.FindMember("items");
    if (items != doc.MemberEnd()) {
        if (!items->value.IsArray() || items->value.Size() > MaxListEntries)
            return false;
        for (auto &item : items->value.GetArray()) {
            if (!item.IsObject())
                return false;
            ObjectMetadata m;
            std::string raw;
            if (!Field(item, "name", m.name, MaxKey) || !ValidKey(m.name.data(), m.name.size()) ||
                !Field(item, "size", raw, 20) || !Decimal(raw.data(), raw.size(), m.size) ||
                !Field(item, "generation", m.revision, 20) || !ValidGeneration(m.revision))
                return false;
            auto type = item.FindMember("contentType");
            if (type != item.MemberEnd() && !Field(item, "contentType", m.content_type, MaxContentType))
                return false;
            result.push_back(std::move(m));
        }
    }
    objects = std::move(result);
    next = std::move(token);
    return true;
}

Error Backend::List(std::string_view bucket, std::string_view prefix, std::string_view page_token,
                    std::uint32_t limit, std::vector<ObjectMetadata> &objects, std::string &next) {
    if (!ValidKey(prefix.data(), prefix.size(), true) || page_token.size() > MaxContinuation ||
        !ValidUtf8(page_token.data(), page_token.size()) || !limit || limit > MaxListEntries)
        return Error::InvalidArgument;
    HttpRequest req;
    req.url = "https://storage.googleapis.com" + ListPath(bucket, prefix, page_token, limit);
    req.max_response = 1024 * 1024;
    std::string auth;
    Error e = Authorize(auth);
    if (e != Error::Ok)
        return e;
    req.headers.push_back(auth);
    HttpResponse response;
    if (!HttpPerform(req, response))
        return Error::Unavailable;
    e = Status(response.status);
    if (e != Error::Ok)
        return e;
    if (!ParseList(response.body.data(), response.body.size(), objects, next) || objects.size() > limit)
        return Error::Internal;
    for (const auto &item : objects)
        if (item.name.compare(0, prefix.size(), prefix) != 0)
            return Error::Internal;
    return Error::Ok;
}

Error Backend::Authorize(std::string &header) {
    using namespace std::chrono;
#ifdef BUCKET_TEST_HTTP
    const std::int64_t wall = 1767225600;
    const auto mono = static_cast<std::int64_t>(armTicksToNs(armGetSystemTick()) / 1000000000ULL);
#elif defined(__SWITCH__)
    u64 network_time = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &network_time)) || network_time > INT64_MAX)
        return Error::Unauthenticated;
    const auto wall = static_cast<std::int64_t>(network_time);
    const auto mono = static_cast<std::int64_t>(armTicksToNs(armGetSystemTick()) / 1000000000ULL);
#else
    const auto wall = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
    const auto mono = duration_cast<seconds>(steady_clock::now().time_since_epoch()).count();
#endif
    std::string token;
    if (mono < 0 || !token_.Get(wall, static_cast<std::uint64_t>(mono), token))
        return Error::Unauthenticated;
    header = "Authorization: Bearer " + token;
    return Error::Ok;
}

Error Backend::Stat(std::string_view bucket, std::string_view key, ObjectMetadata &metadata) {
    if (!ValidKey(key.data(), key.size()))
        return Error::InvalidArgument;
    HttpRequest req;
    req.url = "https://storage.googleapis.com" + ObjectPath(bucket, key);
    req.max_response = 65536;
    std::string auth;
    Error e = Authorize(auth);
    if (e != Error::Ok)
        return e;
    req.headers.push_back(auth);
    HttpResponse response;
    if (!HttpPerform(req, response))
        return Error::Unavailable;
    e = Status(response.status);
    if (e != Error::Ok)
        return e;
    if (!ParseMetadata(response.body.data(), response.body.size(), metadata) || metadata.name != key)
        return Error::Internal;
    return Error::Ok;
}

Error Backend::Read(std::string_view bucket, std::string_view key, std::string_view revision,
                    std::uint64_t offset, std::uint32_t length, std::string &bytes) {
    if (!ValidKey(key.data(), key.size()) || !ValidGeneration(revision) || !length || length > MaxBlock ||
        offset > std::numeric_limits<std::uint64_t>::max() - (length - 1))
        return Error::InvalidArgument;
    HttpRequest req;
    req.url = "https://storage.googleapis.com" + ObjectPath(bucket, key) +
              "?alt=media&ifGenerationMatch=" + std::string(revision);
    req.max_response = length;
    req.headers.push_back("Range: bytes=" + std::to_string(offset) + "-" +
                          std::to_string(offset + length - 1));
    std::string auth;
    Error e = Authorize(auth);
    if (e != Error::Ok)
        return e;
    req.headers.push_back(auth);
    HttpResponse response;
    if (!HttpPerform(req, response))
        return Error::Unavailable;
    e = Status(response.status);
    if (e != Error::Ok)
        return e;
    if (response.status != 206)
        return Error::Internal;
    bytes = std::move(response.body);
    return Error::Ok;
}

Error Backend::BeginUpload(std::string_view bucket, std::string_view key, std::string_view content_type,
                           std::uint64_t size, WriteCondition condition, std::string_view revision,
                           std::string &session) {
    if (!ValidKey(key.data(), key.size()) || size > MaxObjectBytes || content_type.size() > MaxContentType ||
        !ValidUtf8(content_type.data(), content_type.size()) ||
        content_type.find_first_of("\r\n") != std::string_view::npos ||
        (condition == WriteCondition::MatchRevision && !ValidGeneration(revision)) ||
        (condition != WriteCondition::Replace && condition != WriteCondition::CreateOnly &&
         condition != WriteCondition::MatchRevision))
        return Error::InvalidArgument;
    auto path = UploadPath(bucket, key, condition, revision);
    if (path.empty())
        return Error::InvalidArgument;
    HttpRequest req;
    req.url = "https://storage.googleapis.com" + path;
    req.method = "POST";
    req.max_response = 65536;
    req.headers.push_back("X-Upload-Content-Length: " + std::to_string(size));
    req.headers.push_back("X-Upload-Content-Type: " + (content_type.empty()
                                                           ? std::string("application/octet-stream")
                                                           : std::string(content_type)));
    req.headers.push_back("Content-Length: 0");
    std::string auth;
    auto e = Authorize(auth);
    if (e != Error::Ok)
        return e;
    req.headers.push_back(auth);
    HttpResponse response;
    if (!HttpPerform(req, response))
        return Error::Unavailable;
    e = Status(response.status);
    if (e != Error::Ok)
        return e;
    std::string location;
    for (const auto &line : response.headers) {
        if (line.size() < 9)
            continue;
        const char *name = "location:";
        bool match = true;
        for (size_t i = 0; i < 9; ++i) {
            char c = line[i];
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
            if (c != name[i])
                match = false;
        }
        if (!match)
            continue;
        if (!location.empty())
            return Error::Internal;
        auto start = line.find_first_not_of(" \t", 9);
        auto end = line.find_last_not_of(" \t\r\n");
        if (start == std::string::npos || end < start)
            return Error::Internal;
        location = line.substr(start, end - start + 1);
    }
    constexpr std::string_view allowed = "https://storage.googleapis.com/upload/storage/v1/";
    if (location.size() > 4096 || location.compare(0, allowed.size(), allowed) != 0 ||
        location.find_first_of("\r\n#") != std::string::npos)
        return Error::Internal;
    session = std::move(location);
    return Error::Ok;
}

Error Backend::UploadChunk(std::string_view session, std::uint64_t offset, std::uint64_t total,
                           std::string_view data, bool final, ObjectMetadata &metadata) {
    constexpr std::string_view allowed = "https://storage.googleapis.com/upload/storage/v1/";
    if (session.substr(0, allowed.size()) != allowed || data.size() > 256 * 1024 || offset > total ||
        data.size() > total - offset || (final && offset + data.size() != total) ||
        (!final && (data.size() != 256 * 1024 || offset + data.size() >= total)))
        return Error::InvalidArgument;
    HttpRequest req;
    req.url.assign(session);
    req.method = "PUT";
    req.body.assign(data.data(), data.size());
    req.max_response = 65536;
    if (data.empty())
        req.headers.push_back("Content-Range: bytes */0");
    else
        req.headers.push_back("Content-Range: bytes " + std::to_string(offset) + "-" +
                              std::to_string(offset + data.size() - 1) + "/" + std::to_string(total));
    req.headers.push_back("Content-Type: application/octet-stream");
    std::string auth;
    auto e = Authorize(auth);
    if (e != Error::Ok)
        return e;
    req.headers.push_back(auth);
    HttpResponse response;
    if (!HttpPerform(req, response))
        return Error::OutcomeUnknown;
    if (!final) {
        if (response.status != 308)
            return response.status >= 200 && response.status < 300 ? Error::OutcomeUnknown
                                                                   : Status(response.status);
        std::string expected = "bytes=0-" + std::to_string(offset + data.size() - 1);
        unsigned matches = 0;
        for (const auto &line : response.headers) {
            if (line.size() < 6)
                continue;
            const char *name = "range:";
            bool match = true;
            for (size_t i = 0; i < 6; ++i) {
                char c = line[i];
                if (c >= 'A' && c <= 'Z')
                    c += 'a' - 'A';
                if (c != name[i])
                    match = false;
            }
            if (!match)
                continue;
            auto begin = line.find_first_not_of(" \t", 6), end = line.find_last_not_of(" \t\r\n");
            if (begin == std::string::npos || end < begin || line.substr(begin, end - begin + 1) != expected)
                return Error::OutcomeUnknown;
            ++matches;
        }
        return matches == 1 ? Error::Ok : Error::OutcomeUnknown;
    }
    e = Status(response.status);
    if (e != Error::Ok)
        return e;
    if (!ParseMetadata(response.body.data(), response.body.size(), metadata))
        return Error::OutcomeUnknown;
    return Error::Ok;
}

Error Backend::Delete(std::string_view bucket, std::string_view key, std::string_view revision) {
    if (!ValidKey(key.data(), key.size()) || (!revision.empty() && !ValidGeneration(revision)))
        return Error::InvalidArgument;
    HttpRequest req;
    req.url = "https://storage.googleapis.com" + ObjectPath(bucket, key);
    if (!revision.empty())
        req.url += "?ifGenerationMatch=" + std::string(revision);
    req.method = "DELETE";
    req.max_response = 65536;
    std::string auth;
    Error e = Authorize(auth);
    if (e != Error::Ok)
        return e;
    req.headers.push_back(auth);
    HttpResponse response;
    if (!HttpPerform(req, response))
        return Error::OutcomeUnknown;
    return Status(response.status);
}
} // namespace bucket::gcs
