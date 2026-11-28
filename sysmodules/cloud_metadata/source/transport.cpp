#include "transport.hpp"
#include <switch.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cctype>
#include <cstdlib>

namespace cloud_metadata {

namespace {
constexpr u64 RequestTimeoutMs = 5000;
constexpr u64 ConnectTimeoutMs = 2000;
constexpr size_t MaxHeaderBytes = 16384;

u64 MonotonicMilliseconds() {
    return armTicksToNs(armGetSystemTick()) / 1000000;
}

bool WaitForSocket(int fd, short events, u64 deadline) {
    auto now = MonotonicMilliseconds();
    if (now >= deadline)
        return false;
    pollfd p{fd, events, 0};
    return poll(&p, 1, static_cast<int>(deadline - now)) > 0 && (p.revents & events);
}

std::string ToLowerAscii(std::string s) {
    for (char &c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
} // namespace

bool Request(const char *method, const std::string &path, const std::vector<std::string> &headers, size_t max,
             Response &out) {
    out = {};
    if (path.empty() || path[0] != '/' || path.find_first_of("\r\n") != std::string::npos || max > 16384)
        return false;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    bool ok = false;
    do {
        if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
            break;
        sockaddr_in address{};
        address.sin_family = AF_INET;
#ifdef CLOUD_METADATA_TEST_HTTP
        address.sin_port = htons(18766);
        inet_pton(AF_INET, "10.0.2.2", &address.sin_addr);
#else
        address.sin_port = htons(80);
        inet_pton(AF_INET, "169.254.169.254", &address.sin_addr);
#endif
        const auto deadline = MonotonicMilliseconds() + RequestTimeoutMs;
        int rc = connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address));
        if (rc < 0 && errno != EINPROGRESS && errno != EWOULDBLOCK)
            break;
        if (rc < 0) {
            if (!WaitForSocket(fd, POLLOUT, MonotonicMilliseconds() + ConnectTimeoutMs))
                break;
            int error = 0;
            socklen_t n = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &n) < 0 || error)
                break;
        }
        std::string request =
            std::string(method) + " " + path + " HTTP/1.1\r\nHost: 169.254.169.254\r\nConnection: close\r\n";
        bool valid = true;
        for (const auto &h : headers) {
            if (h.find_first_of("\r\n") != std::string::npos) {
                valid = false;
                break;
            }
            request += h + "\r\n";
        }
        if (!valid)
            break;
        request += "\r\n";
        size_t sent = 0;
        while (sent < request.size()) {
            if (!WaitForSocket(fd, POLLOUT, deadline)) {
                valid = false;
                break;
            }
            auto n = send(fd, request.data() + sent, request.size() - sent, 0);
            if (n <= 0) {
                if (n < 0 && (errno == EAGAIN || errno == EINTR))
                    continue;
                valid = false;
                break;
            }
            sent += n;
        }
        if (!valid)
            break;
        // Buffer a bounded response before validating its framing.
        std::string wire;
        char buffer[4096];
        while (true) {
            if (!WaitForSocket(fd, POLLIN, deadline)) {
                valid = false;
                break;
            }
            auto n = recv(fd, buffer, sizeof(buffer), 0);
            if (n == 0)
                break;
            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR)
                    continue;
                valid = false;
                break;
            }
            if (wire.size() + n > max + 32768) {
                valid = false;
                break;
            }
            wire.append(buffer, n);
        }
        if (!valid)
            break;
        auto split = wire.find("\r\n\r\n");
        if (split == std::string::npos || split > MaxHeaderBytes)
            break;
        auto first = wire.find("\r\n");
        if (first == std::string::npos || first < 12 || wire.compare(0, 5, "HTTP/") != 0)
            break;
        auto space = wire.find(' ');
        if (space == std::string::npos || space + 4 > first)
            break;
        if (!std::isdigit(wire[space + 1]) || !std::isdigit(wire[space + 2]) ||
            !std::isdigit(wire[space + 3]))
            break;
        out.status = (wire[space + 1] - '0') * 100 + (wire[space + 2] - '0') * 10 + wire[space + 3] - '0';
        size_t at = first + 2, content_length = 0;
        bool length_seen = false, chunked = false;
        while (at < split) {
            auto end = wire.find("\r\n", at);
            if (end == std::string::npos || end > split) {
                valid = false;
                break;
            }
            auto line = wire.substr(at, end - at);
            auto colon = line.find(':');
            if (colon == std::string::npos) {
                valid = false;
                break;
            }
            auto name = ToLowerAscii(line.substr(0, colon));
            auto v = line.find_first_not_of(" \t", colon + 1);
            auto value = v == std::string::npos ? std::string() : line.substr(v);
            if (name == "content-length") {
                if (length_seen || value.empty()) {
                    valid = false;
                    break;
                }
                length_seen = true;
                for (char c : value) {
                    if (c < '0' || c > '9' || content_length > (max - (c - '0')) / 10) {
                        valid = false;
                        break;
                    }
                    content_length = content_length * 10 + (c - '0');
                }
            }
            if (name == "transfer-encoding") {
                if (ToLowerAscii(value) != "chunked" || chunked) {
                    valid = false;
                    break;
                }
                chunked = true;
            }
            out.headers.push_back(line);
            at = end + 2;
        }
        if (!valid || (chunked && length_seen))
            break;
        auto body = wire.substr(split + 4);
        // Reject ambiguous framing and decode chunks without returning partial data.
        if (chunked) {
            size_t p = 0;
            while (true) {
                auto end = body.find("\r\n", p);
                if (end == std::string::npos || end == p || end - p > 8) {
                    valid = false;
                    break;
                }
                size_t size = 0;
                for (size_t i = p; i < end; ++i) {
                    char c = body[i];
                    unsigned d;
                    if (c >= '0' && c <= '9')
                        d = c - '0';
                    else if (c >= 'a' && c <= 'f')
                        d = c - 'a' + 10;
                    else if (c >= 'A' && c <= 'F')
                        d = c - 'A' + 10;
                    else {
                        valid = false;
                        break;
                    }
                    if (size > (max - d) / 16) {
                        valid = false;
                        break;
                    }
                    size = size * 16 + d;
                }
                if (!valid)
                    break;
                p = end + 2;
                if (!size) {
                    if (body.substr(p) != "\r\n")
                        valid = false;
                    break;
                }
                if (size > body.size() - p || size > max - out.body.size() || body.size() - p - size < 2 ||
                    body.compare(p + size, 2, "\r\n")) {
                    valid = false;
                    break;
                }
                out.body.append(body, p, size);
                p += size + 2;
            }
        } else {
            if ((length_seen && content_length != body.size()) || body.size() > max)
                break;
            out.body = std::move(body);
        }
        ok = valid;
    } while (false);
    close(fd);
    if (!ok)
        out = {};
    return ok;
}

bool HasGoogleFlavor(const Response &r) {
    unsigned found = 0;
    for (auto line : r.headers) {
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        auto colon = line.find(':');
        if (colon == std::string::npos)
            continue;
        if (ToLowerAscii(line.substr(0, colon)) != "metadata-flavor")
            continue;
        auto start = line.find_first_not_of(" \t", colon + 1);
        if (start == std::string::npos || line.substr(start) != "Google")
            return false;
        ++found;
    }
    return found == 1;
}
} // namespace cloud_metadata
