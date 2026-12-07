#include "publisher.hpp"

#include "gcp_pubsub.hpp"

#include <kumo/ipc/dispatch.hpp>

#include <cstring>
#include <mutex>

namespace messaging {
using namespace kumo::ipc;

namespace {
constexpr CommandOptions Mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};

Result Failure(Error error) {
    return MAKERESULT(ResultModule, static_cast<u32>(error));
}

std::string Snapshot(InBuffer input) {
    if (!input.GetSize())
        return {};
    return {reinterpret_cast<const char *>(input.GetPointer()), input.GetSize()};
}
} // namespace

class PublishOperation final : public ServiceObject {
  public:
    PublishOperation(const PublisherConfig &config, PublishWorker &worker) : config_(config), worker_(worker) {}
    ~PublishOperation() override {
        if (eventActive(&event_))
            eventClose(&event_);
    }

    Result CreateEvent() { return eventCreate(&event_, false); }

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<PublishOperation, NoData, u32, 2, 0,
                        [](PublishOperation &self, const NoData &, u32 &out, Arguments<2, 0> &args) -> Result {
                            out = static_cast<u32>(self.Begin(args.In(0), args.In(1)));
                            return 0;
                        }>(static_cast<u32>(PublishCommand::Begin), Mapped),
            MakeCommand<PublishOperation, NoData, NoData, 0, 0,
                        [](PublishOperation &self, const NoData &, NoData &, Arguments<0, 0> &args) -> Result {
                            args.ReturnCopy({self.event_.revent});
                            return 0;
                        }>(static_cast<u32>(PublishCommand::GetEvent)),
            MakeCommand<PublishOperation, NoData, OperationResult, 0, 1,
                        [](PublishOperation &self, const NoData &, OperationResult &out,
                           Arguments<0, 1> &args) -> Result {
                            self.GetResult(args.Out(0), out);
                            return 0;
                        }>(static_cast<u32>(PublishCommand::GetResult), Mapped),
        });
        return commands.Dispatch(this, request, reply);
    }

    void Run() {
        auto result = GetAdapter(config_.provider)
                          .publish(config_.identity.get(), config_.topic, payload_, attributes_);
        std::scoped_lock lock(mutex_);
        result_ = std::move(result);
        payload_.clear();
        attributes_.clear();
        eventFire(&event_);
    }

  private:
    Status Begin(InBuffer payload, InBuffer attributes) {
        if (payload.GetSize() > MaxPayloadBytes || attributes.GetSize() > MaxAttributesBytes ||
            (payload.GetSize() && !payload.GetPointer()) || (attributes.GetSize() && !attributes.GetPointer()) ||
            (!payload.GetSize() && !attributes.GetSize()))
            return Status::InvalidArgument;

        std::scoped_lock lock(mutex_);
        if (submitted_)
            return Status::InvalidArgument;
        auto encoded_attributes = Snapshot(attributes);
        if (!ValidAttributes(encoded_attributes))
            return Status::InvalidArgument;

        payload_ = Snapshot(payload);
        attributes_ = std::move(encoded_attributes);
        if (!worker_.Submit(*this)) {
            payload_.clear();
            attributes_.clear();
            return Status::Busy;
        }
        submitted_ = true;
        return Status::Ok;
    }

    void GetResult(OutBuffer output, OperationResult &out) {
        std::scoped_lock lock(mutex_);
        out = {static_cast<u32>(result_.status), static_cast<u32>(result_.message_id.size())};
        if (result_.status != Status::Ok)
            return;
        if (!output.GetPointer() || output.GetSize() < result_.message_id.size()) {
            out.status = static_cast<u32>(Status::BufferTooSmall);
            return;
        }
        std::memcpy(output.GetPointer(), result_.message_id.data(), result_.message_id.size());
    }

    const PublisherConfig &config_;
    PublishWorker &worker_;
    kumo::Mutex mutex_;
    Event event_{};
    bool submitted_ = false;
    std::string payload_;
    std::string attributes_;
    PublishResult result_{Status::Pending, {}};
};

namespace {

class Publisher final : public ServiceObject {
  public:
    Publisher(const PublisherConfig &config, PublishWorker &worker) : config_(config), worker_(worker) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Publisher, NoData, NoData, 0, 0,
                        [](Publisher &self, const NoData &, NoData &, Arguments<0, 0> &args) -> Result {
                            auto *operation = new (std::nothrow) PublishOperation(self.config_, self.worker_);
                            if (!operation)
                                return Failure(Error::Busy);
                            auto object = ObjectRef::Adopt(operation);
                            if (const Result result = operation->CreateEvent(); R_FAILED(result))
                                return result;
                            args.ReturnObject(std::move(object));
                            return 0;
                        }>(static_cast<u32>(PublisherCommand::CreateOperation)),
        });
        return commands.Dispatch(this, request, reply);
    }

  private:
    const PublisherConfig &config_;
    PublishWorker &worker_;
};

} // namespace

PublishWorker::~PublishWorker() {
    if (!started_)
        return;
    {
        std::scoped_lock lock(mutex_);
        stopping_ = true;
        condvarWakeOne(&ready_);
    }
    threadWaitForExit(&thread_);
    threadClose(&thread_);
}

Result PublishWorker::Start() {
    const Result created = threadCreate(&thread_, [](void *context) {
        static_cast<PublishWorker *>(context)->Run();
    }, this, nullptr, 64 * 1024, 44, -2);
    if (R_FAILED(created))
        return created;
    const Result result = threadStart(&thread_);
    if (R_FAILED(result))
        threadClose(&thread_);
    started_ = R_SUCCEEDED(result);
    return result;
}

bool PublishWorker::Submit(PublishOperation &operation) {
    std::scoped_lock lock(mutex_);
    if (stopping_ || size_ == queue_.size())
        return false;
    operation.Retain();
    queue_[(head_ + size_) % queue_.size()] = &operation;
    ++size_;
    condvarWakeOne(&ready_);
    return true;
}

void PublishWorker::Run() {
    for (;;) {
        PublishOperation *operation;
        {
            std::unique_lock lock(mutex_);
            while (!stopping_ && !size_)
                condvarWait(&ready_, mutex_.native_handle());
            if (!size_)
                return;
            operation = queue_[head_];
            head_ = (head_ + 1) % queue_.size();
            --size_;
        }
        operation->Run();
        operation->Release();
    }
}

ObjectRef OpenPublisher(const PublisherConfig &config, PublishWorker &worker) {
    return MakeObject<Publisher>(config, worker);
}

} // namespace messaging
