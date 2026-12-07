#include "s3_backend.hpp"
#include "gcs_request.hpp"
#include "presign.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cloud_metadata/aws_signing.hpp>
#include <cloud_metadata/client.hpp>
#include <ctime>
#include <rapidjson/document.h>
#include <switch.h>

namespace bucket::s3 {
namespace {
std::string Encode(std::string_view s) {
    return gcs::EncodeComponent(s);
}

bool Revision(std::string_view s) {
    if (s.size() < 3 || s.size() > MaxRevision || s.front() != '"' || s.back() != '"')
        return false;
    for (size_t i = 1; i + 1 < s.size(); ++i)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') || s[i] == '-'))
            return false;
    return true;
}

std::string Header(const HttpResponse &r, std::string name) {
    std::string value;
    for (auto line : r.headers) {
        auto pos = line.find(':');
        if (pos == std::string::npos)
            continue;
        auto key = line.substr(0, pos);
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
        if (key != name)
            continue;
        if (!value.empty())
            return {};
        auto a = line.find_first_not_of(" \t", pos + 1), b = line.find_last_not_of(" \t\r\n");
        if (a != std::string::npos && b >= a)
            value = line.substr(a, b - a + 1);
    }
    return value;
}

// Only consume bounded scalar XML elements. Reject declarations/entities
// outside the five XML escapes.
bool Element(std::string_view xml, std::string_view name, std::string &value) {
    std::string open = "<" + std::string(name) + ">", close = "</" + std::string(name) + ">";
    auto a = xml.find(open);
    if (a == xml.npos)
        return false;
    a += open.size();
    auto b = xml.find(close, a);
    if (b == xml.npos || xml.find(open, b) != xml.npos)
        return false;
    value.clear();
    auto raw = xml.substr(a, b - a);
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '<')
            return false;
        if (raw[i] != '&') {
            value += raw[i];
            continue;
        }
        bool found = false;
        for (auto pair :
             {std::pair{"&amp;", '&'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&lt;", '<'}, {"&gt;", '>'}}) {
            std::string_view entity(pair.first);
            if (raw.substr(i, entity.size()) == entity) {
                value += pair.second;
                i += entity.size() - 1;
                found = true;
                break;
            }
        }
        if (!found)
            return false;
    }
    return ValidUtf8(value.data(), value.size());
}

std::string Xml(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '&')
            out += "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (c == '"')
            out += "&quot;";
        else
            out += c;
    }
    return out;
}

bool Number(std::string_view s, std::uint64_t &n) {
    auto r = std::from_chars(s.data(), s.data() + s.size(), n);
    return !s.empty() && r.ec == std::errc{} && r.ptr == s.data() + s.size();
}

Error SigningTime(std::string &stamp) {
    // SigV4 timestamps use the synchronized UTC clock.
    u64 wall = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) || wall < 1577836800 ||
        wall > INT64_MAX)
        return Error::Unauthenticated;
    return FormatSigningTime(wall, stamp) ? Error::Ok : Error::Unauthenticated;
}

std::string Host(std::string_view bucket, const std::string &region) {
    return std::string(bucket) + ".s3." + region +
           (region.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com");
}

Error Status(long s) {
    if (s == 200 || s == 201 || s == 204 || s == 206)
        return Error::Ok;
    switch (s) {
    case 401:
        return Error::Unauthenticated;
    case 403:
        return Error::AccessDenied;
    case 404:
        return Error::NotFound;
    case 409:
    case 412:
        return Error::PreconditionFailed;
    case 429:
    case 503:
        return Error::ResourceExhausted;
    default:
        return s >= 500 ? Error::Unavailable : Error::Internal;
    }
}
} // namespace

