#include "common/sample.hpp"
#include "common/metric_limits.hpp"
#include <utility>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <sys/random.h>

namespace lite {
bool valid_host(std::string_view host) {
    return !host.empty() && host.size() <= 64 &&
        std::all_of(host.begin(), host.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_';
        });
}

namespace {
bool nonnegative(double value) { return std::isfinite(value) && value >= 0; }
bool percent(double value) { return nonnegative(value) && value <= 100; }

template<class Message>
bool known_fields(const Message& row) {
    return row.GetReflection()->GetUnknownFields(row).empty();
}

template<class Rows, class Key, class Check>
bool valid_ordered(const Rows& rows, int limit, Key key, Check check) {
    if (rows.size() > limit) return false;
    const typename Rows::value_type* previous = nullptr;
    for (const auto& row : rows) {
        if (!known_fields(row) || !check(row) || (previous && !(key(*previous) < key(row)))) return false;
        previous = &row;
    }
    return true;
}

bool valid_procfs(const v1::ProcfsMetrics& p) {
    if (!known_fields(p) || p.ByteSizeLong() > max_procfs_bytes) return false;
    if (p.has_load() && (!known_fields(p.load()) || !nonnegative(p.load().one()) ||
                         !nonnegative(p.load().five()) || !nonnegative(p.load().fifteen()))) return false;
    if (p.has_ebpf()) {
        const auto& e = p.ebpf();
        if (!known_fields(e) || !nonnegative(e.switches_per_sec()) || !nonnegative(e.forks_per_sec()) ||
            !nonnegative(e.tcp_retransmits_per_sec())) return false;
    }
    if (!valid_ordered(p.gpus(), max_gpus, [](const auto& g) -> const auto& { return g.uuid(); },
                       [](const auto& g) {
        return valid_metric_name(g.uuid(), 95) && g.uuid().starts_with("GPU-") && g.uuid().size() > 4 &&
            (g.has_utilization_percent() || g.has_memory_total_bytes() || g.has_temperature_c() || g.has_power_w()) &&
            known_fields(g.utilization_percent()) && g.utilization_percent().value() <= 100 &&
            known_fields(g.temperature_c()) && g.temperature_c().value() <= 255 &&
            known_fields(g.power_w()) && nonnegative(g.power_w().value()) &&
            known_fields(g.memory_total_bytes()) && known_fields(g.memory_used_bytes()) &&
            known_fields(g.memory_reserved_bytes()) &&
            g.has_memory_total_bytes() == g.has_memory_used_bytes() &&
            (!g.has_memory_reserved_bytes() || g.has_memory_total_bytes()) &&
            (!g.has_memory_total_bytes() || (g.memory_total_bytes().value() > 0 &&
                g.memory_used_bytes().value() <= g.memory_total_bytes().value() &&
                g.memory_reserved_bytes().value() <= g.memory_total_bytes().value() - g.memory_used_bytes().value()));
    })) return false;
    return valid_ordered(p.cores(), max_cores, [](const auto& r) { return r.cpu_id(); },
                         [](const auto& r) { return percent(r.percent()); }) &&
        valid_ordered(p.disks(), max_devices, [](const auto& r) { return std::pair{r.major(), r.minor()}; },
                      [](const auto& r) {
            return valid_metric_name(r.name(), max_disk_name) && nonnegative(r.read_bytes_per_sec()) &&
                nonnegative(r.write_bytes_per_sec()) && nonnegative(r.reads_per_sec()) && nonnegative(r.writes_per_sec());
        }) && valid_ordered(p.interfaces(), max_devices, [](const auto& r) -> const auto& { return r.name(); },
                            [](const auto& r) {
            return valid_metric_name(r.name(), max_interface_name) && nonnegative(r.rx_bytes_per_sec()) &&
                nonnegative(r.tx_bytes_per_sec()) && nonnegative(r.rx_packets_per_sec()) && nonnegative(r.tx_packets_per_sec());
        }) && valid_ordered(p.softirqs(), max_softirqs, [](const auto& r) -> const auto& { return r.name(); },
                            [](const auto& r) { return valid_metric_name(r.name(), max_softirq_name) && nonnegative(r.events_per_sec()); });
}

template<class Rows, class Print>
void json_array(std::ostream& out, const Rows& rows, Print print) {
    out << '[';
    bool first = true;
    for (const auto& row : rows) {
        if (!std::exchange(first, false)) out << ',';
        print(row);
    }
    out << ']';
}

void procfs_json(std::ostream& out, const v1::ProcfsMetrics& p) {
    out << ",\"procfs\":{\"cores\":";
    json_array(out, p.cores(), [&out](const auto& r) {
        out << "{\"cpu_id\":" << r.cpu_id() << ",\"percent\":" << r.percent() << '}';
    });
    if (p.has_load()) out << ",\"load\":{\"one\":" << p.load().one() << ",\"five\":" << p.load().five()
                          << ",\"fifteen\":" << p.load().fifteen() << '}';
    out << ",\"disks\":";
    json_array(out, p.disks(), [&out](const auto& r) {
        out << "{\"major\":" << r.major() << ",\"minor\":" << r.minor() << ",\"name\":\"" << r.name()
            << "\",\"read_bytes_per_sec\":" << r.read_bytes_per_sec() << ",\"write_bytes_per_sec\":" << r.write_bytes_per_sec()
            << ",\"reads_per_sec\":" << r.reads_per_sec() << ",\"writes_per_sec\":" << r.writes_per_sec() << '}';
    });
    out << ",\"interfaces\":";
    json_array(out, p.interfaces(), [&out](const auto& r) {
        out << "{\"name\":\"" << r.name() << "\",\"rx_bytes_per_sec\":" << r.rx_bytes_per_sec()
            << ",\"tx_bytes_per_sec\":" << r.tx_bytes_per_sec() << ",\"rx_packets_per_sec\":" << r.rx_packets_per_sec()
            << ",\"tx_packets_per_sec\":" << r.tx_packets_per_sec() << '}';
    });
    out << ",\"softirqs\":";
    json_array(out, p.softirqs(), [&out](const auto& r) {
        out << "{\"name\":\"" << r.name() << "\",\"events_per_sec\":" << r.events_per_sec() << '}';
    });
    if (p.has_ebpf()) {
        const auto& e = p.ebpf();
        out << ",\"ebpf\":{\"switches_per_sec\":" << e.switches_per_sec()
            << ",\"forks_per_sec\":" << e.forks_per_sec()
            << ",\"tcp_retransmits_per_sec\":" << e.tcp_retransmits_per_sec() << '}';
    }
    if (p.gpus_size()) {
        out << ",\"gpus\":";
        json_array(out, p.gpus(), [&out](const auto& g) {
            out << "{\"uuid\":\"" << g.uuid() << '"';
            if (g.has_utilization_percent()) out << ",\"utilization_percent\":" << g.utilization_percent().value();
            if (g.has_memory_total_bytes()) out << ",\"memory_total_bytes\":" << g.memory_total_bytes().value()
                                               << ",\"memory_used_bytes\":" << g.memory_used_bytes().value();
            if (g.has_memory_reserved_bytes()) out << ",\"memory_reserved_bytes\":" << g.memory_reserved_bytes().value();
            if (g.has_temperature_c()) out << ",\"temperature_c\":" << g.temperature_c().value();
            if (g.has_power_w()) out << ",\"power_w\":" << g.power_w().value();
            out << '}';
        });
    }
    out << '}';
}
} // namespace

