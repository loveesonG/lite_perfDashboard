// Explicit integration probe; never run by CTest against a live database.
#include "common/config.hpp"
#include "common/rpc.hpp"
#include "common/sample.hpp"
#include "monitor.grpc.pb.h"
#include <chrono>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using Code = grpc::StatusCode;
using Sample = lite::v1::MonitorInfo;
Sample make_sample(const std::string& host) {
    Sample s;
    s.set_host_id(host);
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    s.set_ts_ms(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
    s.set_sample_id(lite::new_sample_id());
    s.mutable_cpu_percent()->set_value(0);
    s.set_logical_cpu_count(1);
    s.set_mem_total_bytes(1024);
    s.mutable_mem_available_bytes()->set_value(0);
    return s;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 4) throw std::invalid_argument(
        "usage: rpc_probe QUERY.conf HOST invalid|denied|unavailable|ordering");
    const auto cfg = lite::client_config(argv[1]);
    const std::string host = argv[2];
    if (!lite::valid_host(host)) throw std::invalid_argument("invalid test host");
    const std::string mode = argv[3];
    const auto channel = lite::make_channel(cfg);
    auto push = lite::v1::PushService::NewStub(channel);
    auto query = lite::v1::QueryService::NewStub(channel);
    const auto send = [&](const char* label, const Sample& s, Code expected) {
        grpc::ClientContext ctx;
        lite::prepare(ctx, cfg);
        lite::v1::PushReply ack;
        const auto result = push->Push(&ctx, s, &ack);
        std::cout << label << " grpc_code=" << result.error_code() << " record_id=" << ack.record_id()
                  << " sample_id=" << s.sample_id() << std::endl;
        if (result.error_code() != expected ||
            (result.ok() ? !lite::valid_ack(s, ack) : (ack.record_id() || !ack.sample_id().empty())))
            throw std::runtime_error("unexpected Push status or ACK");
        return ack.record_id();
    };
    const auto latest = [&](const std::string& filter, Code expected) {
        grpc::ClientContext ctx;
        lite::prepare(ctx, cfg);
        lite::v1::LatestRequest request;
        request.set_host_id(filter);
        lite::v1::Record row;
        const auto result = query->GetLatest(&ctx, request, &row);
        std::cout << "latest grpc_code=" << result.error_code() << " record_id=" << row.record_id() << std::endl;
        if (result.error_code() != expected || (!result.ok() && (row.record_id() || row.has_sample())))
            throw std::runtime_error("unexpected GetLatest response");
        return row;
    };
    const auto s = make_sample(host);
    if (mode == "invalid") {
        const auto reject = [&](const char* label, auto change) {
            auto bad = s;
            change(bad);
            send(label, bad, Code::INVALID_ARGUMENT);
        };
        reject("empty_host", [](Sample& v) { v.clear_host_id(); });
        reject("cpu_range", [](Sample& v) { v.mutable_cpu_percent()->set_value(101); });
        reject("cpu_nan", [](Sample& v) { v.mutable_cpu_percent()->set_value(std::numeric_limits<double>::quiet_NaN()); });
        reject("memory_range", [](Sample& v) { v.mutable_mem_available_bytes()->set_value(1025); });
        reject("missing_cpu", [](Sample& v) { v.clear_cpu_percent(); });
        reject("missing_memory", [](Sample& v) { v.clear_mem_available_bytes(); });
        reject("bad_key", [](Sample& v) { v.set_sample_id("not-a-key"); });
        reject("missing_cpu_count", [](Sample& v) { v.clear_logical_cpu_count(); });
        reject("missing_ts", [](Sample& v) { v.clear_ts_ms(); });
        latest("", Code::INVALID_ARGUMENT);
        latest(host, Code::NOT_FOUND);
    } else if (mode == "denied") {
        latest(host, Code::NOT_FOUND); // SELECT must work: not a connection failure.
        send("insert_denied", s, Code::INTERNAL);
        latest(host, Code::NOT_FOUND);
    } else if (mode == "unavailable") {
        latest(host, Code::UNAVAILABLE);
        send("unavailable", s, Code::UNAVAILABLE);
    } else if (mode == "ordering") {
        latest(host, Code::NOT_FOUND);
        const auto first = send("zero_values", s, Code::OK);
        const auto first_row = latest(host, Code::OK);
        if (first_row.record_id() != first || first_row.sample().SerializeAsString() != s.SerializeAsString())
            throw std::runtime_error("explicit zero did not round-trip");
        if (send("replay", s, Code::OK) != first) throw std::runtime_error("replay returned new ID");
        auto conflict = s;
        conflict.set_ts_ms(s.ts_ms() + 1);
        send("conflict", conflict, Code::ALREADY_EXISTS);
        auto tied = s;
        tied.set_sample_id(lite::new_sample_id());
        tied.mutable_cpu_percent()->set_value(100);
        const auto winner = send("same_ms", tied, Code::OK);
        auto late = s;
        late.set_sample_id(lite::new_sample_id());
        late.set_ts_ms(s.ts_ms() - 1);
        send("late", late, Code::OK);
        const auto row = latest(host, Code::OK);
        if (row.record_id() != winner || row.sample().SerializeAsString() != tied.SerializeAsString())
            throw std::runtime_error("incorrect latest ordering");
    } else throw std::invalid_argument("unknown probe mode");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
