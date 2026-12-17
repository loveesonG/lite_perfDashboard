#include "common/config.hpp"
#include "common/number.hpp"
#include "common/query.hpp"
#include "common/rpc.hpp"
#include "common/sample.hpp"
#include "monitor.grpc.pb.h"
#include <google/protobuf/util/json_util.h>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string_view>

namespace {
using namespace std::string_view_literals;
constexpr auto usage = "usage: lite_query latest|health --host HOST --config FILE [--json]\n"
                       "       lite_query history --host HOST --config FILE [--from-ms N] [--to-ms N] [--limit N] [--cursor TS:ID:UPPER] [--json]\n"
                       "       lite_query ranking --config FILE [--limit N] [--json]";

struct Args {
    std::map<std::string_view,std::string_view> values;
    bool json{};
    std::string_view take(std::string_view key, bool required=false) {
        const auto it=values.find(key);
        if (it==values.end()) {
            if (required) throw std::invalid_argument(usage);
            return {};
        }
        const auto result=it->second;
        values.erase(it);
        return result;
    }
    void complete() const { if (!values.empty()) throw std::invalid_argument(usage); }
};

template<class T> T number(std::string_view raw) {
    const auto n=lite::decimal<T>(raw);
    if (!n) throw std::invalid_argument("invalid unsigned number");
    return *n;
}
std::int64_t milliseconds(std::string_view raw) {
    const auto n=number<std::uint64_t>(raw);
    if (n>static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::invalid_argument("millisecond timestamp too large");
    return static_cast<std::int64_t>(n);
}

void read_cursor(std::string_view raw,lite::v1::HistoryCursor& c) {
    const auto a=raw.find(':');
    const auto b=a==raw.npos ? raw.npos : raw.find(':',a+1);
    if (a==raw.npos || b==raw.npos) throw std::invalid_argument("invalid cursor; expected TS:ID:UPPER");
    c.set_ts_ms(milliseconds(raw.substr(0,a)));
    c.set_record_id(number<std::uint64_t>(raw.substr(a+1,b-a-1)));
    c.set_upper_id(number<std::uint64_t>(raw.substr(b+1)));
}

void check_record(const lite::v1::Record& record, std::string_view host) {
    if (!record.record_id() || !lite::valid_sample(record.sample()) || record.sample().host_id()!=host)
        throw std::runtime_error("invalid record");
}
void record_json(const lite::v1::Record& row) {
    std::cout << "{\"record_id\":" << row.record_id() << ",\"sample\":" << lite::sample_json(row.sample()) << '}';
}

int failed(std::string_view name,const grpc::Status& status) {
    std::cerr << name << " failed grpc_code=" << status.error_code();
    if (status.error_code() == grpc::StatusCode::NOT_FOUND) std::cerr << " NOT_FOUND";
    std::cerr << '\n';
    return 1;
}

void print_health_json(const google::protobuf::Message& result) {
    google::protobuf::util::JsonPrintOptions options;
    options.preserve_proto_field_names = true;
    options.always_print_primitive_fields = true;
    std::string out;
    if (!google::protobuf::util::MessageToJsonString(result,&out,options).ok())
        throw std::runtime_error("cannot encode response as JSON");
    std::cout << out << '\n';
}
} // namespace

int main(int argc,char** argv) try {
    if (argc<2) throw std::invalid_argument(usage);
    const std::string_view action=argv[1];
    if (action!="latest"sv && action!="history"sv && action!="health"sv && action!="ranking"sv)
        throw std::invalid_argument(usage);
    Args options;
    for (int i=2;i<argc;++i) {
        const std::string_view arg=argv[i];
        if (arg=="--json"sv && !options.json) options.json=true;
        else if (arg=="--json"sv || !arg.starts_with("--"sv) || i+1>=argc ||
                 std::string_view(argv[i+1]).empty() || std::string_view(argv[i+1]).starts_with("--"sv) ||
                 !options.values.emplace(arg,argv[i+1]).second) throw std::invalid_argument(usage);
        else ++i;
    }
    const auto file=options.take("--config",true);
    const auto host=action=="ranking"sv ? std::string_view{} : options.take("--host",true);
    if (action!="ranking"sv && !lite::valid_host(host)) throw std::invalid_argument("invalid host_id");
    const auto config=lite::client_config(std::string(file));
    auto stub=lite::v1::QueryService::NewStub(lite::make_channel(config));
    grpc::ClientContext context;
    lite::prepare(context,config);
    if (action=="latest"sv) {
        options.complete();
        lite::v1::LatestRequest req;
        req.set_host_id(host.data(),host.size());
        lite::v1::Record res;
        const auto status=stub->GetLatest(&context,req,&res);
        if (!status.ok()) return failed("GetLatest",status);
        check_record(res,host);
        if (options.json) { record_json(res); std::cout << '\n'; }
        else std::cout << res.DebugString();
    } else if (action=="history"sv) {
        lite::v1::HistoryRequest req;
        req.set_host_id(host.data(),host.size());
        if (const auto v=options.take("--from-ms");!v.empty()) req.set_from_ms(milliseconds(v));
        if (const auto v=options.take("--to-ms");!v.empty()) req.set_to_ms(milliseconds(v));
        if (const auto v=options.take("--limit");!v.empty()) req.set_limit(number<std::uint32_t>(v));
        if (const auto v=options.take("--cursor");!v.empty()) read_cursor(v,*req.mutable_cursor());
        options.complete();
        if (!lite::valid_history(req)) throw std::invalid_argument("invalid history request");
        lite::v1::HistoryReply res;
        const auto status=stub->GetHistory(&context,req,&res);
        if (!status.ok()) return failed("GetHistory",status);
        for (const auto& row:res.records()) check_record(row,host);
        if (options.json) {
            std::cout << "{\"records\":[";
            for (int i=0;i<res.records_size();++i) {
                if (i) std::cout << ',';
                record_json(res.records(i));
            }
            std::cout << "],\"next_cursor\":";
            if (res.has_next_cursor()) {
                const auto& c=res.next_cursor();
                std::cout << '"' << c.ts_ms() << ':' << c.record_id() << ':' << c.upper_id() << '"';
            } else std::cout << "null";
            std::cout << "}\n";
        } else {
            std::cout << res.DebugString();
            if (res.has_next_cursor()) {
                const auto& c=res.next_cursor();
                std::cout << "next --cursor " << c.ts_ms() << ':' << c.record_id() << ':' << c.upper_id() << '\n';
            }
        }
    } else if (action=="health"sv) {
        options.complete();
        lite::v1::HealthRequest req;
        req.set_host_id(host.data(),host.size());
        lite::v1::HealthReply res;
        const auto status=stub->GetHealth(&context,req,&res);
        if (!status.ok()) return failed("GetHealth",status);
        if (options.json) print_health_json(res);
        else std::cout << res.DebugString();
    } else {
        lite::v1::RankingRequest req;
        if (const auto v=options.take("--limit");!v.empty()) req.set_limit(number<std::uint32_t>(v));
        options.complete();
        if (req.limit()>lite::ranking_max) throw std::invalid_argument("invalid ranking limit");
        lite::v1::RankingReply res;
        const auto status=stub->GetRanking(&context,req,&res);
        if (!status.ok()) return failed("GetRanking",status);
        if (options.json) print_health_json(res);
        else std::cout << res.DebugString();
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 2;
}
