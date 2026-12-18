#pragma once
#include "common/config.hpp"
#include "monitor.pb.h"
#include <cstdint>
#include <string>
#include <memory>
#include <functional>
#include <chrono>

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

enum class DbError { cancelled, unavailable, not_found, conflict, rejected, unknown_commit, corrupt };

// Each RPC exclusively leases one session. Only its INSERT can survive a lease.
class Store {
public:
    using Deadline = std::chrono::system_clock::time_point;
    explicit Store(ManagerConfig config);
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
    [[nodiscard]] std::uint64_t insert(const v1::MonitorInfo& sample, Deadline deadline,
                                       const std::function<bool()>& cancelled) const;
    [[nodiscard]] v1::Record latest(const std::string& host, Deadline deadline) const;
    [[nodiscard]] v1::HistoryReply history(const v1::HistoryRequest& request, Deadline deadline) const;
    [[nodiscard]] v1::HealthReply health(const std::string& host, Deadline deadline) const;
    [[nodiscard]] v1::RankingReply ranking(std::uint32_t limit, Deadline deadline) const;
#ifdef LITE_POOL_METRICS
    void print_pool_stats() const;
#endif
private:
    struct Pool;
    const ManagerConfig config_;
    std::unique_ptr<Pool> pool_;
};
} // namespace lite
