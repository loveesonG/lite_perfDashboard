#pragma once
#include "common/config.hpp"
#include "monitor.pb.h"
#include <cstdint>
#include <string>
#include <utility>

namespace lite {
// Construct once before gRPC creates threads; destroy after all RPCs have drained.
class MysqlRuntime {
public:
    MysqlRuntime();
    ~MysqlRuntime();
    MysqlRuntime(const MysqlRuntime&) = delete;
    MysqlRuntime& operator=(const MysqlRuntime&) = delete;
    MysqlRuntime(MysqlRuntime&&) = delete;
    MysqlRuntime& operator=(MysqlRuntime&&) = delete;
};

enum class DbError { unavailable, not_found, duplicate, rejected, unknown_commit, corrupt };

// Configuration is immutable. Each request owns its own connection and statement.
class Store {
public:
    explicit Store(ManagerConfig config) : config_(std::move(config)) {}
    [[nodiscard]] std::uint64_t insert(const v1::MonitorInfo& sample) const;
    [[nodiscard]] v1::Record latest(const std::string& host) const;
private:
    ManagerConfig config_;
};
} // namespace lite