Error Backend::GetCredentials(Credentials &credentials, std::uint32_t *remaining) {
    if (remaining)
        *remaining = MaxPresignSeconds;
    if (!metadata_) {
        if (!ValidCredentials(credentials_))
            return Error::Unauthenticated;
        credentials = credentials_;
        return Error::Ok;
    }

    Service service{};
    if (R_FAILED(cloud_metadata::client::ConnectAuth(service)))
        return Error::Unavailable;
    std::array<char, 16384> buffer{};
    cloud_metadata::Output output{};
    auto rc = cloud_metadata::client::GetAwsCredentials(service, buffer.data(), buffer.size(), output);
    serviceClose(&service);
    if (R_FAILED(rc) || output.status || !output.extra || !output.bytes_written ||
        output.bytes_written > buffer.size())
        return Error::Unauthenticated;

    if (remaining)
        *remaining = output.extra;
    rapidjson::Document doc;
    doc.Parse(buffer.data(), output.bytes_written);
    if (doc.HasParseError() || !doc.IsObject())
        return Error::Unauthenticated;
    for (auto name : {"AccessKeyId", "SecretAccessKey", "Token"}) {
        if (!doc.HasMember(name) || !doc[name].IsString() || !doc[name].GetStringLength())
            return Error::Unauthenticated;
        for (auto a = doc.MemberBegin(); a != doc.MemberEnd(); ++a)
            for (auto b = doc.MemberBegin(); b != a; ++b)
                if (a->name == b->name)
                    return Error::Unauthenticated;
        auto &v = doc[name];
        for (size_t i = 0; i < v.GetStringLength(); ++i)
            if (v.GetString()[i] <= 32 || v.GetString()[i] >= 127)
                return Error::Unauthenticated;
    }

    credentials = {std::string(doc["AccessKeyId"].GetString(), doc["AccessKeyId"].GetStringLength()),
                   std::string(doc["SecretAccessKey"].GetString(), doc["SecretAccessKey"].GetStringLength()),
                   std::string(doc["Token"].GetString(), doc["Token"].GetStringLength())};
    for (volatile char &c : buffer)
        c = 0;
    return ValidCredentials(credentials) ? Error::Ok : Error::Unauthenticated;
}

Error Backend::Request(std::string_view bucket, std::string_view key, std::string_view method,
                       std::string_view query, std::string_view body, std::vector<std::string> headers,
                       HttpResponse &response, size_t limit) {
    Credentials credentials;
    auto error = GetCredentials(credentials);
    if (error != Error::Ok)
        return error;

    std::string stamp;
    if ((error = SigningTime(stamp)) != Error::Ok)
        return error;

    unsigned char digest[32];
    sha256CalculateHash(digest, body.data(), body.size());
    std::string hash;
    const char *hex = "0123456789abcdef";
    for (auto c : digest) {
        hash += hex[c >> 4];
        hash += hex[c & 15];
    }

    // Canonical headers and their names must have the same sorted order.
    const auto host = Host(bucket, region_);
    const auto &token = credentials.session_token;
    std::string canonical_headers =
        "host:" + host + "\nx-amz-content-sha256:" + hash + "\nx-amz-date:" + stamp + "\n";
    std::string signed_headers = "host;x-amz-content-sha256;x-amz-date";
    if (!token.empty()) {
        canonical_headers += "x-amz-security-token:" + token + "\n";
        signed_headers += ";x-amz-security-token";
    }
    auto path = gcs::EncodeObjectPath(key);
    std::string canonical = std::string(method) + "\n" + path + "\n" + std::string(query) + "\n" +
                            canonical_headers + "\n" + signed_headers + "\n" + hash;
    std::string auth;
    if (!cloud_metadata::client::SignAwsV4(credentials.access_key_id, credentials.secret_access_key, stamp,
                                           region_, "s3", canonical, signed_headers, auth))
        return Error::Unauthenticated;

    HttpRequest req;
    req.url = "https://" + host + path + (query.empty() ? "" : "?" + std::string(query));
    req.method = method;
    req.body = body;
    req.max_response = limit;
    req.headers = std::move(headers);
    for (auto h : {"Host: " + host, "x-amz-content-sha256: " + hash, "x-amz-date: " + std::string(stamp),
                   "Authorization: " + auth})
        req.headers.push_back(std::move(h));
    if (!token.empty())
        req.headers.push_back("x-amz-security-token: " + token);

    if (!HttpPerform(req, response))
        return method == "GET" || method == "HEAD" ? Error::Unavailable : Error::OutcomeUnknown;
    if (response.status >= 500 && method != "GET" && method != "HEAD")
        return Error::OutcomeUnknown;
    return Status(response.status);
}

Error Backend::Presign(std::string_view bucket, std::string_view key, std::string_view,
                       std::uint32_t expires_in, bool upload, bool allow_overwrite,
                       gcs::SignedRequest &result) {
    if (!ValidPresignKey(key))
        return Error::InvalidArgument;
    Credentials credentials;
    std::uint32_t remaining;
    auto error = GetCredentials(credentials, &remaining);
    if (error != Error::Ok)
        return error;

    std::string stamp;
    if ((error = SigningTime(stamp)) != Error::Ok)
        return error;
    const auto host = Host(bucket, region_);
    const auto path = gcs::EncodeObjectPath(key);
    const bool create_only = upload && !allow_overwrite;
    const std::string_view header = create_only ? "if-none-match: *" : "";
    const std::string headers = "host:" + host + (create_only ? "\nif-none-match:*\n" : "\n");
    const std::string_view names = create_only ? "host;if-none-match" : "host";
    const auto scope = stamp.substr(0, 8) + "/" + region_ + "/s3/aws4_request";
    auto query = "X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=" +
                 Encode(credentials.access_key_id + "/" + scope) + "&X-Amz-Date=" + stamp +
                 "&X-Amz-Expires=" + std::to_string(std::min(expires_in, remaining));
    if (!credentials.session_token.empty())
        query += "&X-Amz-Security-Token=" + Encode(credentials.session_token);
    query += "&X-Amz-SignedHeaders=" + Encode(names);

    const auto canonical = CanonicalSignedRequest(upload, path, query, headers, names);
    std::string signature;
    if (!cloud_metadata::client::SignAwsV4Query(credentials.access_key_id, credentials.secret_access_key,
                                                stamp, region_, "s3", canonical, names, signature))
        return Error::Unauthenticated;
    result = {"https://" + host + path + "?" + query + "&X-Amz-Signature=" + signature, std::string(header)};
    return Error::Ok;
}

