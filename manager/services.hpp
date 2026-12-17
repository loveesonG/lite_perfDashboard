#pragma once
#include "manager/store.hpp"
#include "monitor.grpc.pb.h"

namespace lite {
class PushService final : public v1::PushService::Service {
public:
    explicit PushService(const Store& store) : store_(store) {}
    grpc::Status Push(grpc::ServerContext*, const v1::MonitorInfo*, v1::PushReply*) override;
private:
    const Store& store_;
};
class QueryService final : public v1::QueryService::Service {
public:
    explicit QueryService(const Store& store) : store_(store) {}
    grpc::Status GetLatest(grpc::ServerContext*, const v1::LatestRequest*, v1::Record*) override;
private:
    const Store& store_;
};
} // namespace lite
