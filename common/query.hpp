#pragma once
#include "monitor.pb.h"
#include <cstdint>

namespace lite {
inline constexpr std::uint32_t history_default = 50, history_max = 200;
inline constexpr std::uint32_t ranking_default = 20, ranking_max = 100;

[[nodiscard]] inline bool valid_history(const v1::HistoryRequest& r) {
    if (r.limit() > history_max || r.from_ms() < 0 || r.to_ms() < 0 ||
        (r.to_ms() && r.from_ms() >= r.to_ms())) return false;
    if (!r.has_cursor()) return true;
    const auto& c = r.cursor();
    return c.record_id() && c.record_id() <= c.upper_id() && c.ts_ms() > 0 &&
           c.ts_ms() >= r.from_ms() && (!r.to_ms() || c.ts_ms() < r.to_ms());
}

// An arrival is still fresh at exactly the threshold. A future receipt due
// to a DB clock rollback is treated as age zero.
[[nodiscard]] inline bool is_online(std::int64_t now, std::int64_t received, std::uint32_t threshold) {
    return received > 0 && (received >= now || now - received <= threshold);
}

// CPU and unavailable memory are equivalent pressure signals, both in percent.
[[nodiscard]] inline double health_score(double cpu, double mem_used) {
    return 100.0 - (cpu + mem_used) / 2.0;
}

[[nodiscard]] inline bool ranks_before(const v1::HostHealth& a, const v1::HostHealth& b) {
    return a.score().value() != b.score().value() ? a.score().value() > b.score().value()
                                                  : a.host_id() < b.host_id();
}
} // namespace lite
