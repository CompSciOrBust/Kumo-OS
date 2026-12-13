#pragma once

#include "config.hpp"
#include <kumo/provision.h>
#include "http.hpp"

namespace kumo::provision {

struct BucketCreate {
    bucket::HttpRequest request;
    ProvisionBucketRef reference{};
    ~BucketCreate();
};

struct SqsQueueCreate {
    bucket::HttpRequest lookup, request;
    ProvisionSqsQueueRef reference{};
    ~SqsQueueCreate();
};

struct PubSubCreate {
    bucket::HttpRequest request;
    ProvisionPubSubRef reference{};
    ~PubSubCreate();
};

struct Destroy {
    bucket::HttpRequest request, lookup;
    ProvisionDestroySpec reference{};
    ~Destroy();
};

bool ValidSpec(const ProvisionDestroySpec &spec);
bool Prepare(const ProvisionDestroySpec &spec, Destroy &destroy, const Config &config,
             const ProvisionRequestId &id);
ProvisionDestroyResult Execute(const Destroy &destroy);

bool ValidSpec(const ProvisionPubSubTopicSpec &spec);
bool ValidSpec(const ProvisionPubSubPullSubscriptionSpec &spec);
bool Prepare(const ProvisionPubSubTopicSpec &spec, PubSubCreate &create, const Config &config,
             const ProvisionRequestId &id);
bool Prepare(const ProvisionPubSubPullSubscriptionSpec &spec, PubSubCreate &create, const Config &config,
             const ProvisionRequestId &id);
ProvisionPubSubResult Execute(const PubSubCreate &create);

std::string RequestIdHex(const ProvisionRequestId &id);
bool ValidSpec(const ProvisionSqsQueueSpec &spec);
bool Prepare(const ProvisionSqsQueueSpec &spec, SqsQueueCreate &create, const Config &config,
             const ProvisionRequestId &id);
ProvisionSqsQueueResult Execute(const SqsQueueCreate &create);

bool ValidSpec(const ProvisionBucketSpec &spec);
bool Prepare(const ProvisionBucketSpec &spec, BucketCreate &create, const Config &config, const ProvisionRequestId &id);
ProvisionBucketResult Execute(const BucketCreate &create);

}
