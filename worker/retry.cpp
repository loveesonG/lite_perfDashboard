#include "worker/retry.hpp"
#include "common/sample.hpp"
#include <algorithm>
#include <random>
#include <stdexcept>
#include <utility>

namespace lite {
namespace {
using Code = grpc::StatusCode;
using namespace std::chrono_literals;

bool retryable(const grpc::Status& status) {
    const auto code = status.error_code();
    return code == Code::UNAVAILABLE || code == Code::DEADLINE_EXCEEDED ||
           (code == Code::UNKNOWN && status.error_details() == commit_unknown);
}
Millis equal_jitter(Millis cap) {
    // Spread retries over the upper half of a capped exponential delay.
    thread_local std::mt19937 engine(std::random_device{}());
    std::uniform_int_distribution<Millis::rep> distribution((cap.count() + 1) / 2, cap.count());
    return Millis(distribution(engine));
}
} // namespace

Delivery deliver(const v1::MonitorInfo& sample, const WorkerConfig& config,
                 RetryTime next_tick, const RetryOps& ops) {
    Delivery result;
    if (!config.max_attempts || config.max_attempts > result.codes.size())
        throw std::invalid_argument("invalid max_attempts");
    const auto end = std::min(next_tick, ops.now() + config.retry_budget);
    auto delay = config.backoff;
    while (result.attempts < config.max_attempts) {
        const auto now = ops.now();
        if (now >= end) break;
        v1::PushReply reply;
        auto status = ops.call(sample, std::min(end, now + config.client.deadline), reply);
        result.codes[result.attempts++] = status.error_code();
        if (status.ok() && !valid_ack(sample, reply)) status = {Code::DATA_LOSS, "invalid ACK"};
        result.status = status;
        if (status.ok()) {
            result.ack = std::move(reply);
            break;
        }
        if (!retryable(status) || result.attempts >= config.max_attempts) break;
        const auto wake = ops.now() + ops.jitter(delay);
        if (wake + 1ms > end) break;
        if (!ops.wait(wake)) {
            result.interrupted = true;
            break;
        }
        delay = std::min(delay * 2, 1000ms);
    }
    return result;
}

Delivery send_sample(v1::PushService::Stub& stub, const v1::MonitorInfo& sample,
                     const WorkerConfig& config, RetryTime next_tick, const WaitUntil& wait) {
    auto rpc = [&stub](const v1::MonitorInfo& s, RetryTime until, v1::PushReply& reply) {
        grpc::ClientContext context;
        // gRPC's C++ API expects a wall-clock deadline; keep the budget monotonic.
        const auto wall = std::chrono::system_clock::now();
        context.set_deadline(wall + (until - RetryClock::now()));
        context.set_wait_for_ready(true);
        return stub.Push(&context, s, &reply);
    };
    return deliver(sample, config, next_tick, {rpc, wait, RetryClock::now, equal_jitter});
}
} // namespace lite
