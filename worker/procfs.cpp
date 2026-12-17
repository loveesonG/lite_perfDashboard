#include "worker/procfs.hpp"
#include "common/number.hpp"
#include <limits>
#include <sstream>
#include <string>
#include <utility>

namespace lite {
std::optional<CpuTicks> parse_cpu(std::istream& input) {
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream fields(line);
        std::string token;
        if (!(fields >> token) || token != "cpu") continue;
        CpuTicks ticks{};
        for (auto& item : ticks) {
            if (!(fields >> token)) return std::nullopt;
            const auto number = decimal<std::uint64_t>(token);
            if (!number) return std::nullopt;
            item = *number;
        }
        // guest and guest_nice are already included in user and nice.
        return ticks;
    }
    return std::nullopt;
}

std::optional<Memory> parse_memory(std::istream& input) {
    std::optional<std::uint64_t> total, available;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.starts_with("MemTotal:") && !line.starts_with("MemAvailable:")) continue;
        std::istringstream fields(line);
        std::string key, text, unit, extra;
        if (!(fields >> key >> text >> unit) || unit != "kB" || fields >> extra) return std::nullopt;
        if (key != "MemTotal:" && key != "MemAvailable:") return std::nullopt;
        auto& slot = key == "MemTotal:" ? total : available;
        const auto kib = decimal<std::uint64_t>(text);
        if (slot || !kib || *kib > std::numeric_limits<std::uint64_t>::max() / 1024) {
            return std::nullopt;
        }
        slot = *kib * 1024;
    }
    if (input.bad() || !total || !available || *total == 0 || *available > *total) return std::nullopt;
    return Memory{*total, *available};
}

std::optional<double> CpuWindow::observe(std::optional<CpuTicks> snapshot) {
    const auto prev = std::exchange(previous_, snapshot);
    if (!snapshot || !prev) return std::nullopt;
    double busy = 0, idle = 0;
    for (std::size_t i = 0; i < snapshot->size(); ++i) {
        if ((*snapshot)[i] < (*prev)[i]) return std::nullopt;
        const auto delta = static_cast<double>((*snapshot)[i] - (*prev)[i]);
        // idle, iowait are non-busy. steal is included in host pressure.
        if (i == 3 || i == 4) idle += delta;
        else busy += delta;
    }
    if (busy + idle == 0) return std::nullopt;
    return (busy / (busy + idle)) * 100.0;
}
} // namespace lite
