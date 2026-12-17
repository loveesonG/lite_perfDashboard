#include "common/sample.hpp"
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

bool valid_sample(const v1::MonitorInfo& s) {
    const auto& key = s.sample_id();
    const auto cpu = s.cpu_percent().value();
    return valid_host(s.host_id()) && s.ts_ms() > 0 && key.size() == 32 &&
        std::all_of(key.begin(), key.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }) && s.has_cpu_percent() && std::isfinite(cpu) && cpu >= 0 && cpu <= 100 &&
        s.logical_cpu_count() > 0 && s.mem_total_bytes() > 0 &&
        s.has_mem_available_bytes() && s.mem_available_bytes().value() <= s.mem_total_bytes();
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
        << ",\"mem_available_bytes\":" << s.mem_available_bytes().value() << '}';
    return out.str();
}
} // namespace lite