Error Backend::Stat(std::string_view bucket, std::string_view key, gcs::ObjectMetadata &m) {
    if (!ValidKey(key.data(), key.size()))
        return Error::InvalidArgument;
    HttpResponse r;
    auto e = Request(bucket, key, "HEAD", "", "", {}, r);
    if (e != Error::Ok)
        return e;
    gcs::ObjectMetadata result;
    result.name = key;
    result.revision = Header(r, "etag");
    result.content_type = Header(r, "content-type");
    if (!Revision(result.revision) || !Number(Header(r, "content-length"), result.size) ||
        result.content_type.size() > MaxContentType)
        return Error::Internal;
    m = std::move(result);
    return Error::Ok;
}

Error Backend::Read(std::string_view bucket, std::string_view key, std::string_view revision,
                    std::uint64_t offset, std::uint32_t length, std::string &bytes) {
    if (!ValidKey(key.data(), key.size()) || !Revision(revision) || !length || length > MaxBlock ||
        offset > UINT64_MAX - length)
        return Error::InvalidArgument;
    HttpResponse r;
    auto e = Request(bucket, key, "GET", "", "",
                     {"If-Match: " + std::string(revision),
                      "Range: bytes=" + std::to_string(offset) + "-" + std::to_string(offset + length - 1)},
                     r, length);
    if (e != Error::Ok)
        return e;
    if (r.status != 206 || Header(r, "etag") != revision || r.body.size() != length)
        return Error::PreconditionFailed;
    bytes = std::move(r.body);
    return Error::Ok;
}

Error Backend::Delete(std::string_view bucket, std::string_view key, std::string_view revision) {
    if (!ValidKey(key.data(), key.size()) || (!revision.empty() && !Revision(revision)))
        return Error::InvalidArgument;
    HttpResponse r;
    std::vector<std::string> h;
    if (!revision.empty())
        h.push_back("If-Match: " + std::string(revision));
    return Request(bucket, key, "DELETE", "", "", std::move(h), r);
}

Error Backend::BeginUpload(std::string_view bucket, std::string_view key, std::string_view type,
                           std::uint64_t size, WriteCondition condition, std::string_view revision,
                           std::string &session) {
    if (condition != WriteCondition::Replace && condition != WriteCondition::CreateOnly &&
        condition != WriteCondition::MatchRevision)
        return Error::InvalidArgument;
    if (size > 8ULL * 1024 * 1024 * 10000)
        return Error::Unsupported;
    if (!ValidKey(key.data(), key.size()) || type.size() > MaxContentType ||
        !ValidUtf8(type.data(), type.size()) || type.find_first_of("\r\n") != type.npos ||
        (condition == WriteCondition::MatchRevision && !Revision(revision)))
        return Error::InvalidArgument;

    // The server admits one writer globally. Discard abandoned local state.
    uploads_.clear();
    Upload u;
    u.bucket = bucket;
    u.key = key;
    u.type = type;
    u.size = size;
    u.condition = condition;
    u.revision = revision;
    if (size) {
        HttpResponse r;
        auto e = Request(
            bucket, key, "POST", "uploads=", "",
            {"Content-Type: " + (type.empty() ? std::string("application/octet-stream") : std::string(type))},
            r);
        if (e != Error::Ok)
            return e;
        if (!Element(r.body, "UploadId", u.id) || u.id.empty() || u.id.size() > 2048)
            return Error::Internal;
    }
    session = std::to_string(++sequence_);
    uploads_.emplace(session, std::move(u));
    return Error::Ok;
}

