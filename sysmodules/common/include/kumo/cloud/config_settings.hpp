#pragma once

#include <cloud_metadata/protocol.hpp>
#include <rapidjson/document.h>

#include <functional>
#include <map>
#include <string>
#include <utility>

namespace kumo::cloud {

class ConfigSettings {
  public:
    using ReadSetting = std::function<bool(std::string_view, std::string &)>;

    explicit ConfigSettings(ReadSetting read) : read_(std::move(read)) {}

    bool Resolve(rapidjson::Document &document) {
        values_.clear();
        error_.clear();
        remaining_bytes_ = 64 * 1024;
        return ResolveValue(document, document.GetAllocator(), "", 0);
    }

    const std::string &Error() const { return error_; }

  private:
    // JSON Pointer syntax. Limit and sanitize paths used in startup diagnostics.
    static std::string ChildPath(const std::string &path, std::string_view name) {
        constexpr std::size_t MaxBytes = 256;
        auto result = path;
        if (result.size() >= MaxBytes)
            return result;
        result += '/';
        for (unsigned char ch : name) {
            if (result.size() + 2 > MaxBytes)
                break;
            if (ch == '~')
                result += "~0";
            else if (ch == '/')
                result += "~1";
            else
                result += ch < 32 || ch >= 127 ? '?' : static_cast<char>(ch);
        }
        return result;
    }

    bool ResolveReference(rapidjson::Value &value, rapidjson::Document::AllocatorType &allocator,
                          std::string_view key, const std::string &path) {
        if (!cloud_metadata::ValidSettingKey(key)) {
            error_ = "invalid setting name at " + path;
            return false;
        }
        auto [entry, inserted] = values_.try_emplace(std::string(key));
        auto &replacement = entry->second;
        if (inserted && (!read_(key, replacement) ||
                         replacement.size() > cloud_metadata::MaxSettingValueBytes ||
                         replacement.find('\0') != replacement.npos)) {
            error_ = "setting " + std::string(key) + " unavailable at " + path;
            return false;
        }
        if (replacement.size() > remaining_bytes_) {
            error_ = "resolved setting values exceed the size limit at " + path;
            return false;
        }
        remaining_bytes_ -= replacement.size();
        value.SetString(replacement.data(), static_cast<rapidjson::SizeType>(replacement.size()), allocator);
        return true;
    }

    bool ResolveValue(rapidjson::Value &value, rapidjson::Document::AllocatorType &allocator,
                      const std::string &path, unsigned depth) {
        if (depth > 32) {
            error_ = "configuration nesting exceeds the limit at " + path;
            return false;
        }
        if (value.IsObject()) {
            // In maps an ordinary entry can also have the literal name "setting".
            if (value.MemberCount() == 1 && value.HasMember("setting") && value["setting"].IsString()) {
                const auto &key = value["setting"];
                return ResolveReference(value, allocator, {key.GetString(), key.GetStringLength()}, path);
            }
            for (auto &member : value.GetObject()) {
                const std::string_view name(member.name.GetString(), member.name.GetStringLength());
                if (!ResolveValue(member.value, allocator, ChildPath(path, name), depth + 1))
                    return false;
            }
        } else if (value.IsArray()) {
            for (rapidjson::SizeType i = 0; i < value.Size(); ++i)
                if (!ResolveValue(value[i], allocator, ChildPath(path, std::to_string(i)), depth + 1))
                    return false;
        }
        return true;
    }

    ReadSetting read_;
    std::map<std::string, std::string> values_;
    std::string error_;
    std::size_t remaining_bytes_ = 0;
};

// Uses cld:set and starts the startup deadline on the first actual lookup.
ConfigSettings MakeConfigSettings();

} // namespace kumo::cloud
