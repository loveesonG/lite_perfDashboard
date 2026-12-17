#include "worker/procfs.hpp"
#include "common/number.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <locale>
#include <set>
#include <sstream>
#include <string>
#include <utility>

namespace lite {
namespace {
std::optional<CpuTicks> read_ticks(std::istream& fields) {
    CpuTicks ticks{};
    std::string token;
    for (auto& item : ticks) {
        if (!(fields >> token)) return std::nullopt;
        const auto number = decimal<std::uint64_t>(token);
        if (!number) return std::nullopt;
        item = *number;
    }
    // guest and guest_nice are already included in user and nice.
    return ticks;
}

std::optional<Rates> rates(const Counters& before, const Counters& after, double seconds,
                           double byte_scale = 1.0) {
    Rates out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (after[i] < before[i]) return std::nullopt;
        out[i] = static_cast<double>(after[i] - before[i]) * (i < 2 ? byte_scale : 1.0) / seconds;
        if (!std::isfinite(out[i])) return std::nullopt;
    }
    return out;
}

std::string_view trim(std::string_view s) {
    const auto first = s.find_first_not_of(" \t\r");
    if (first == s.npos) return {};
    return s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
}

bool good_interval(double seconds) { return std::isfinite(seconds) && seconds > 0; }
} // namespace

CpuSnapshot parse_cpus(std::istream& input) {
    CpuSnapshot result;
    bool seen_total = false;
    std::set<std::uint32_t> seen;
    std::string line, name;
    while (std::getline(input, line)) {
        std::istringstream fields(line);
        if (!(fields >> name)) continue;
        if (name == "cpu") {
            if (seen_total) return {};
            seen_total = true;
            result.total = read_ticks(fields);
        } else if (name.starts_with("cpu")) {
            const auto id = decimal<std::uint32_t>(std::string_view(name).substr(3));
            if (!id) continue;
            if (!seen.insert(*id).second || seen.size() > static_cast<std::size_t>(max_cores)) return {};
            if (const auto ticks = read_ticks(fields)) result.cores.emplace(*id, *ticks);
        }
    }
    if (input.bad()) return {};
    return result;
}

std::optional<CpuTicks> parse_cpu(std::istream& input) { return parse_cpus(input).total; }

std::optional<Load> parse_load(std::istream& input) {
    std::string line, token;
    if (!std::getline(input, line)) return std::nullopt;
    std::istringstream fields(line);
    fields.imbue(std::locale::classic());
    Load load{};
    for (auto& value : load) {
        if (!(fields >> token)) return std::nullopt;
        std::istringstream number(token);
        number.imbue(std::locale::classic());
        if (!(number >> value) || !number.eof() || !std::isfinite(value) || value < 0) return std::nullopt;
    }
    return load;
}

std::optional<Disks> parse_disks(std::istream& input) {
    Disks result;
    std::string line, token, major, minor, name;
    while (std::getline(input, line)) {
        if (trim(line).empty()) continue;
        std::istringstream fields(line);
        if (!(fields >> major >> minor >> name) || !valid_metric_name(name, max_disk_name)) return std::nullopt;
        const auto a = decimal<std::uint32_t>(major), b = decimal<std::uint32_t>(minor);
        if (!a || !b) return std::nullopt;
        // Linux diskstats: completed reads, sectors read, completed writes, sectors written.
        std::array<std::uint64_t, 11> counters{};
        for (auto& value : counters) {
            if (!(fields >> token)) return std::nullopt;
            const auto parsed = decimal<std::uint64_t>(token);
            if (!parsed) return std::nullopt;
            value = *parsed;
        }
        if (!result.emplace(DiskId{*a, *b}, DiskCounters{name, {counters[2], counters[6], counters[0], counters[4]}}).second ||
            result.size() > static_cast<std::size_t>(max_devices)) return std::nullopt;
    }
    if (input.bad() || result.empty()) return std::nullopt;
    return result;
}

std::optional<Interfaces> parse_interfaces(std::istream& input) {
    Interfaces result;
    std::string line, token;
    if (!std::getline(input, line) || line.find("Receive") == line.npos || line.find("Transmit") == line.npos ||
        !std::getline(input, line) || line.find("bytes") == line.npos) return std::nullopt;
    while (std::getline(input, line)) {
        if (trim(line).empty()) continue;
        const auto split = line.find(':');
        if (split == line.npos) return std::nullopt;
        const auto name = trim(std::string_view(line).substr(0, split));
        if (!valid_metric_name(name, max_interface_name)) return std::nullopt;
        std::istringstream fields(line.substr(split + 1));
        std::array<std::uint64_t, 16> counters{};
        for (auto& value : counters) {
            if (!(fields >> token)) return std::nullopt;
            const auto parsed = decimal<std::uint64_t>(token);
            if (!parsed) return std::nullopt;
            value = *parsed;
        }
        if (fields >> token || !result.emplace(std::string(name), Counters{counters[0], counters[8], counters[1], counters[9]}).second ||
            result.size() > static_cast<std::size_t>(max_devices)) return std::nullopt;
    }
    if (input.bad() || result.empty()) return std::nullopt;
    return result;
}

