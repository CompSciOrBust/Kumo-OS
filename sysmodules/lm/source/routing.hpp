#pragma once

#include <cstdio>
#include <cstring>
#include <rapidjson/document.h>
#include <string_view>

namespace lm {

struct Route {
  bool console = true;
  char path[256]{};
  bool cloud = false;
};

using Json = rapidjson::Value;

inline const Json *Field(const Json &object, const char *name) {
  if (!object.IsObject())
    return nullptr;
  auto it = object.FindMember(name);
  return it == object.MemberEnd() ? nullptr : &it->value;
}

inline std::string_view Text(const Json &value) {
  return value.IsString()
             ? std::string_view(value.GetString(), value.GetStringLength())
             : std::string_view{};
}

inline Route Resolve(const Json &config, const Json &names, uint64_t id) {
  char hex[19];
  snprintf(hex, sizeof(hex), "0x%016llx", static_cast<unsigned long long>(id));
  const auto *name = Field(names, hex + 2);
  const char *label = name && name->IsString() ? name->GetString() : hex + 2;

  const auto *rule = Field(config, "default");
  if (auto programs = Field(config, "programs"); id && programs) {
    auto match = Field(*programs, hex);
    if (!match)
      match = Field(*programs, label);
    if (match && Field(*match, "destinations"))
      rule = match;
  }

  auto destinations = rule ? Field(*rule, "destinations") : nullptr;
  if (!destinations || !destinations->IsArray())
    return {};

  Route route{false};
  for (auto &value : destinations->GetArray()) {
    auto dest = Text(value);
    if (dest == "console")
      route.console = true;
    else if (dest == "cloud")
      route.cloud = true;
    else if (dest == "file") {
      if (auto file = Field(*rule, "file")) {
        auto path = Text(*file);
        if (!path.starts_with("system:/") ||
            path.size() >= sizeof(route.path) || path.find("..") != path.npos ||
            path.find('\0') != path.npos || path.find('\\') != path.npos)
          return {};
        memcpy(route.path, path.data(), path.size() + 1);
      } else {
        if (strspn(label, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                          "0123456789_-.") != strlen(label) ||
            strlen(label) > 200)
          return {};
        snprintf(route.path, sizeof(route.path), "system:/logs/%s.log", label);
      }
    } else
      return {};
  }

  return route;
}

} // namespace lm
