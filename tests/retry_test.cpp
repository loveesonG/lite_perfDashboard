#include "common/sample.hpp"
#include "worker/retry.hpp"
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Code = grpc::StatusCode;
using lite::Millis;
using lite::RetryTime;

void check(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

enum class Ack { good, zero, wrong };
struct Step {
    grpc::Status status;
    Millis elapsed{};
    Ack ack{Ack::good};
};
const Step ok{grpc::Status::OK};
const Step down{{Code::UNAVAILABLE, "offline"}};
const Step timeout{{Code::DEADLINE_EXCEEDED, "timeout"}, 2s};
const Step uncertain{{Code::UNKNOWN, "commit", lite::commit_unknown}};

// Every case runs in virtual time; neither sleeps nor a running Manager are needed.
struct Scenario {
    lite::WorkerConfig config;
    Millis until_tick{5s};
    Millis oversleep{};
    bool interrupt{};
    std::vector<Millis> limits, delays;

    lite::Delivery run(const std::vector<Step>& script) {
        lite::v1::MonitorInfo sample;
        sample.set_host_id("retry-test");
        sample.set_sample_id(std::string(32, 'a'));
        sample.set_ts_ms(1);
        sample.mutable_cpu_percent()->set_value(21.25);
        sample.set_logical_cpu_count(4);
        sample.set_mem_total_bytes(8192);
        sample.mutable_mem_available_bytes()->set_value(4096);
        const auto bytes = sample.SerializeAsString();
        RetryTime clock{};
        const auto call = [&](const auto& s, RetryTime deadline, auto& ack) {
            check(s.SerializeAsString() == bytes, "sample changed on retry");
            check(ack.record_id() == 0 && ack.sample_id().empty(), "stale ACK");
            check(deadline > clock && deadline <= clock + config.client.deadline &&
                  deadline <= RetryTime{} + config.retry_budget && deadline <= RetryTime{} + until_tick,
                  "attempt outside budget");
            const auto& step = script.at(limits.size());
            limits.push_back(std::chrono::duration_cast<Millis>(deadline - clock));
            clock += step.elapsed;
            // Even an error can leave data in the reply; never trust or reuse it.
            ack.set_record_id(step.ack == Ack::zero ? 0 : 42);
            ack.set_sample_id(step.ack == Ack::wrong ? "wrong" : s.sample_id());
            return step.status;
        };
        const auto wait = [&](RetryTime wake) {
            check(wake > clock, "empty backoff");
            delays.push_back(std::chrono::duration_cast<Millis>(wake - clock));
            clock = wake + oversleep;
            return !interrupt;
        };
        const auto result = lite::deliver(sample, config, clock + until_tick,
            {call, wait, [&] { return clock; }, [](Millis cap) { return cap; }});
        check(result.attempts == script.size() && result.attempts == limits.size(), "attempt count");
        for (std::size_t i = 0; i < result.attempts; ++i)
            check(result.codes[i] == script[i].status.error_code(), "wire status history");
        if (result.status.ok()) check(result.ack.record_id() == 42 && lite::valid_ack(sample, result.ack), "ACK");
        else check(!result.ack.record_id() && result.ack.sample_id().empty(), "failure exposed ACK");
        return result;
    }
};
} // namespace

int main() {
    check(Scenario{}.run({ok}).status.ok(), "first success");
    for (const auto& failure : {down, timeout, uncertain})
        check(Scenario{}.run({failure, ok}).status.ok(), "transient recovery");
    for (const auto code : {Code::UNKNOWN, Code::INVALID_ARGUMENT, Code::INTERNAL, Code::ALREADY_EXISTS,
                            Code::DATA_LOSS, Code::PERMISSION_DENIED, Code::CANCELLED, Code::NOT_FOUND})
        check(Scenario{}.run({{{code, "failure", "other"}}}).status.error_code() == code, "permanent error");
    for (const auto ack : {Ack::zero, Ack::wrong})
        check(Scenario{}.run({{grpc::Status::OK, 0ms, ack}}).status.error_code() == Code::DATA_LOSS, "bad ACK");
    Scenario once;
    once.config.max_attempts = 1;
    check(!once.run({down}).status.ok() && once.delays.empty(), "disabled retries");
    Scenario cap;
    cap.config.max_attempts = 5;
    cap.config.backoff = 400ms;
    check(!cap.run({down, down, down, down, down}).status.ok() &&
          cap.delays == std::vector<Millis>{400ms, 800ms, 1s, 1s}, "backoff or attempt cap");
    Scenario partial;
    check(partial.run({timeout, ok}).status.ok() && partial.limits == std::vector<Millis>{2s, 1900ms}, "remaining time");
    Scenario budget;
    budget.config.retry_budget = 100ms;
    check(!budget.run({down}).status.ok() && budget.delays.empty() && budget.limits.front() == 100ms,
          "no room after backoff");
    Scenario tick;
    tick.until_tick = 101ms;
    check(tick.run({down, ok}).status.ok() && tick.limits == std::vector<Millis>{101ms, 1ms}, "next tick");
    Scenario expired;
    expired.until_tick = 0ms;
    check(expired.run({}).status.error_code() == Code::DEADLINE_EXCEEDED, "expired before first call");
    Scenario late;
    late.oversleep = 4s;
    check(!late.run({down}).status.ok() && late.delays.size() == 1, "late wakeup");
    Scenario stop;
    stop.interrupt = true;
    check(stop.run({down}).interrupted && stop.delays.size() == 1, "interrupt backoff");
    std::cout << "PASS immutable samples, error classification, ACK checks, attempts, deadlines, backoff, stop\n";
}
