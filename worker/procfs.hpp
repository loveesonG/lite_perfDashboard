#pragma once
#include <array>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/metric_limits.hpp"

namespace lite {
using CpuTicks = std::array<std::uint64_t, 8>;
struct Memory {
    std::uint64_t total_bytes;
    std::uint64_t available_bytes;
};
[[nodiscard]] std::optional<CpuTicks> parse_cpu(std::istream& input);
[[nodiscard]] std::optional<Memory> parse_memory(std::istream& input);

class CpuWindow {
public:
    // No result on warmup, missing read, reset or an empty interval. 0% is valid.
    [[nodiscard]] std::optional<double> observe(std::optional<CpuTicks> snapshot);
private:
    std::optional<CpuTicks> previous_;
};

struct CpuSnapshot {
    std::optional<CpuTicks> total;
    std::map<std::uint32_t, CpuTicks> cores;
};
using Load = std::array<double, 3>;
using Counters = std::array<std::uint64_t, 4>;
using Rates = std::array<double, 4>;
using DiskId = std::pair<std::uint32_t, std::uint32_t>;
struct DiskCounters { std::string name; Counters values; };
using Disks = std::map<DiskId, DiskCounters>;
using Interfaces = std::map<std::string, Counters>;
struct Softirqs {
    std::vector<std::uint32_t> cpus; // Sorted CPU IDs, not column numbers.
    std::map<std::string, std::vector<std::uint64_t>> vectors;
};

[[nodiscard]] CpuSnapshot parse_cpus(std::istream& input);
[[nodiscard]] std::optional<Load> parse_load(std::istream& input);
[[nodiscard]] std::optional<Disks> parse_disks(std::istream& input);
[[nodiscard]] std::optional<Interfaces> parse_interfaces(std::istream& input);
[[nodiscard]] std::optional<Softirqs> parse_softirqs(std::istream& input);

struct DiskRates { std::string name; Rates values; };
class CoreWindows {
public:
    [[nodiscard]] std::map<std::uint32_t, double> observe(const std::map<std::uint32_t, CpuTicks>& snapshot);
private:
    std::map<std::uint32_t, CpuWindow> windows_;
};
class DiskWindow {
public:
    [[nodiscard]] std::map<DiskId, DiskRates> observe(std::optional<Disks> snapshot, double seconds);
private:
    std::optional<Disks> previous_;
};
class NetWindow {
public:
    [[nodiscard]] std::map<std::string, Rates> observe(std::optional<Interfaces> snapshot, double seconds);
private:
    std::optional<Interfaces> previous_;
};
class SoftirqWindow {
public:
    [[nodiscard]] std::map<std::string, double> observe(std::optional<Softirqs> snapshot, double seconds);
private:
    std::optional<Softirqs> previous_;
};
} // namespace lite
