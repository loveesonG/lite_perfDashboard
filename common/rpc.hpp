#pragma once
#include "common/config.hpp"
#include <grpcpp/grpcpp.h>
#include <memory>

namespace lite {
inline std::shared_ptr<grpc::Channel> make_channel(const ClientConfig& config) {
    grpc::ChannelArguments args;
    // Retry connection establishment, never replay a Push with an uncertain outcome.
    args.SetInt(GRPC_ARG_ENABLE_RETRIES, 0);
    args.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 200);
    args.SetInt(GRPC_ARG_MIN_RECONNECT_BACKOFF_MS, 200);
    args.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 800);
    return grpc::CreateCustomChannel(config.endpoint, grpc::InsecureChannelCredentials(), args);
}
inline void prepare(grpc::ClientContext& context, const ClientConfig& config) {
    context.set_deadline(std::chrono::system_clock::now() + config.deadline);
    context.set_wait_for_ready(true);
}
} // namespace lite
