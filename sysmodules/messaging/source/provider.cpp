#include "provider.hpp"

#include "gcp_pubsub.hpp"

namespace messaging {

const ProviderAdapter &GetAdapter(Provider provider) {
    static constexpr ProviderAdapter gcp{PublishGcp, PullGcp, SettleGcp};
    switch (provider) {
    case Provider::Gcp:
        return gcp;
    }
    __builtin_unreachable();
}

} // namespace messaging
