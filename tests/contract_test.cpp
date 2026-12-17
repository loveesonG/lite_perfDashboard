#include "common/config.hpp"
#include "common/query.hpp"
#include "common/sample.hpp"
#include <chrono>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
void bad_config(const std::string& text) {
    std::istringstream input(text);
    try { (void)lite::parse_worker_config(input); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("accepted invalid config");
}
} // namespace

int main() {
    using namespace std::chrono_literals;
    const std::string base = "endpoint=127.0.0.1:50052\nhost_id=Node-01\n";
    std::istringstream input(base + "count=5\n");
    const auto config = lite::parse_worker_config(input);
    check(config.count == 5 && config.interval == 5s && config.client.deadline == 2s, "defaults");
    check(config.max_attempts == 3 && config.backoff == 100ms && config.retry_budget == 4s, "retry defaults");
    std::istringstream fast(base + "interval_ms=1000\ndeadline_ms=700\n");
    check(lite::parse_worker_config(fast).retry_budget == 999ms, "budget capped by interval");
    std::istringstream short_rpc(base + "deadline_ms=20\n");
    check(lite::parse_worker_config(short_rpc).retry_budget == 40ms, "budget from deadline");
    std::istringstream single(base + "max_attempts=1\nbackoff_ms=1\nretry_budget_ms=1\n");
    const auto once = lite::parse_worker_config(single);
    check(once.max_attempts == 1 && once.backoff == 1ms && once.retry_budget == 1ms, "retry minima");
    std::istringstream upper(base + "max_attempts=5\nbackoff_ms=1000\nretry_budget_ms=4999\n");
    const auto top = lite::parse_worker_config(upper);
    check(top.max_attempts == 5 && top.backoff == 1s && top.retry_budget == 4999ms, "retry maxima");
    for (const auto* bad : {"max_attempts=0", "max_attempts=6", "max_attempts=2x", "backoff_ms=0",
                            "backoff_ms=1001", "retry_budget_ms=0", "retry_budget_ms=5000",
                            "retry_budget_ms=5001", "max_attempts=1\nmax_attempts=2"})
        bad_config(base + bad + "\n");
    bad_config(base + "count=3x\n");
    bad_config(base + "host_id=Other\n");
    bad_config(base + "interval_ms=1000\n");
    bad_config(base + "extra=1\n");
    bad_config("endpoint=0.0.0.0:50052\nhost_id=test\n");
    bad_config("endpoint=127.0.0.1:50051\nhost_id=test\n");
    bad_config("endpoint=127.0.0.1:65536\nhost_id=test\n");
    check(lite::valid_host(std::string(64, 'x')) && !lite::valid_host(std::string(65, 'x')) &&
          !lite::valid_host("a b") && !lite::valid_host("") && !lite::valid_host("a\""), "host");
    lite::v1::MonitorInfo s;
    s.set_host_id("Node-01");
    s.set_ts_ms(1);
    s.set_logical_cpu_count(1);
    s.set_mem_total_bytes(1);
    s.set_sample_id(lite::new_sample_id());
    s.mutable_mem_available_bytes()->set_value(0);
    check(!lite::valid_sample(s), "missing CPU");
    s.mutable_cpu_percent()->set_value(0);
    check(lite::valid_sample(s), "explicit zeros");
    check(lite::sample_json(s).find("\"cpu_percent\":0,") != std::string::npos, "JSON zero");
    s.clear_mem_available_bytes();
    check(!lite::valid_sample(s), "missing memory");
    s.mutable_mem_available_bytes()->set_value(2);
    check(!lite::valid_sample(s), "available > total");
    s.mutable_mem_available_bytes()->set_value(1);
    for (const double value : {-1.0, 101.0, std::numeric_limits<double>::infinity(),
                               std::numeric_limits<double>::quiet_NaN()}) {
        s.mutable_cpu_percent()->set_value(value);
        check(!lite::valid_sample(s), "bad CPU");
    }
    s.mutable_cpu_percent()->set_value(100);
    check(lite::valid_sample(s), "inclusive bounds");
    check(!s.has_procfs() && lite::sample_json(s).find("\"procfs\"") == std::string::npos, "legacy JSON");
    auto& metrics = *s.mutable_procfs();
    check(lite::valid_sample(s) && lite::sample_json(s).find("\"load\"") == std::string::npos, "missing groups not zero");
    metrics.mutable_load()->set_five(2.5);
    metrics.add_cores()->set_cpu_id(0);
    metrics.add_cores()->set_cpu_id(5);
    auto& disk = *metrics.add_disks();
    disk.set_name("nvme0n1");
    disk.set_major(259);
    disk.set_read_bytes_per_sec(4096);
    auto& net = *metrics.add_interfaces();
    net.set_name("eth0");
    net.set_tx_bytes_per_sec(10.75);
    metrics.add_softirqs()->set_name("NET_RX");
    check(lite::valid_sample(s) && lite::sample_json(s).find("\"one\":0,\"five\":2.5") != std::string::npos &&
          lite::sample_json(s).find("\"tx_bytes_per_sec\":10.75") != std::string::npos, "extended JSON");
    lite::v1::MonitorInfo decoded;
    check(decoded.ParseFromString(s.SerializeAsString()) && lite::sample_json(decoded) == lite::sample_json(s), "wire round trip");
    metrics.mutable_cores(1)->set_cpu_id(0);
    check(!lite::valid_sample(s), "duplicate CPU ID");
    metrics.mutable_cores(1)->set_cpu_id(5);
    metrics.mutable_cores(0)->set_percent(101);
    check(!lite::valid_sample(s), "per-core bound");
    metrics.mutable_cores(0)->set_percent(0);
    metrics.mutable_load()->set_fifteen(-1);
    check(!lite::valid_sample(s), "negative load");
    metrics.mutable_load()->set_fifteen(0);
    disk.set_reads_per_sec(std::numeric_limits<double>::infinity());
    check(!lite::valid_sample(s), "nonfinite disk");
    disk.set_reads_per_sec(0);
    net.set_name("bad\"name");
    check(!lite::valid_sample(s), "invalid name");
    net.set_name("eth0");
    metrics.mutable_softirqs(0)->set_events_per_sec(-1);
    check(!lite::valid_sample(s), "negative softirq rate");
    metrics.clear_softirqs();
    for (int i = 0; i <= 256; ++i) metrics.add_softirqs()->set_name("X" + std::to_string(1000 + i));
    check(!lite::valid_sample(s), "vector count cap");
    s.clear_procfs();
    lite::v1::PushReply ack;
    ack.set_sample_id(s.sample_id());
    check(!lite::valid_ack(s, ack), "missing record ID");
    ack.set_record_id(1);
    check(lite::valid_ack(s, ack), "good ACK");
    ack.set_sample_id(lite::new_sample_id());
    check(!lite::valid_ack(s, ack), "wrong sample ID");
    s.set_sample_id(std::string(32, 'F'));
    check(!lite::valid_sample(s), "uppercase key");
    s.set_sample_id("abc");
    check(!lite::valid_sample(s), "short key");
    lite::v1::HistoryRequest history;
    history.set_from_ms(100);
    history.set_to_ms(200);
    history.set_limit(lite::history_max);
    auto& cursor = *history.mutable_cursor();
    cursor.set_ts_ms(100);
    cursor.set_record_id(7);
    cursor.set_upper_id(7);
    check(lite::valid_history(history), "inclusive history lower bound");
    cursor.set_ts_ms(200);
    check(!lite::valid_history(history), "exclusive history upper bound");
    cursor.set_ts_ms(199);
    cursor.set_upper_id(6);
    check(!lite::valid_history(history), "cursor above page watermark");
    check(lite::is_online(16000, 1000, 15000) && !lite::is_online(16001, 1000, 15000), "offline threshold boundary");
    check(lite::is_online(1000, 1001, 15000) && !lite::is_online(1000, 0, 15000), "clock rollback and absent receipt");
    check(lite::health_score(100, 100) == 0 && lite::health_score(0, 0) == 100 &&
          lite::health_score(20, 40) == 70, "score endpoints and weighting");
    std::cout << "PASS config, presence, ranges, IDs, ACK matching, history bounds, offline cutoff, score\n";
}
