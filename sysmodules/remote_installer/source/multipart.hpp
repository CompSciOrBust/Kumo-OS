#pragma once

#include <agw/headers.hpp>
#include <cstdio>
#include <string>
#include <string_view>

namespace remote_installer {

inline std::string_view Trim(std::string_view value) {
    const auto start = value.find_first_not_of(" \t");
    if (start == value.npos)
        return {};
    return value.substr(start, value.find_last_not_of(" \t") - start + 1);
}

inline std::string_view Parameter(std::string_view value, std::string_view name) {
    while (value.find(';') != value.npos) {
        value.remove_prefix(value.find(';') + 1);
        auto parameter = Trim(value.substr(0, value.find(';')));
        auto equal = parameter.find('=');
        if (equal != parameter.npos && Trim(parameter.substr(0, equal)) == name) {
            auto result = Trim(parameter.substr(equal + 1));
            if (result.size() >= 2 && result.front() == '"' && result.back() == '"')
                result = result.substr(1, result.size() - 2);
            return result;
        }
    }
    return {};
}

class Multipart {
public:
    Multipart(std::string_view boundary, const std::string &program, const std::string &meta, size_t limit)
        : program_path_(program), meta_path_(meta), limit_(limit), opening_("--" + std::string(boundary) + "\r\n"),
          delimiter_("\r\n--" + std::string(boundary)) {}
    ~Multipart() {
        if (file_)
            std::fclose(file_);
    }

    int Feed(std::string_view chunk, bool end) {
        pending_.append(chunk);
        for (;;) {
            switch (phase_) {
            case Phase::Opening:
                if (pending_.size() < opening_.size())
                    return end ? 400 : 0;
                if (!pending_.starts_with(opening_))
                    return 400;
                pending_.erase(0, opening_.size());
                phase_ = Phase::Headers;
                break;
            case Phase::Headers: {
                const auto split = pending_.find("\r\n\r\n");
                if (split == pending_.npos)
                    return end || pending_.size() > 8192 ? 400 : 0;
                if (split > 8192)
                    return 400;
                const int status = OpenPart(std::string_view(pending_).substr(0, split));
                if (status)
                    return status;
                pending_.erase(0, split + 4);
                phase_ = Phase::Data;
                break;
            }
            case Phase::Data: {
                const auto split = pending_.find(delimiter_);
                if (split == pending_.npos) {
                    if (end)
                        return 400;
                    const auto retain = delimiter_.size() - 1;
                    return pending_.size() > retain ? Write(pending_.size() - retain) : 0;
                }
                const auto suffix = split + delimiter_.size();
                if (pending_.size() < suffix + 2)
                    return end ? 400 : Write(split);
                const auto tail = std::string_view(pending_).substr(suffix, 2);
                if (tail != "--" && tail != "\r\n") {
                    const int status = Write(split + 2);
                    if (status)
                        return status;
                    break;
                }
                const bool final = tail == "--";
                const int status = Write(split);
                if (status)
                    return status;
                const int closed = std::fclose(file_);
                file_ = nullptr;
                if (closed)
                    return 507;
                pending_.erase(0, delimiter_.size() + 2);
                phase_ = final ? Phase::Done : Phase::Headers;
                break;
            }
            case Phase::Done:
                if (pending_.size() > 2 || !std::string_view("\r\n").starts_with(pending_))
                    return 400;
                if (end && (!(program_ && meta_) || pending_.size() == 1))
                    return 400;
                return 0;
            }
        }
    }

private:
    enum class Phase { Opening, Headers, Data, Done };

    int OpenPart(std::string_view headers) {
        std::string_view name;
        while (!headers.empty()) {
            const auto line_end = headers.find("\r\n");
            const auto line = headers.substr(0, line_end);
            const auto colon = line.find(':');
            if (colon == line.npos)
                return 400;
            if (agw::sdk::HeaderNameEquals(line.substr(0, colon), "Content-Disposition")) {
                const auto value = Trim(line.substr(colon + 1));
                if (!name.empty() || Trim(value.substr(0, value.find(';'))) != "form-data")
                    return 400;
                name = Parameter(value, "name");
                if (name.empty())
                    return 400;
            }
            headers = line_end == headers.npos ? std::string_view{} : headers.substr(line_end + 2);
        }
        const char *path{};
        if (name == "program" && !program_) {
            program_ = true;
            path = program_path_.c_str();
        } else if (name == "meta" && !meta_) {
            meta_ = true;
            path = meta_path_.c_str();
        } else {
            return 400;
        }
        bytes_ = 0;
        file_ = std::fopen(path, "wb");
        return file_ ? 0 : 507;
    }

    int Write(size_t count) {
        if (count > limit_ - bytes_)
            return 413;
        if (count && std::fwrite(pending_.data(), 1, count, file_) != count)
            return 507;
        bytes_ += count;
        pending_.erase(0, count);
        return 0;
    }

    const std::string &program_path_;
    const std::string &meta_path_;
    size_t limit_;
    std::string opening_;
    std::string delimiter_;
    std::string pending_;
    FILE *file_{};
    size_t bytes_{};
    Phase phase_ = Phase::Opening;
    bool program_{};
    bool meta_{};
};

} // namespace remote_installer
