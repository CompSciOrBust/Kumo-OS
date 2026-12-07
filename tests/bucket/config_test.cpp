#include "config.hpp"
#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud/credential_file.hpp>
#include <cassert>
#include <string>
#include <string_view>

int main() {
    using namespace kumo::cloud;
    bucket::Config config;
    const char *error = nullptr;
    const auto parse = [&](std::string_view json) {
        return bucket::ParseConfig(json.data(), json.size(), config, error);
    };
    assert(parse(R"({
        "version": 1,
        "credentials": {
          "archive": {"type":"aws_credentials_file","path":"system:/credentials/aws","profile":"archive"}
        },
        "buckets": {
          "documents": {"provider":"gcp","bucket":"docs","credential":{
            "type":"gcp_service_account_file","path":"system:/credentials/storage.json"}},
          "archive-uk": {"provider":"aws","bucket":"archive-uk","region":"eu-west-2","credential":"archive"},
          "archive-us": {"provider":"aws","bucket":"archive-us","region":"us-east-1","credential":"archive"},
          "default-google": {"provider":"gcp","bucket":"backup",
            "signing_service_account":"uploads@project.iam.gserviceaccount.com"},
          "default-aws": {"provider":"aws","bucket":"backup","region":"us-east-1"}
        }
    })"));
    assert(!error && config.buckets.size() == 5);
    assert(config.buckets[0].credential.type == CredentialType::GcpServiceAccountFile);
    assert(config.buckets[0].credential.path == "system:/credentials/storage.json");
    assert(config.buckets[1].credential.type == CredentialType::AwsCredentialsFile);
    assert(config.buckets[1].credential.profile == "archive");
    assert(config.buckets[1].credential == config.buckets[2].credential);
    assert(config.buckets[1].region != config.buckets[2].region);
    assert(config.buckets[3].credential.type == CredentialType::GceInstance);
    assert(config.buckets[3].signing_service_account == "uploads@project.iam.gserviceaccount.com");
    assert(config.buckets[4].credential.type == CredentialType::Ec2Instance);

    for (
        auto invalid : {
            R"({"version":1,"buckets":{"a":{"provider":"gcp","bucket":"docs",)"
            R"("signing_service_account":"https://example.com"}}})",
            R"({"version":1,"buckets":{"a":{"provider":"aws","bucket":"docs","region":"us-east-1",)"
            R"("signing_service_account":"uploads@project.iam.gserviceaccount.com"}}})",
            R"({"version":2,"buckets":{"a":{"provider":"gcp","bucket":"docs"}}})",
            R"({"version":1,"buckets":[]})",
            R"({"version":1,"buckets":{"a":{"provider":"gcs","bucket":"docs"}}})",
            R"({"version":1,"buckets":{"a":{"provider":"aws","bucket":"docs"}}})",
            R"({"version":1,"buckets":{"a":{"provider":"gcp","bucket":"docs","credential":"missing"}}})",
            R"({"version":1,"buckets":{"a":{"provider":"gcp","bucket":"docs","credential":{"type":"ec2_instance"}}}})",
            R"({"version":1,"buckets":{"a":{"provider":"gcp","bucket":"docs",)"
            R"("credential":{"type":"gcp_service_account_file","path":"system:/credentials/../key"}}}})",
            R"({"version":1,"buckets":{"a":{"provider":"gcp","bucket":"docs"},"a":{"provider":"gcp","bucket":"more"}}})",
            R"({"version":1,"buckets":{"a":{"provider":"gcp","bucket":"docs","bucket":"other"}}})",
            R"({"version":1,"credentials":{"a":{"type":"gce_instance"},"a":{"type":"gce_instance"}},)"
            R"("buckets":{"a":{"provider":"gcp","bucket":"docs"}}})",
        }) {
        assert(!parse(invalid));
        assert(error && config.buckets.size() == 5);
    }

    unsigned lookups = 0;
    ConfigSettings settings([&](std::string_view key, std::string &out) {
        ++lookups;
        if (key == "PROVIDER")
            out = "aws";
        else if (key == "REGION")
            out = "eu-west-2";
        else if (key == "BUCKET")
            out = "production-uploads";
        else
            return false;
        return true;
    });
    const auto parse_settings = [&](std::string_view json) {
        return bucket::ParseConfig(json.data(), json.size(), config, error, nullptr, &settings);
    };
    assert(parse_settings(R"({"version":1,"buckets":{
        "setting":{"provider":{"setting":"PROVIDER"},"region":{"setting":"REGION"},"bucket":{"setting":"BUCKET"}},
        "literal":{"provider":"aws","region":{"setting":"REGION"},"bucket":"literal-bucket"}
    }})"));
    assert(lookups == 3);
    assert(config.buckets[0].name == "setting" && config.buckets[0].region == "eu-west-2" &&
           config.buckets[0].provider_bucket == "production-uploads");
    assert(config.buckets[1].provider_bucket == "literal-bucket");
    assert(!parse_settings(R"({"version":1,"buckets":{"test":{"provider":"gcp","bucket":{"setting":"MISSING"}}}})"));
    assert(settings.Error() == "setting MISSING unavailable at /buckets/test/bucket");
    assert(!parse_settings(R"({"version":{"setting":"PROVIDER"},"buckets":{"test":{"provider":"gcp","bucket":"x"}}})"));
    assert(!parse_settings(R"({"version":1,"buckets":{"test":{"provider":"gcp","bucket":{"setting":"../path"}}}})"));
    assert(settings.Error() == "invalid setting name at /buckets/test/bucket");
    assert(config.buckets.size() == 2);
    const auto previous_lookups = lookups;
    assert(parse_settings(R"({"version":1,"buckets":{"test":{"provider":"gcp","bucket":"literal-bucket"}}})"));
    assert(lookups == previous_lookups);

    const std::string_view aws_file =
        "# two profiles\r\n[default]\r\naws_access_key_id=AKIADEFAULT\r\naws_secret_access_key = secret\r\n"
        "[archive]\r\naws_access_key_id = ASIAARCHIVE\r\naws_secret_access_key = archive-secret\r\n"
        "aws_session_token = archive-token==\r\n";
    AwsCredentials keys;
    assert(ParseAwsCredentials(aws_file, "default", keys));
    assert(keys.access_key_id == "AKIADEFAULT" && keys.session_token.empty());
    assert(ParseAwsCredentials(aws_file, "archive", keys));
    assert(keys.access_key_id == "ASIAARCHIVE" && keys.secret_access_key == "archive-secret" &&
           keys.session_token == "archive-token==");
    assert(!ParseAwsCredentials(aws_file, "missing", keys));
    assert(!ParseAwsCredentials(std::string(aws_file) + "[archive]\n", "archive", keys));
    assert(!ParseAwsCredentials(std::string(aws_file) + "aws_access_key_id=ASIAOTHER\n", "archive", keys));
    assert(!ParseAwsCredentials(std::string(aws_file) + std::string(1, '\0'), "archive", keys));
    assert(keys.access_key_id == "ASIAARCHIVE");
}
