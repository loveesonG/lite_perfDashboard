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
    std::uint32_t count{}; // Push attempts, including failed RPCs. Zero means continuous.
};
struct ManagerConfig {
    std::string listen;
    std::string socket;
    std::string user;
    std::string password;
};
[[nodiscard]] WorkerConfig parse_worker_config(std::istream& in);
[[nodiscard]] WorkerConfig worker_config(const std::string& file);
[[nodiscard]] ClientConfig client_config(const std::string& file);
[[nodiscard]] ManagerConfig manager_config(const std::string& file);
} // namespace lite
