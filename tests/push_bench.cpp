// Driven by benchmark.py only. Closed-loop, one in-flight Push per thread.
#include "common/number.hpp"
#include "common/rpc.hpp"
#include "common/sample.hpp"
#include "monitor.grpc.pb.h"
#include <algorithm>
#include <chrono>
#include <future>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using Sample = lite::v1::MonitorInfo;
Sample payload(const std::string& host) {
    Sample s;
    s.set_host_id(host);
    s.set_logical_cpu_count(16);
    s.mutable_cpu_percent()->set_value(28.5);
    s.set_mem_total_bytes(32ULL << 30);
    s.mutable_mem_available_bytes()->set_value(16ULL << 30);
    auto& p = *s.mutable_procfs();
    p.mutable_load()->set_one(2.5);
    p.mutable_load()->set_five(2);
    p.mutable_load()->set_fifteen(1);
    for (unsigned i = 0; i < 16; ++i) {
        auto& c = *p.add_cores();
        c.set_cpu_id(i);
        c.set_percent(21 + i);
    }
    for (unsigned i = 0; i < 8; ++i) {
        auto& d = *p.add_disks();
        d.set_name("disk" + std::to_string(i));
        d.set_major(8);
        d.set_minor(i);
        d.set_read_bytes_per_sec(8192);
        d.set_write_bytes_per_sec(4096);
        d.set_reads_per_sec(2);
        d.set_writes_per_sec(1);
    }
    for (unsigned i = 0; i < 4; ++i) {
        auto& n = *p.add_interfaces();
        n.set_name("eth" + std::to_string(i));
        n.set_rx_packets_per_sec(125);
        n.set_rx_bytes_per_sec(123456);
        n.set_tx_packets_per_sec(62);
        n.set_tx_bytes_per_sec(65432);
    }
    for (unsigned i = 0; i < 10; ++i) {
        auto& v = *p.add_softirqs();
        v.set_name("IRQ" + std::to_string(i));
        v.set_events_per_sec(150);
    }
    p.mutable_ebpf()->set_switches_per_sec(2301);
    p.mutable_ebpf()->set_forks_per_sec(42);
    p.mutable_ebpf()->set_tcp_retransmits_per_sec(.2);
    auto& g = *p.add_gpus();
    g.set_uuid("GPU-00000000-0000-0000-0000-000000000001");
    g.mutable_memory_total_bytes()->set_value(16ULL << 30);
    g.mutable_memory_used_bytes()->set_value(4ULL << 30);
    g.mutable_memory_reserved_bytes()->set_value(256ULL << 20);
    g.mutable_temperature_c()->set_value(42);
    g.mutable_utilization_percent()->set_value(25);
    g.mutable_power_w()->set_value(65.5);
    return s;
}
struct Result {
    std::string host, key;
    std::uint64_t id;
    double ms;
    std::size_t bytes;
    int code;
};
} // namespace

int main(int argc, char** argv) try {
    if (argc != 4) throw std::invalid_argument("use tests/benchmark.py BUILD_DIR [REQUESTS]");
    const auto cfg = lite::client_config(argv[1]);
    const auto n = lite::decimal<unsigned>(argv[2]).value_or(0);
    const auto total = lite::decimal<unsigned>(argv[3]).value_or(0);
    if (cfg.endpoint == "127.0.0.1:50052" || cfg.endpoint == "127.0.0.1:50053" ||
        !n || n > 16 || total < n || total > 20000 || total % n) throw std::invalid_argument("invalid benchmark");
    const auto stub = lite::v1::PushService::NewStub(lite::make_channel(cfg));
    auto push = [&](Sample& s) {
        s.set_sample_id(lite::new_sample_id());
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        s.set_ts_ms(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
        grpc::ClientContext ctx;
        lite::prepare(ctx, cfg);
        lite::v1::PushReply ack;
        const auto start = Clock::now();
        const auto status = stub->Push(&ctx, s, &ack);
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        const bool ok = status.ok() && lite::valid_ack(s, ack);
        return Result{s.host_id(), s.sample_id(), ok ? ack.record_id() : 0, ms, s.ByteSizeLong(),
                      status.ok() && !ok ? -1 : static_cast<int>(status.error_code())};
    };
    const auto prefix = "bench-" + std::to_string(n) + "-";
    auto warm = payload("warm-" + std::to_string(n));
    for (int i = 0; i < 32; ++i) if (push(warm).code) throw std::runtime_error("warmup failed");
    // Optional barrier outside the timed region, for exact before/after MySQL counters.
    if (std::getenv("LITE_BENCH_BARRIER")) {
        std::cout << "WARM" << std::endl;
        if (std::cin.get() != 'G') throw std::runtime_error("missing benchmark start signal");
    }
    std::latch ready(n), start(1);
    std::vector<std::future<void>> jobs;
    std::vector<Result> results(total);
    std::vector<Sample> samples;
    for (unsigned i = 0; i < n; ++i) samples.push_back(payload(prefix + std::to_string(i)));
    try {
        for (unsigned i = 0; i < n; ++i) jobs.push_back(std::async(std::launch::async, [&, i] {
            ready.count_down();
            start.wait();
            for (unsigned j = i; j < total; j += n) results[j] = push(samples[i]);
        }));
    } catch (...) {
        start.count_down();
        throw;
    }
    ready.wait();
    const auto begin = Clock::now();
    start.count_down();
    for (auto& job : jobs) job.get();
    std::cout << std::chrono::duration<double>(Clock::now() - begin).count() << '\n';
    for (const auto& r : results)
        std::cout << r.host << '\t' << r.key << '\t' << r.id << '\t' << r.ms << '\t' << r.bytes << '\t' << r.code << '\n';
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