Error Backend::UploadChunk(std::string_view session, std::uint64_t offset, std::uint64_t total,
                           std::string_view data, bool final, gcs::ObjectMetadata &metadata) {
    auto it = uploads_.find(std::string(session));
    if (it == uploads_.end())
        return Error::InvalidArgument;
    auto &u = it->second;
    if (offset != u.received || total != u.size || offset > total || data.size() > total - offset ||
        (final && offset + data.size() != total))
        return Error::InvalidArgument;

    u.pending += data;
    u.received += data.size();

    std::vector<std::string> conditions;
    if (u.condition == WriteCondition::CreateOnly)
        conditions.push_back("If-None-Match: *");
    if (u.condition == WriteCondition::MatchRevision)
        conditions.push_back("If-Match: " + u.revision);

    HttpResponse r;
    Error e = Error::Ok;
    if (u.size && (u.pending.size() >= 8 * 1024 * 1024 || final)) {
        auto query = "partNumber=" + std::to_string(u.parts.size() + 1) + "&uploadId=" + Encode(u.id);
        e = Request(u.bucket, u.key, "PUT", query, u.pending, {}, r);
        if (e == Error::Ok) {
            auto etag = Header(r, "etag");
            if (!Revision(etag))
                e = Error::Internal;
            else {
                u.parts.push_back(etag);
                u.pending.clear();
            }
        }
    }

    if (e == Error::Ok && final) {
        if (!u.size) {
            conditions.push_back("Content-Type: " +
                                 (u.type.empty() ? std::string("application/octet-stream") : u.type));
            e = Request(u.bucket, u.key, "PUT", "", "", conditions, r);
        } else {
            std::string xml = "<CompleteMultipartUpload>";
            for (size_t i = 0; i < u.parts.size(); ++i)
                xml += "<Part><PartNumber>" + std::to_string(i + 1) + "</PartNumber><ETag>" +
                       Xml(u.parts[i]) + "</ETag></Part>";
            xml += "</CompleteMultipartUpload>";
            conditions.push_back("Content-Type: application/xml");
            e = Request(u.bucket, u.key, "POST", "uploadId=" + Encode(u.id), xml, conditions, r);
        }
        if (e == Error::Ok) {
            std::string etag = Header(r, "etag");
            if (u.size && (!Element(r.body, "ETag", etag) || r.body.find("<Error>") != r.body.npos))
                e = Error::OutcomeUnknown;
            if (!Revision(etag))
                e = Error::OutcomeUnknown;
            if (e == Error::Ok)
                metadata = {u.key, u.type, etag, u.size};
        }
    }

    if (e != Error::Ok || final)
        uploads_.erase(it);
    return e;
}

Error Backend::List(std::string_view bucket, std::string_view prefix, std::string_view token,
                    std::uint32_t limit, std::vector<gcs::ObjectMetadata> &objects, std::string &next) {
    if (!ValidKey(prefix.data(), prefix.size(), true) || !ValidUtf8(token.data(), token.size()) || !limit ||
        limit > MaxListEntries || token.size() > MaxContinuation)
        return Error::InvalidArgument;
    std::string query = token.empty() ? "" : "continuation-token=" + Encode(token) + "&";
    query += "list-type=2&max-keys=" + std::to_string(limit) + "&prefix=" + Encode(prefix);
    HttpResponse r;
    auto e = Request(bucket, "", "GET", query, "", {}, r);
    if (e != Error::Ok)
        return e;
    if (r.body.find("<!") != r.body.npos || r.body.find("<ListBucketResult") == r.body.npos)
        return Error::Internal;

    std::vector<gcs::ObjectMetadata> result;
    size_t pos = 0;
    while ((pos = r.body.find("<Contents>", pos)) != r.body.npos) {
        auto end = r.body.find("</Contents>", pos);
        if (end == r.body.npos)
            return Error::Internal;
        auto item = std::string_view(r.body).substr(pos, end - pos);
        gcs::ObjectMetadata m;
        std::string size;
        if (!Element(item, "Key", m.name) || !ValidKey(m.name.data(), m.name.size()) ||
            m.name.compare(0, prefix.size(), prefix) || !Element(item, "ETag", m.revision) ||
            !Revision(m.revision) || !Element(item, "Size", size) || !Number(size, m.size))
            return Error::Internal;
        result.push_back(std::move(m));
        if (result.size() > limit)
            return Error::Internal;
        pos = end + 11;
    }

    std::string truncated, continuation;
    if (!Element(r.body, "IsTruncated", truncated) || (truncated != "true" && truncated != "false"))
        return Error::Internal;
    if (truncated == "true" && (!Element(r.body, "NextContinuationToken", continuation) ||
                                continuation.empty() || continuation.size() > MaxContinuation))
        return Error::Internal;
    objects = std::move(result);
    next = std::move(continuation);
    return Error::Ok;
}
} // namespace bucket::s3