std::optional<Softirqs> parse_softirqs(std::istream& input) {
    Softirqs result;
    std::string line, token;
    if (!std::getline(input, line)) return std::nullopt;
    std::istringstream header(line);
    std::map<std::uint32_t, std::size_t> columns;
    while (header >> token) {
        if (!token.starts_with("CPU")) return std::nullopt;
        const auto id = decimal<std::uint32_t>(std::string_view(token).substr(3));
        const auto offset = columns.size();
        if (!id || !columns.emplace(*id, offset).second || columns.size() > static_cast<std::size_t>(max_cores))
            return std::nullopt;
    }
    if (columns.empty()) return std::nullopt;
    for (const auto& [id, offset] : columns) result.cpus.push_back(id);
    while (std::getline(input, line)) {
        if (trim(line).empty()) continue;
        const auto split = line.find(':');
        if (split == line.npos) return std::nullopt;
        const auto name = trim(std::string_view(line).substr(0, split));
        if (!valid_metric_name(name, max_softirq_name)) return std::nullopt;
        std::istringstream fields(line.substr(split + 1));
        std::vector<std::uint64_t> raw;
        while (fields >> token) {
            const auto value = decimal<std::uint64_t>(token);
            if (!value || raw.size() >= columns.size()) return std::nullopt;
            raw.push_back(*value);
        }
        if (raw.size() != columns.size()) return std::nullopt;
        std::vector<std::uint64_t> sorted;
        sorted.reserve(raw.size());
        for (const auto& [id, offset] : columns) sorted.push_back(raw[offset]);
        if (!result.vectors.emplace(std::string(name), std::move(sorted)).second ||
            result.vectors.size() > static_cast<std::size_t>(max_softirqs)) return std::nullopt;
    }
    if (input.bad() || result.vectors.empty()) return std::nullopt;
    return result;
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

std::map<std::uint32_t, double> CoreWindows::observe(const std::map<std::uint32_t, CpuTicks>& snapshot) {
    std::erase_if(windows_, [&snapshot](const auto& entry) { return !snapshot.contains(entry.first); });
    std::map<std::uint32_t, double> result;
    for (const auto& [id, ticks] : snapshot)
        if (const auto use = windows_[id].observe(ticks)) result.emplace(id, *use);
    return result;
}

std::map<DiskId, DiskRates> DiskWindow::observe(std::optional<Disks> snapshot, double seconds) {
    snapshot.swap(previous_); // snapshot is now the previous observation.
    std::map<DiskId, DiskRates> result;
    if (!previous_ || !snapshot || !good_interval(seconds)) return result;
    for (const auto& [id, disk] : *previous_) {
        const auto old = snapshot->find(id);
        if (old == snapshot->end() || old->second.name != disk.name) continue;
        if (const auto rate = rates(old->second.values, disk.values, seconds, 512.0))
            result.emplace(id, DiskRates{disk.name, *rate});
    }
    return result;
}

std::map<std::string, Rates> NetWindow::observe(std::optional<Interfaces> snapshot, double seconds) {
    snapshot.swap(previous_);
    std::map<std::string, Rates> result;
    if (!previous_ || !snapshot || !good_interval(seconds)) return result;
    for (const auto& [name, counters] : *previous_) {
        const auto old = snapshot->find(name);
        if (old != snapshot->end())
            if (const auto rate = rates(old->second, counters, seconds)) result.emplace(name, *rate);
    }
    return result;
}

std::map<std::string, double> SoftirqWindow::observe(std::optional<Softirqs> snapshot, double seconds) {
    snapshot.swap(previous_);
    std::map<std::string, double> result;
    if (!previous_ || !snapshot || !good_interval(seconds) || previous_->cpus != snapshot->cpus) return result;
    for (const auto& [name, counters] : previous_->vectors) {
        const auto old = snapshot->vectors.find(name);
        if (old == snapshot->vectors.end() || old->second.size() != counters.size()) continue;
        long double delta = 0;
        bool valid = true;
        for (std::size_t i = 0; i < counters.size(); ++i) {
            if (counters[i] < old->second[i]) { valid = false; break; }
            delta += static_cast<long double>(counters[i] - old->second[i]);
        }
        const auto rate = static_cast<double>(delta / seconds);
        if (valid && std::isfinite(rate)) result.emplace(name, rate);
    }
    return result;
}
} // namespace lite
