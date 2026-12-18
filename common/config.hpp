#pragma once
#include <chrono>
#include <cstdint>
#include <istream>
#include <string>

namespace lite {
struct ClientConfig {
    std::string endpoint;
    std::chrono::milliseconds deadline{2000};
};
struct WorkerConfig {
    ClientConfig client;
    std::string host;
    std::chrono::milliseconds interval{5000};
    std::uint32_t count{}; // Logical samples, not wire attempts. Zero means continuous.
    std::uint32_t max_attempts{3}; // Includes the first call.
    std::chrono::milliseconds backoff{100};
    std::chrono::milliseconds retry_budget{4000};
    bool ebpf{}, gpu{};
};
struct ManagerConfig {
    std::string listen;
    std::string socket;
    std::string user;
    std::string password;
    std::uint32_t offline_after_ms{15000};
    std::uint32_t db_pool_size{16}; // 0: one connection per RPC.
    std::uint32_t db_pool_wait_ms{250};
    bool db_stmt_cache{};
};
[[nodiscard]] WorkerConfig parse_worker_config(std::istream& in);
[[nodiscard]] WorkerConfig worker_config(const std::string& file);
[[nodiscard]] ClientConfig client_config(const std::string& file);
[[nodiscard]] ManagerConfig manager_config(const std::string& file);
} // namespace lite
