#include "common/config.hpp"
#include "common/rpc.hpp"
#include "common/sample.hpp"
#include "monitor.grpc.pb.h"
#include "worker/procfs.hpp"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <pthread.h>
#include <stdexcept>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;

bool wait_for_tick(const sigset_t& stops, Clock::time_point tick) {
    for (;;) {
        const auto now = Clock::now();
        if (now >= tick) return true;
        const auto left = std::chrono::ceil<std::chrono::nanoseconds>(tick - now);
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(left);
        const timespec delay{seconds.count(), (left - seconds).count()};
        if (::sigtimedwait(&stops, nullptr, &delay) >= 0) return false;
        if (errno != EINTR && errno != EAGAIN) throw std::runtime_error("timer failed");
    }
}
std::optional<lite::CpuTicks> read_cpu() {
    std::ifstream stat("/proc/stat");
    return lite::parse_cpu(stat);
}
std::optional<lite::v1::MonitorInfo> collect(lite::CpuWindow& window, const std::string& host) {
    const auto cpu = window.observe(read_cpu());
    const auto end = std::chrono::system_clock::now().time_since_epoch();
    std::ifstream info("/proc/meminfo");
    const auto mem = lite::parse_memory(info);
    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (!cpu || !mem || online <= 0 || online > std::numeric_limits<std::uint32_t>::max())
        return std::nullopt;
    lite::v1::MonitorInfo s;
    s.set_host_id(host);
    s.set_ts_ms(std::chrono::duration_cast<std::chrono::milliseconds>(end).count());
    s.set_sample_id(lite::new_sample_id());
    s.mutable_cpu_percent()->set_value(*cpu);
    s.set_logical_cpu_count(static_cast<std::uint32_t>(online));
    s.set_mem_total_bytes(mem->total_bytes);
    s.mutable_mem_available_bytes()->set_value(mem->available_bytes);
    return s;
}

bool push(lite::v1::PushService::Stub& stub, const lite::ClientConfig& client,
          const lite::v1::MonitorInfo& sample, std::uint64_t attempt) {
    grpc::ClientContext context;
    lite::prepare(context, client);
    lite::v1::PushReply ack;
    const auto status = stub.Push(&context, sample, &ack);
    const bool success = status.ok() && lite::valid_ack(sample, ack);
    std::cout << "{\"event\":\"push\",\"attempt\":" << attempt
              << ",\"grpc_code\":" << status.error_code() << ",\"ok\":" << (success ? "true" : "false")
              << ",\"sample\":" << lite::sample_json(sample);
    if (success) {
        std::cout << ",\"record_id\":" << ack.record_id() << ",\"ack_sample_id\":\"" << ack.sample_id() << '"';
    } else {
        std::cerr << (status.ok() ? "invalid ACK" : "Push failed") << " attempt=" << attempt
                  << " grpc_code=" << status.error_code() << '\n';
    }
    std::cout << '}' << std::endl;
    return success;
}

int run(const lite::WorkerConfig& config) {
    sigset_t stops;
    ::sigemptyset(&stops);
    ::sigaddset(&stops, SIGTERM);
    ::sigaddset(&stops, SIGINT);
    if (::pthread_sigmask(SIG_BLOCK, &stops, nullptr) != 0)
        throw std::runtime_error("cannot block shutdown signals");
    auto stub = lite::v1::PushService::NewStub(lite::make_channel(config.client));
    lite::CpuWindow window;
    const auto first = read_cpu();
    if (!first) throw std::runtime_error("cannot establish CPU baseline");
    (void)window.observe(first);
    auto tick = Clock::now() + config.interval;
    std::cout << "{\"event\":\"warmup\",\"interval_ms\":" << config.interval.count() << '}' << std::endl;
    std::uint64_t attempts = 0, failures = 0;
    unsigned consecutive_misses = 0;
    while ((config.count == 0 || attempts < config.count) && wait_for_tick(stops, tick)) {
        const auto sample = collect(window, config.host);
        if (sample && lite::valid_sample(*sample)) {
            consecutive_misses = 0;
            if (!push(*stub, config.client, *sample, ++attempts)) ++failures;
        } else {
            std::cerr << "no valid sample; skipped window\n";
            if (config.count && ++consecutive_misses >= 3) return 2;
        }
        tick += config.interval;
        const auto now = Clock::now();
        if (tick <= now) {
            const auto missed = (now - tick) / config.interval + 1;
            tick += missed * config.interval;
            std::cerr << "skipped late ticks=" << missed << '\n';
        }
    }
    return failures || (config.count && attempts != config.count) ? 1 : 0;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 2) throw std::invalid_argument("usage: lite_worker WORKER.conf");
    return run(lite::worker_config(argv[1]));
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 2;
}
