#pragma once
#include <array>
#include <cstdint>
#include <iosfwd>
#include <optional>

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
} // namespace lite
