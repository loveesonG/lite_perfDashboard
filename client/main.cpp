#include "common/config.hpp"
#include "common/rpc.hpp"
#include "common/sample.hpp"
#include "monitor.grpc.pb.h"
#include <iostream>
#include <stdexcept>
#include <string_view>

int main(int argc, char** argv) try {
    using namespace std::string_view_literals;
    if ((argc != 6 && argc != 7) || argv[1] != "latest"sv || argv[2] != "--host"sv ||
        argv[4] != "--config"sv || (argc == 7 && argv[6] != "--json"sv))
        throw std::invalid_argument("usage: lite_query latest --host HOST --config QUERY.conf [--json]");
    if (!lite::valid_host(argv[3])) throw std::invalid_argument("invalid host_id");
    const auto config = lite::client_config(argv[5]);
    auto stub = lite::v1::QueryService::NewStub(lite::make_channel(config));
    lite::v1::LatestRequest request;
    request.set_host_id(argv[3]);
    grpc::ClientContext context;
    lite::prepare(context, config);
    lite::v1::Record record;
    const auto status = stub->GetLatest(&context, request, &record);
    if (!status.ok()) {
        std::cerr << "GetLatest failed grpc_code=" << status.error_code();
        if (status.error_code() == grpc::StatusCode::NOT_FOUND) std::cerr << " NOT_FOUND";
        std::cerr << '\n';
        return 1;
    }
    if (!record.record_id() || !lite::valid_sample(record.sample()) ||
        record.sample().host_id() != request.host_id()) throw std::runtime_error("invalid record");
    if (argc == 7) {
        std::cout << "{\"record_id\":" << record.record_id() << ",\"sample\":"
                  << lite::sample_json(record.sample()) << "}\n";
    } else {
        std::cout << record.DebugString();
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 2;
}
