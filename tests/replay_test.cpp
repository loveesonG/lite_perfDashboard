// Explicit live test. Use a new host prefix and an isolated Manager, never a production database.
#include "common/config.hpp"
#include "common/rpc.hpp"
#include "common/sample.hpp"
#include "monitor.grpc.pb.h"
#include <chrono>
#include <cmath>
#include <cstdint>
#include <future>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Code = grpc::StatusCode;
using Sample = lite::v1::MonitorInfo;
struct Response {
    Code code;
    std::uint64_t id;
};
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
Sample make_sample(const std::string& host) {
    Sample s;
    s.set_host_id(host);
    s.set_sample_id(lite::new_sample_id());
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    s.set_ts_ms(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
    s.mutable_cpu_percent()->set_value(100.0 / 3.0);
    s.set_logical_cpu_count(4);
    s.set_mem_total_bytes(8192);
    s.mutable_mem_available_bytes()->set_value(4096);
    return s;
}
} // namespace

int main(int argc, char** argv) try {
    const std::string mode = argc == 4 ? argv[3] : "";
    check(argc == 3 || (argc == 4 && (mode == "repeat" || mode == "rebind")),
          "usage: replay_test QUERY.conf HOST [repeat|rebind]");
    const auto config = lite::client_config(argv[1]);
    const std::string host = argv[2];
    check(lite::valid_host(host), "invalid test host");
    const auto channel = lite::make_channel(config);
    const auto push = lite::v1::PushService::NewStub(channel);
    const auto query = lite::v1::QueryService::NewStub(channel);
    const auto send = [&](const Sample& s) {
        grpc::ClientContext ctx;
        lite::prepare(ctx, config);
        lite::v1::PushReply ack;
        const auto status = push->Push(&ctx, s, &ack);
        check(status.ok() ? lite::valid_ack(s, ack) : (!ack.record_id() && ack.sample_id().empty()), "bad ACK");
        return Response{status.error_code(), ack.record_id()};
    };
    const auto latest = [&](const std::string& name, Code expected) {
        grpc::ClientContext ctx;
        lite::prepare(ctx, config);
        lite::v1::LatestRequest filter;
        filter.set_host_id(name);
        lite::v1::Record row;
        const auto status = query->GetLatest(&ctx, filter, &row);
        check(status.error_code() == expected, "unexpected GetLatest status; use fresh test hosts");
        if (status.ok()) check(row.record_id() && lite::valid_sample(row.sample()) && row.sample().host_id() == name,
                               "bad query record");
        return row;
    };
    if (mode == "rebind") {
        const auto base = make_sample(host).ts_ms();
        for (unsigned i = 0; i < 16; ++i) {
            auto s = make_sample(i % 2 ? host : std::string(64, 'z'));
            s.set_ts_ms(base + i);
            s.set_logical_cpu_count(i + 1);
            s.mutable_cpu_percent()->set_value(i * 0.25);
            s.set_mem_total_bytes((1ULL << 40) + i);
            s.mutable_mem_available_bytes()->set_value(i);
            // SQL NULL, large BLOB, present but empty BLOB, small BLOB.
            if (i % 4 == 1) {
                for (unsigned j = 0; j < 6000; ++j) {
                    auto* core = s.mutable_procfs()->add_cores();
                    core->set_cpu_id(j);
                    core->set_percent(12.5);
                }
                s.set_logical_cpu_count(6000);
            } else if (i % 4 == 2) {
                (void)s.mutable_procfs();
            } else if (i % 4 == 3) {
                s.mutable_procfs()->mutable_ebpf()->set_forks_per_sec(i);
            }
            const auto first = send(s);
            const auto again = send(s);
            check(first.code == Code::OK && again.code == Code::OK && first.id == again.id, "bad duplicate");
            const auto row = latest(s.host_id(), Code::OK);
            check(row.record_id() == first.id && row.sample().SerializeAsString() == s.SerializeAsString(),
                  "incorrectly rebound sample");
        }
        std::cout << "PASS 16 rebindings and replays\n";
        return 0;
    }
    if (mode == "repeat") {
        const auto row = latest(host, Code::OK);
        const auto reply = send(row.sample());
        check(reply.code == Code::OK && reply.id == row.record_id(), "replay changed ID");
        std::cout << "repeat record_id=" << reply.id << " sample_id=" << row.sample().sample_id() << '\n';
        return 0;
    }
    check(lite::valid_host(host + "-other"), "test prefix too long");
    for (const auto& name : {host, host + "-other", host + "-race"}) latest(name, Code::NOT_FOUND);

    // Concurrent calls share the stub, but each has an independent context, reply and input copy.
    const auto race = [&](const Sample& a, const Sample& b, bool mixed) {
        constexpr std::size_t count = 8;
        std::latch start(1);
        std::vector<std::future<Response>> replies;
        replies.reserve(count);
        try {
            for (std::size_t i = 0; i < count; ++i)
                replies.push_back(std::async(std::launch::async, [&, s = (i % 2 ? b : a)] {
                    start.wait();
                    return send(s);
                }));
        } catch (...) {
            start.count_down();
            throw;
        }
        start.count_down();
        std::vector<Response> results;
        for (auto& f : replies) results.push_back(f.get());
        const auto row = latest(a.host_id(), Code::OK);
        const auto stored = row.sample().SerializeAsString();
        std::size_t successes = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const bool winner = (i % 2 ? b : a).SerializeAsString() == stored;
            const auto [code, id] = results[i];
            check(winner ? (code == Code::OK && id == row.record_id()) : (code == Code::ALREADY_EXISTS && !id),
                  "concurrent ACK disagrees with stored winner");
            if (winner) ++successes;
        }
        check(successes == (mixed ? count / 2 : count), "incorrect number of winners");
        std::cout << (mixed ? "mixed" : "identical") << " ok=" << successes << " conflict=" << count - successes
                  << " record_id=" << row.record_id() << " sample_id=" << a.sample_id() << '\n';
        return row.record_id();
    };

    auto original = make_sample(host);
    auto& metrics = *original.mutable_procfs();
    metrics.add_cores()->set_percent(37);
    metrics.mutable_load()->set_one(1.25);
    auto& disk = *metrics.add_disks();
    disk.set_name("vda");
    disk.set_read_bytes_per_sec(128.25);
    auto& net = *metrics.add_interfaces();
    net.set_name("eth0");
    net.set_rx_bytes_per_sec(12.5);
    auto& softirq = *metrics.add_softirqs();
    softirq.set_name("NET_RX");
    softirq.set_events_per_sec(2.5);
    metrics.mutable_ebpf()->set_switches_per_sec(128.5);
    auto& gpu = *metrics.add_gpus();
    gpu.set_uuid("GPU-test");
    gpu.mutable_utilization_percent()->set_value(0);
    const auto id = race(original, original, false);
    const auto reject = [&](auto change) {
        auto modified = original;
        change(modified);
        check(lite::valid_sample(modified) && send(modified).code == Code::ALREADY_EXISTS, "changed content accepted");
    };
    reject([](Sample& s) { s.set_ts_ms(s.ts_ms() + 1); });
    reject([](Sample& s) { s.mutable_cpu_percent()->set_value(std::nextafter(s.cpu_percent().value(), 100.0)); });
    reject([](Sample& s) { s.set_logical_cpu_count(5); });
    reject([](Sample& s) { s.set_mem_total_bytes(8193); });
    reject([](Sample& s) { s.mutable_mem_available_bytes()->set_value(4095); });
    reject([](Sample& s) { s.clear_procfs(); });
    reject([](Sample& s) { s.mutable_procfs()->mutable_cores(0)->set_percent(38); });
    reject([](Sample& s) { s.mutable_procfs()->mutable_load()->set_one(1.5); });
    reject([](Sample& s) { s.mutable_procfs()->mutable_disks(0)->set_read_bytes_per_sec(128.5); });
    reject([](Sample& s) { s.mutable_procfs()->mutable_interfaces(0)->set_rx_bytes_per_sec(12.75); });
    reject([](Sample& s) { s.mutable_procfs()->mutable_softirqs(0)->set_events_per_sec(3.5); });
    reject([](Sample& s) { s.mutable_procfs()->mutable_ebpf()->set_forks_per_sec(1); });
    reject([](Sample& s) { s.mutable_procfs()->mutable_gpus(0)->mutable_utilization_percent()->set_value(1); });
    auto invalid = original;
    invalid.mutable_procfs()->add_cores()->set_cpu_id(0);
    check(send(invalid).code == Code::INVALID_ARGUMENT, "invalid M2 payload accepted");
    const auto unchanged = latest(host, Code::OK);
    check(unchanged.record_id() == id && unchanged.sample().SerializeAsString() == original.SerializeAsString(),
          "conflict changed existing row");
    auto other = original;
    other.set_host_id(host + "-other");
    const auto separate = send(other);
    check(separate.code == Code::OK && separate.id != id, "same key crossed host boundary");
    std::cout << "fields_rejected=13 other_record_id=" << separate.id << '\n';
    const auto a = make_sample(host + "-race");
    auto b = a;
    b.mutable_cpu_percent()->set_value(25.0);
    race(a, b, true);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
