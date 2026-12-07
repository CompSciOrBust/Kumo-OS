#include "response.hpp"
#include <kumo/cloud/config_settings.hpp>

#include <cassert>

using namespace secrets;
using kumo::cloud::Cloud;
using kumo::cloud::CredentialType;

namespace {

void CheckConfig() {
    Config config;
    std::string alias;
    assert(ParseConfig(R"({
        "version": 1,
        "credentials": {
            "aws-reader": {"type": "aws_credentials_file", "path": "system:/credentials/aws", "profile": "reader"}
        },
        "secrets": {
            "billing": {
                "provider": "aws", "region": "eu-west-2",
                "secret": "arn:aws:secretsmanager:eu-west-2:123456789012:secret:billing-AbCdEf",
                "credential": "aws-reader"
            },
            "orders": {"provider": "aws", "region": "us-east-1", "secret": "orders"},
            "reports": {
                "provider": "gcp", "secret": "projects/reports-prod/secrets/key", "version": "5",
                "allowed_program_ids": ["0x01000000000010FD"],
                "credential": {"type": "gcp_service_account_file", "path": "system:/credentials/reports.json"}
            },
            "jobs": {"provider": "gcp", "secret": "projects/123/secrets/key"}
        }
    })", config, alias));
    assert(config.size() == 4 && alias.empty());
    assert(config.at("billing").credential.type == CredentialType::AwsCredentialsFile);
    assert(config.at("billing").credential.profile == "reader");
    assert(config.at("orders").credential.type == CredentialType::Ec2Instance);
    assert(config.at("reports").credential.type == CredentialType::GcpServiceAccountFile);
    assert(config.at("reports").version == "5");
    assert(config.at("reports").allowed_program_ids == std::vector<std::uint64_t>{0x01000000000010FD});
    assert(config.at("jobs").credential.type == CredentialType::GceInstance);
    assert(config.at("jobs").version == "latest");

    for (const auto bad : {
        R"({"provider":"gcp","secret":"projects/x/secrets/y","credential":{"type":"ec2_instance"}})",
        R"({"provider":"gcp","secret":"projects/x/secrets/y","credential":"missing"})",
        R"({"provider":"gcp","secret":"projects/x/secrets/y","credential":{"type":"secret_ref","alias":"other"}})",
        R"({"provider":"gcp","secret":"projects/x/secrets/y","allowed_program_ids":[]})",
        R"({"provider":"gcp","secret":"projects/x/secrets/y","allowed_program_ids":["0x0000000000000000"]})",
        R"({"provider":"gcp","secret":"projects/x/secrets/y","allowed_program_ids":["0x01000000000010FD","0x01000000000010fd"]})",
        R"({"provider":"gcp","secret":"projects/x/secrets/y?option=1"})",
        R"({"provider":"gcp","secret":"projects/x/locations/europe-west1/secrets/y"})",
        R"({"provider":"aws","region":"us-east-1","secret":"arn:aws:secretsmanager:eu-west-2:123456789012:secret:x"})",
        R"({"provider":"aws","region":"us-east-1","secret":"name","version_id":7})",
        R"({"provider":"aws","region":"us-east-1","secret":"name","unknown":1})",
    }) {
        const auto input = std::string(R"({"version":1,"secrets":{"bad":)") + bad + "}}";
        assert(!ParseConfig(input, config, alias));
        assert(alias == "bad" && config.size() == 4);
    }
    assert(!ParseConfig(R"({"version":1,"secrets":{
        "dup":{"provider":"gcp","secret":"projects/x/secrets/y"},
        "dup":{"provider":"gcp","secret":"projects/x/secrets/z"}
    }})", config, alias));
    assert(alias == "dup" && config.size() == 4);
}

void CheckSettings() {
    Config config;
    std::string alias;
    kumo::cloud::ConfigSettings settings([](std::string_view key, std::string &out) {
        if (key == "RESOURCE")
            out = "projects/example/secrets/prod-key";
        else if (key == "PROGRAM")
            out = "0x01000000000010FD";
        else
            return false;
        return true;
    });
    assert(ParseConfig(R"({"version":1,"secrets":{
        "test":{"provider":"gcp","secret":{"setting":"RESOURCE"},"allowed_program_ids":[{"setting":"PROGRAM"}]}
    }})", config, alias, &settings));
    assert(config.at("test").secret == "projects/example/secrets/prod-key");
    assert(config.at("test").allowed_program_ids == std::vector<std::uint64_t>{0x01000000000010FD});
    assert(!ParseConfig(R"({"version":1,"secrets":{
        "test":{"provider":"gcp","secret":"projects/example/secrets/key","allowed_program_ids":[{"setting":"MISSING"}]}
    }})", config, alias, &settings));
    assert(settings.Error() == "setting MISSING unavailable at /secrets/test/allowed_program_ids/0");
}