bool valid_sample(const v1::MonitorInfo& s) {
    const auto& key = s.sample_id();
    const auto cpu = s.cpu_percent().value();
    return valid_host(s.host_id()) && s.ts_ms() > 0 && key.size() == 32 &&
        std::all_of(key.begin(), key.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }) && s.has_cpu_percent() && percent(cpu) &&
        s.logical_cpu_count() > 0 && s.mem_total_bytes() > 0 &&
        s.has_mem_available_bytes() && s.mem_available_bytes().value() <= s.mem_total_bytes() &&
        (!s.has_procfs() || valid_procfs(s.procfs()));
}

bool valid_ack(const v1::MonitorInfo& s, const v1::PushReply& ack) {
    return ack.record_id() != 0 && ack.sample_id() == s.sample_id();
}

std::string new_sample_id() {
    std::array<unsigned char, 16> bytes{};
    std::size_t done = 0;
    while (done < bytes.size()) {
        const auto n = ::getrandom(bytes.data() + done, bytes.size() - done, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("sample ID generation failed");
        done += static_cast<std::size_t>(n);
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 15]);
    }
    return out;
}

std::string sample_json(const v1::MonitorInfo& s) {
    // The only string fields are restricted to JSON-safe ASCII by valid_sample.
    if (!valid_sample(s)) throw std::invalid_argument("invalid sample for JSON");
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<double>::max_digits10)
        << "{\"host_id\":\"" << s.host_id() << "\",\"sample_id\":\"" << s.sample_id()
        << "\",\"ts_ms\":" << s.ts_ms() << ",\"cpu_percent\":" << s.cpu_percent().value()
        << ",\"logical_cpu_count\":" << s.logical_cpu_count()
        << ",\"mem_total_bytes\":" << s.mem_total_bytes()
        << ",\"mem_available_bytes\":" << s.mem_available_bytes().value();
    if (s.has_procfs()) procfs_json(out, s.procfs());
    out << '}';
    return out.str();
}
} // namespace lite
