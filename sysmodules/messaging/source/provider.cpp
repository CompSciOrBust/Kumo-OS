#include "aws_sqs.hpp"
#include "aws_sns.hpp"
#include "provider.hpp"

#include "gcp_pubsub.hpp"

namespace messaging {

const ProviderAdapter &GetAdapter(Provider provider) {
    static constexpr ProviderAdapter gcp{PublishGcp, PullGcp, SettleGcp};
    static constexpr ProviderAdapter aws{PublishSqs, PullSqs, SettleSqs};
    static constexpr ProviderAdapter sns{PublishSns, PullSns, SettleSns};
    switch (provider) {
    case Provider::AwsSns:
        return sns;
    case Provider::Aws:
        return aws;
    case Provider::Gcp:
        return gcp;
    }
    __builtin_unreachable();
}

} // namespace messaging