void CheckCredentialReferences() {
    using namespace kumo::cloud;
    rapidjson::Document doc;
    doc.Parse(R"({
        "credentials": {"reader": {"type":"secret_ref","alias":"credential"}},
        "named": {"credential":"reader"},
        "inline": {"credential":{"type":"secret_ref","alias":"aws-credential","profile":"read"}},
        "bad": {"credential":{"type":"secret_ref","alias":"../bad"}}
    })");
    CredentialMap map;
    CredentialConfig source;
    assert(ParseCredentialMap(doc, map));
    assert(!ResolveCredential(doc["named"], map, Cloud::Aws, source));
    assert(ResolveCredential(doc["named"], map, Cloud::Aws, source, true));
    assert(source.type == CredentialType::AwsSecretRef && source.alias == "credential" &&
           source.profile == "default");
    assert(ResolveCredential(doc["named"], map, Cloud::Gcp, source, true));
    assert(source.type == CredentialType::GcpSecretRef && source.alias == "credential" && source.profile.empty());
    assert(ResolveCredential(doc["inline"], map, Cloud::Aws, source, true));
    assert(source.alias == "aws-credential" && source.profile == "read");
    assert(!ResolveCredential(doc["inline"], map, Cloud::Gcp, source, true));
    assert(!ResolveCredential(doc["bad"], map, Cloud::Aws, source, true));
}

void CheckResponse(Cloud cloud, long code, std::string json, Status status, std::string_view bytes = {}) {
    ValueResult result;
    ParseProviderResponse(cloud, code, json, result);
    assert(result.status == status);
    if (status == Status::Ok)
        assert(std::ranges::equal(bytes, result.bytes, [](unsigned char a, unsigned char b) { return a == b; }));
}

void CheckResponses() {
    CheckResponse(Cloud::Aws, 200, R"({"SecretString":"a\u0000b"})", Status::Ok, {"a\0b", 3});
    CheckResponse(Cloud::Aws, 200, R"({"SecretBinary":"AP8="})", Status::Ok, {"\0\xff", 2});
    CheckResponse(Cloud::Aws, 200, R"({"SecretBinary":"AP9="})", Status::InvalidResponse);
    CheckResponse(Cloud::Aws, 200, R"({"SecretBinary":"","SecretString":""})", Status::InvalidResponse);
    CheckResponse(Cloud::Aws, 200, R"({"SecretString":"a","SecretString":"b"})", Status::InvalidResponse);
    CheckResponse(Cloud::Aws, 400, R"({"__type":"ResourceNotFoundException"})", Status::NotFound);
    CheckResponse(Cloud::Aws, 400, R"({"__type":"InvalidRequestException"})", Status::VersionUnavailable);
    CheckResponse(Cloud::Aws, 400, R"({"__type":"DecryptionFailure"})", Status::AccessDenied);
    CheckResponse(Cloud::Gcp, 400, R"({"error":{"status":"FAILED_PRECONDITION"}})", Status::VersionUnavailable);
    CheckResponse(Cloud::Gcp, 429, "{}", Status::Unavailable);
    CheckResponse(Cloud::Gcp, 200, R"({"payload":{"data":"MTIzNDU2Nzg5","dataCrc32c":"3808858755"}})",
                  Status::Ok, "123456789");
    CheckResponse(Cloud::Gcp, 200, R"({"payload":{"data":"MTIzNDU2Nzg5","dataCrc32c":"0"}})",
                  Status::InvalidResponse);
    CheckResponse(Cloud::Gcp, 200, R"({"payload":{"data":"_w"}})", Status::Ok, {"\xff", 1});
    CheckResponse(Cloud::Gcp, 200, R"({"payload":{"dataCrc32c":"0"}})", Status::Ok);
    CheckResponse(Cloud::Gcp, 200, R"({"payload":{}})", Status::InvalidResponse);

    const std::string full(MaxValueBytes, 'x');
    CheckResponse(Cloud::Aws, 200, "{\"SecretString\":\"" + full + "\"}", Status::Ok, full);
    CheckResponse(Cloud::Aws, 200, "{\"SecretString\":\"" + full + "x\"}", Status::TooLarge);
    CheckResponse(Cloud::Gcp, 200, "{\"payload\":{\"data\":\"" +
                  std::string(4 * ((MaxValueBytes + 2) / 3), 'A') + "\"}}", Status::TooLarge);
}

} // namespace

int main() {
    CheckConfig();
    CheckSettings();
    CheckCredentialReferences();
    CheckResponses();
}
