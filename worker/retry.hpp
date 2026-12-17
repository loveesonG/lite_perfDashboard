#pragma once
#include "common/config.hpp"
#include "monitor.grpc.pb.h"
#include <array>
#include <chrono>
#include <functional>

namespace lite {
using RetryClock = std::chrono::steady_clock;
using RetryTime = RetryClock::time_point;
using Millis = std::chrono::milliseconds;
using WaitUntil = std::function<bool(RetryTime)>;
// An absolute deadline includes setup time and preserves sub-millisecond remainders.
using PushCall = std::function<grpc::Status(const v1::MonitorInfo&, RetryTime, v1::PushReply&)>;
struct Delivery {
    grpc::Status status{grpc::StatusCode::DEADLINE_EXCEEDED, "sample budget exhausted"};
    v1::PushReply ack;
    std::array<grpc::StatusCode, 5> codes{};
    std::size_t attempts{};
    bool interrupted{};
};
// This small seam lets tests control the clock and simulate lost acknowledgements.
struct RetryOps {
    PushCall call;
    WaitUntil wait;
    std::function<RetryTime()> now;
    std::function<Millis(Millis)> jitter;
};
[[nodiscard]] Delivery deliver(const v1::MonitorInfo& sample, const WorkerConfig& config,
                               RetryTime next_tick, const RetryOps& ops);
[[nodiscard]] Delivery send_sample(v1::PushService::Stub& stub, const v1::MonitorInfo& sample,
                                  const WorkerConfig& config, RetryTime next_tick, const WaitUntil& wait);
} // namespace lite
