#include "config.hpp"
#include <kumo/llm.h>
#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud/credential_secret.hpp>

namespace kumo::llm {
namespace {
using namespace cloud;

bool ResourceName(std::string_view value, std::string_view extra, size_t maximum) {
    return !value.empty() && value.size() <= maximum &&
        std::all_of(value.begin(), value.end(), [&](char ch) {
            return AsciiLowerOrDigit(ch) || extra.find(ch) != extra.npos;
        });
}

bool LoadIdentity(const CredentialConfig &source, Target &target) {
    switch (source.type) {
        case CredentialType::Ec2Instance:
        case CredentialType::GceInstance:
            return true;
        case CredentialType::AwsCredentialsFile:
            return LoadAwsCredentials(source.path, source.profile, target.aws);
        case CredentialType::AwsSecretRef:
            return LoadAwsSecretCredential(source.alias, source.profile, target.aws);
        case CredentialType::GcpSecretRef:
        case CredentialType::GcpServiceAccountFile: {
            ServiceAccount account;
            const bool loaded = source.type == CredentialType::GcpSecretRef
                ? LoadGoogleSecretCredential(source.alias, account)
                : LoadGoogleServiceAccount(source.path, account);
            if (!loaded)
                return false;
            target.google = std::make_unique<GoogleServiceAccountToken>(
                std::move(account), "https://www.googleapis.com/auth/cloud-platform");
            return true;
        }
    }
    return false;
}
}

bool LoadTargets(Targets &targets) {
    using namespace cloud;
    std::string text;
    if (!ReadFile("system:/llm/config.json", 64 * 1024, text))
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(text.data(), text.size());
    if (doc.HasParseError() || !MakeConfigSettings().Resolve(doc) ||
        !HasFields(doc, {"version", "models"}, {"credentials"}) ||
        !doc["version"].IsUint() || doc["version"].GetUint() != 1 ||
        !doc["models"].IsObject() || doc["models"].ObjectEmpty() || doc["models"].MemberCount() > 64)
        return false;
    CredentialMap credentials;
    if (!ParseCredentialMap(doc, credentials))
        return false;
    for (const auto &entry : doc["models"].GetObject()) {
        const auto alias = AsString(entry.name);
        const auto &value = entry.value;
        if (!ValidAlias(alias) ||
            !HasFields(value, {"provider", "region", "model"},
                       {"project", "project_number", "max_output_tokens", "credential", "cache_history", "cache_ttl",
                        "thinking_budget", "thinking_level"}))
            return false;
        auto target = std::make_unique<Target>();
        const auto provider = AsString(value["provider"]);
        const bool aws = provider == "aws";
        if (!aws && provider != "gcp")
            return false;
        target->provider = aws ? Cloud::Aws : Cloud::Gcp;
        target->region = AsString(value["region"]);
        target->model = AsString(value["model"]);
        if (!ResourceName(target->region, "-", 40) ||
            !ResourceName(target->model, aws ? "-_.:/" : "-_.", LlmMaxModelBytes) ||
            (aws && target->region == "global"))
            return false;
        if (aws == value.HasMember("project"))
            return false;
        if (!aws) {
            target->project = AsString(value["project"]);
            if (!ResourceName(target->project, "-", 64))
                return false;
        }
        if (value.HasMember("project_number")) {
            target->project_number = AsString(value["project_number"]);
            if (aws || target->project_number.empty() || target->project_number.size() > 20 ||
                !std::all_of(target->project_number.begin(), target->project_number.end(),
                             [](char ch) { return ch >= '0' && ch <= '9'; }))
                return false;
        }
        if (value.HasMember("max_output_tokens")) {
            const auto &tokens = value["max_output_tokens"];
            if (!tokens.IsUint() || !tokens.GetUint() || tokens.GetUint() > 32768)
                return false;
            target->max_output_tokens = tokens.GetUint();
        }
        if (value.HasMember("thinking_budget")) {
            const auto &budget = value["thinking_budget"];
            if (aws || !budget.IsUint() || budget.GetUint() > 32768)
                return false;
            target->allow_thinking_budget = true;
            target->thinking_budget = budget.GetUint();
        }
        if (value.HasMember("thinking_level")) {
            target->thinking_level = AsString(value["thinking_level"]);
            if (aws || target->allow_thinking_budget ||
                (target->thinking_level != "MINIMAL" && target->thinking_level != "LOW" &&
                 target->thinking_level != "MEDIUM" && target->thinking_level != "HIGH"))
                return false;
        }
        if (value.HasMember("cache_history")) {
            if (!aws || !value["cache_history"].IsBool())
                return false;
            target->cache_history = value["cache_history"].GetBool();
        }
        if (value.HasMember("cache_ttl")) {
            target->cache_ttl = AsString(value["cache_ttl"]);
            if (!target->cache_history || target->cache_ttl != "1h")
                return false;
        }
        CredentialConfig source;
        if (!ResolveCredential(value, credentials, target->provider, source, true) ||
            !LoadIdentity(source, *target) || !targets.emplace(std::string(alias), std::move(target)).second)
            return false;
    }
    return true;
}
}
