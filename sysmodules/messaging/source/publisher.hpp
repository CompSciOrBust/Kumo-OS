#pragma once

#include "config.hpp"
#include "provider.hpp"

#include <kumo/ipc/object.hpp>
#include <kumo/mutex.hpp>

#include <array>

namespace messaging {

class PublishOperation;

class PublishWorker {
  public:
    ~PublishWorker();
    Result Start();
    bool Submit(PublishOperation &operation);

  private:
    void Run();

    static constexpr std::size_t MaxQueued = 8;
    kumo::Mutex mutex_;
    CondVar ready_{};
    Thread thread_{};
    bool started_ = false;
    bool stopping_ = false;
    std::array<PublishOperation *, MaxQueued> queue_{};
    std::size_t head_ = 0;
    std::size_t size_ = 0;
};

kumo::ipc::ObjectRef OpenPublisher(const PublisherConfig &config, PublishWorker &worker);

} // namespace messaging
