// One-shot loopback integration fixture. Never linked into the Worker or Manager.
// Forward two identical calls to a real Manager. Withhold the first successful ACK
// until the Worker has timed out and retried; report the IDs observed upstream.
#include "common/config.hpp"
#include "common/rpc.hpp"
#include "common/sample.hpp"
#include "monitor.grpc.pb.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
using namespace std::chrono_literals;
using Code = grpc::StatusCode;
class LossFixture final : public lite::v1::PushService::Service {
public:
    LossFixture(lite::ClientConfig upstream, std::string host)
        : config_(std::move(upstream)), host_(std::move(host)),
          stub_(lite::v1::PushService::NewStub(lite::make_channel(config_))) {}

    grpc::Status Push(grpc::ServerContext* incoming, const lite::v1::MonitorInfo* request,
                      lite::v1::PushReply* reply) override {
        if (request->host_id() != host_ || !lite::valid_sample(*request))
            return {Code::INVALID_ARGUMENT, "unexpected test sample"};
        const auto bytes = request->SerializeAsString();
        bool first = false;
        {
            std::lock_guard lock(mutex_);
            if (calls_ == 0) {
                first = true;
                bytes_ = bytes;
            } else if (calls_ != 1 || !first_id_ || bytes_ != bytes) {
                return {Code::FAILED_PRECONDITION, "expected exact replay after commit"};
            }
            ++calls_;
        }
        grpc::ClientContext ctx;
        ctx.set_deadline(std::min(incoming->deadline(), std::chrono::system_clock::now() + config_.deadline));
        ctx.set_wait_for_ready(true);
        lite::v1::PushReply upstream;
        const auto status = stub_->Push(&ctx, *request, &upstream);
        if (!status.ok() || !lite::valid_ack(*request, upstream)) {
            finish(false);
            return {Code::INTERNAL, "upstream did not confirm commit"};
        }
        if (first) {
            std::unique_lock lock(mutex_);
            first_id_ = upstream.record_id();
            std::cout << "COMMITTED record_id=" << first_id_ << " sample_id=" << upstream.sample_id() << std::endl;
            // No synthetic deadline response: the real client's own deadline must fire.
            changed_.wait_for(lock, 20s, [this] { return finished_; });
            return {Code::CANCELLED, "first ACK withheld"};
        }
        if (upstream.record_id() != first_id_) {
            finish(false);
            return {Code::DATA_LOSS, "record ID changed"};
        }
        *reply = upstream;
        std::cout << "REPLAY record_id=" << upstream.record_id() << " sample_id=" << upstream.sample_id() << std::endl;
        finish(true);
        return grpc::Status::OK;
    }

    bool wait() {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, 35s, [this] { return finished_; }) && success_;
    }
private:
    void finish(bool success) {
        {
            std::lock_guard lock(mutex_);
            finished_ = true;
            success_ = success;
        }
        changed_.notify_all();
    }
    const lite::ClientConfig config_;
    const std::string host_;
    const std::unique_ptr<lite::v1::PushService::Stub> stub_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::string bytes_;
    std::uint64_t first_id_{};
    unsigned calls_{};
    bool finished_{}, success_{};
};
} // namespace

int main(int argc, char** argv) try {
    if (argc != 3 || !lite::valid_host(argv[2]))
        throw std::invalid_argument("usage: ack_loss_server QUERY.conf TEST_HOST");
    LossFixture fixture(lite::client_config(argv[1]), argv[2]);
    grpc::ServerBuilder builder;
    builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
    builder.SetMaxReceiveMessageSize(64 * 1024);
    builder.RegisterService(&fixture);
    int port = 0;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    auto server = builder.BuildAndStart();
    if (!server || !port || port == 50051) throw std::runtime_error("cannot bind test listener");
    std::cout << "READY port=" << port << std::endl;
    const bool ok = fixture.wait();
    server->Shutdown(std::chrono::system_clock::now() + 3s);
    server->Wait();
    return ok ? 0 : 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
