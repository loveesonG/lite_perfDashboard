#include "common/config.hpp"
#include "common/rpc.hpp"
#include "common/sample.hpp"
#include "monitor.grpc.pb.h"
#include "worker/procfs.hpp"
#include "worker/optional.hpp"
#include "worker/retry.hpp"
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
#include <utility>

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
template<class Value>
Value read_proc(const char* path, Value (*parse)(std::istream&)) {
    std::ifstream file(path);
    return parse(file);
}

class Elapsed {
public:
    double next() {
        const auto now = Clock::now();
        const auto before = std::exchange(previous_, now);
        return before ? std::chrono::duration<double>(now - *before).count() : 0;
    }
private:
    std::optional<Clock::time_point> previous_;
};

class Collector {
    lite::Extras extras_;
public:
    explicit Collector(const lite::WorkerConfig& cfg) : extras_(cfg.ebpf, cfg.gpu) {}
    std::optional<lite::v1::MonitorInfo> collect(const std::string& host, bool warmup = false) {
        const auto stat = read_proc("/proc/stat", lite::parse_cpus);
        if (warmup && !stat.total) throw std::runtime_error("cannot establish CPU baseline");
        const auto cpu = cpu_.observe(stat.total);
        const auto cores = cores_.observe(stat.cores);
        const auto load = read_proc("/proc/loadavg", lite::parse_load);
        auto disks = read_proc("/proc/diskstats", lite::parse_disks);
        const auto disk_rates = disks_.observe(std::move(disks), disk_clock_.next());
        auto net = read_proc("/proc/net/dev", lite::parse_interfaces);
        const auto net_rates = net_.observe(std::move(net), net_clock_.next());
        auto soft = read_proc("/proc/softirqs", lite::parse_softirqs);
        const auto soft_rates = soft_.observe(std::move(soft), soft_clock_.next());
        lite::v1::MonitorInfo s;
        extras_.collect(*s.mutable_procfs(), warmup);
        if (!cpu || warmup) return std::nullopt;
        const auto mem = read_proc("/proc/meminfo", lite::parse_memory);
        const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
        const auto end = std::chrono::system_clock::now().time_since_epoch();
        if (!mem || online <= 0 || online > std::numeric_limits<std::uint32_t>::max()) return std::nullopt;

        s.set_host_id(host);
        s.set_ts_ms(std::chrono::duration_cast<std::chrono::milliseconds>(end).count());
        s.set_sample_id(lite::new_sample_id());
        s.mutable_cpu_percent()->set_value(*cpu);
        s.set_logical_cpu_count(static_cast<std::uint32_t>(online));
        s.set_mem_total_bytes(mem->total_bytes);
        s.mutable_mem_available_bytes()->set_value(mem->available_bytes);
        auto& p = *s.mutable_procfs();
        for (const auto& [id, percent] : cores) {
            auto& item = *p.add_cores();
            item.set_cpu_id(id);
            item.set_percent(percent);
        }
        if (load) {
            p.mutable_load()->set_one((*load)[0]);
            p.mutable_load()->set_five((*load)[1]);
            p.mutable_load()->set_fifteen((*load)[2]);
        }
        for (const auto& [id, rate] : disk_rates) {
            auto& item = *p.add_disks();
            item.set_major(id.first);
            item.set_minor(id.second);
            item.set_name(rate.name);
            item.set_read_bytes_per_sec(rate.values[0]);
            item.set_write_bytes_per_sec(rate.values[1]);
            item.set_reads_per_sec(rate.values[2]);
            item.set_writes_per_sec(rate.values[3]);
        }
        for (const auto& [name, rate] : net_rates) {
            auto& item = *p.add_interfaces();
            item.set_name(name);
            item.set_rx_bytes_per_sec(rate[0]);
            item.set_tx_bytes_per_sec(rate[1]);
            item.set_rx_packets_per_sec(rate[2]);
            item.set_tx_packets_per_sec(rate[3]);
        }
        for (const auto& [name, rate] : soft_rates) {
            auto& item = *p.add_softirqs();
            item.set_name(name);
            item.set_events_per_sec(rate);
        }
        return s;
    }
private:
    lite::CpuWindow cpu_;
    lite::CoreWindows cores_;
    lite::DiskWindow disks_;
    lite::NetWindow net_;
    lite::SoftirqWindow soft_;
    Elapsed disk_clock_, net_clock_, soft_clock_;
};

void report(const lite::v1::MonitorInfo& sample, std::uint64_t frame, const lite::Delivery& result) {
    std::cout << "{\"event\":\"push\",\"attempt\":" << frame
              << ",\"rpc_attempts\":" << result.attempts << ",\"rpc_codes\":[";
    for (std::size_t i = 0; i < result.attempts; ++i)
        std::cout << (i ? "," : "") << result.codes[i];
    std::cout << "],\"grpc_code\":" << result.status.error_code()
              << ",\"ok\":" << (result.status.ok() ? "true" : "false")
              << ",\"sample\":" << lite::sample_json(sample);
    if (result.status.ok()) {
        std::cout << ",\"record_id\":" << result.ack.record_id()
                  << ",\"ack_sample_id\":\"" << result.ack.sample_id() << '"';
    } else {
        if (result.interrupted) std::cout << ",\"interrupted\":true";
        std::cerr << "Push failed attempt=" << frame << " grpc_code=" << result.status.error_code()
                  << " rpc_attempts=" << result.attempts << '\n';
    }
    std::cout << '}' << std::endl;
}

int run(const lite::WorkerConfig& config) {
    sigset_t stops;
    ::sigemptyset(&stops);
    ::sigaddset(&stops, SIGTERM);
    ::sigaddset(&stops, SIGINT);
    if (::pthread_sigmask(SIG_BLOCK, &stops, nullptr) != 0)
        throw std::runtime_error("cannot block shutdown signals");
    auto stub = lite::v1::PushService::NewStub(lite::make_channel(config.client));
    Collector collector(config);
    (void)collector.collect(config.host, true);
    auto tick = Clock::now() + config.interval;
    std::cout << "{\"event\":\"warmup\",\"interval_ms\":" << config.interval.count() << '}' << std::endl;
    const lite::WaitUntil wait = [&stops](lite::RetryTime until) { return wait_for_tick(stops, until); };
    std::uint64_t frames = 0, failures = 0;
    unsigned consecutive_misses = 0;
    while ((config.count == 0 || frames < config.count) && wait(tick)) {
        const auto sample = collector.collect(config.host);
        if (sample && lite::valid_sample(*sample)) {
            consecutive_misses = 0;
            // All attempts use this immutable sample, including its original ID and timestamp.
            const auto result = lite::send_sample(*stub, *sample, config, tick + config.interval, wait);
            report(*sample, ++frames, result);
            if (!result.status.ok()) ++failures;
            if (result.interrupted) break;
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
    return failures || (config.count && frames != config.count) ? 1 : 0;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 2) throw std::invalid_argument("usage: lite_worker WORKER.conf");
    return run(lite::worker_config(argv[1]));
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 2;
}
