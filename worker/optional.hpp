#pragma once
#include "monitor.pb.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

namespace lite {
using Counts = std::array<std::uint64_t, 3>;
class EventWindow {
    std::optional<Counts> previous_;
public:
    std::optional<v1::KernelRates> observe(std::optional<Counts> current, double seconds) {
        const auto old = std::exchange(previous_, current);
        if (!old || !current || !std::isfinite(seconds) || seconds <= 0) return {};
        std::array<double, 3> rates{};
        for (std::size_t i = 0; i < rates.size(); ++i) {
            if ((*current)[i] < (*old)[i]) return {};
            rates[i] = static_cast<double>((*current)[i] - (*old)[i]) / seconds;
            if (!std::isfinite(rates[i])) return {};
        }
        v1::KernelRates event;
        event.set_switches_per_sec(rates[0]);
        event.set_forks_per_sec(rates[1]);
        event.set_tcp_retransmits_per_sec(rates[2]);
        return event;
    }
};
class Extras {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    Extras(bool ebpf, bool gpu);
    ~Extras();
    void collect(v1::ProcfsMetrics& metrics, bool warmup);
};
} // namespace lite
