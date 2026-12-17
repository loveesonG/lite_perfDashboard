#include "common/config.hpp"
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
    std::cout << "PASS config, presence, ranges, IDs, ACK matching\n";
}
