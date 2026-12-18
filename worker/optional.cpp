#include "worker/optional.hpp"
#include "common/metric_limits.hpp"
#include <chrono>
#include <dlfcn.h>
#include <iostream>
#include <limits>
#include <map>
#include <string>
#include <vector>
#ifdef LITE_ENABLE_EBPF
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#endif

namespace lite {
namespace {
// NVML C ABI: v2 enumeration and memory. The legacy API counts reserved bytes as used.
// Load at runtime so CPU-only installations do not require the CUDA toolkit.
struct DeviceHandle;
using Device = DeviceHandle*;
struct Memory {
    unsigned version;
    unsigned long long total, reserved, free, used;
};
struct Utilization { unsigned gpu, memory; };
class Nvml {
    void* lib_ = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    template<class... Args> using Function = int (*)(Args...);
    template<class... Args> Function<Args...> symbol(const char* name) const {
        return lib_ ? reinterpret_cast<int (*)(Args...)>(dlsym(lib_, name)) : nullptr;
    }
    using Basic = int (*)();
    Basic shutdown_{};
    using GetCount = int (*)(unsigned*);
    using GetDevice = int (*)(unsigned, Device*);
    using GetUuid = int (*)(Device, char*, unsigned);
    GetCount count_ = symbol<unsigned*>("nvmlDeviceGetCount_v2");
    GetDevice device_ = symbol<unsigned, Device*>("nvmlDeviceGetHandleByIndex_v2");
    GetUuid uuid_ = symbol<Device, char*, unsigned>("nvmlDeviceGetUUID");
    int (*util_)(Device, Utilization*) = symbol<Device, Utilization*>("nvmlDeviceGetUtilizationRates");
    int (*mem_)(Device, Memory*) = symbol<Device, Memory*>("nvmlDeviceGetMemoryInfo_v2");
    int (*temp_)(Device, unsigned, unsigned*) = symbol<Device, unsigned, unsigned*>("nvmlDeviceGetTemperature");
    int (*power_)(Device, unsigned*) = symbol<Device, unsigned*>("nvmlDeviceGetPowerUsage");
public:
    Nvml() {
        const auto init = symbol<>("nvmlInit_v2");
        const auto stop = symbol<>("nvmlShutdown");
        if (init && stop && count_ && device_ && uuid_ && init() == 0) shutdown_ = stop;
    }
    ~Nvml() {
        if (shutdown_) shutdown_();
        if (lib_) dlclose(lib_);
    }
    Nvml(const Nvml&) = delete;
    Nvml& operator=(const Nvml&) = delete;
    bool read(v1::ProcfsMetrics& p) const {
        unsigned count{};
        if (!shutdown_ || count_(&count) || count > max_gpus) return false;
        std::map<std::string, v1::GpuReading> rows;
        for (unsigned i = 0; i < count; ++i) {
            Device device{};
            char id[96]{};
            if (device_(i, &device) || !device || uuid_(device, id, sizeof id) || id[95]) continue;
            const std::string uuid(id);
            if (!valid_metric_name(uuid, 95) || !uuid.starts_with("GPU-") || uuid.size() <= 4) continue;
            v1::GpuReading g;
            Utilization u{};
            Memory m{};
            unsigned t{}, mw{};
            if (util_ && !util_(device, &u) && u.gpu <= 100) g.mutable_utilization_percent()->set_value(u.gpu);
            m.version = static_cast<unsigned>(sizeof(Memory)) | (2U << 24);
            if (mem_ && !mem_(device, &m) && m.total && m.used <= m.total && m.reserved <= m.total - m.used) {
                g.mutable_memory_reserved_bytes()->set_value(m.reserved);
                g.mutable_memory_total_bytes()->set_value(m.total);
                g.mutable_memory_used_bytes()->set_value(m.used);
            }
            if (temp_ && !temp_(device, 0, &t) && t <= 255) g.mutable_temperature_c()->set_value(t);
            if (power_ && !power_(device, &mw)) g.mutable_power_w()->set_value(mw / 1000.0);
            if (!g.ByteSizeLong()) continue;
            g.set_uuid(uuid);
            rows.emplace(uuid, std::move(g));
        }
        for (auto& pair : rows) *p.add_gpus() = std::move(pair.second);
        return !rows.empty();
    }
};

#ifdef LITE_ENABLE_EBPF
#include "events.inc"
class Events {
    bpf_object* object_{};
    std::array<bpf_link*, 3> links_{};
    std::vector<std::uint64_t> per_cpu_;
    int fd_ = -1;
public:
    Events() = default;
    Events(const Events&) = delete;
    Events& operator=(const Events&) = delete;
    ~Events() {
        for (auto* link : links_) if (link) bpf_link__destroy(link);
        if (object_) bpf_object__close(object_);
    }
    bool attach() {
        auto* obj = bpf_object__open_mem(events_bpf_o, events_bpf_o_len, nullptr);
        if (!obj || libbpf_get_error(obj)) return false;
        object_ = obj;
        if (bpf_object__load(obj)) return false;
        fd_ = bpf_object__find_map_fd_by_name(obj, "lite_counts");
        const int cpus = libbpf_num_possible_cpus();
        if (fd_ < 0 || cpus <= 0) return false;
        per_cpu_.resize(static_cast<std::size_t>(cpus));
        constexpr std::array names{"lite_switch", "lite_fork", "lite_retrans"};
        constexpr std::array hooks{"sched_switch", "sched_process_fork", "tcp_retransmit_skb"};
        for (std::size_t i = 0; i < links_.size(); ++i) {
            auto* prog = bpf_object__find_program_by_name(obj, names[i]);
            if (!prog) return false;
            auto* link = bpf_program__attach_raw_tracepoint(prog, hooks[i]);
            if (!link || libbpf_get_error(link)) return false;
            links_[i] = link;
        }
        return true;
    }
    std::optional<Counts> read() {
        Counts sums{};
        for (std::uint32_t key = 0; key < sums.size(); ++key) {
            if (bpf_map_lookup_elem(fd_, &key, per_cpu_.data())) return {};
            for (const auto n : per_cpu_) {
                if (n > std::numeric_limits<std::uint64_t>::max() - sums[key]) return {};
                sums[key] += n;
            }
        }
        return sums;
    }
};
#endif
} // namespace

struct Extras::Impl {
    std::unique_ptr<Nvml> nvml;
    bool gpu_missing{};
#ifdef LITE_ENABLE_EBPF
    std::unique_ptr<Events> events;
    EventWindow window;
    std::chrono::steady_clock::time_point last{};
#endif
};
Extras::Extras(bool ebpf, bool gpu) : impl_(std::make_unique<Impl>()) {
    if (gpu) impl_->nvml = std::make_unique<Nvml>();
    if (!ebpf) return;
#ifdef LITE_ENABLE_EBPF
    auto events = std::make_unique<Events>();
    if (events->attach()) impl_->events = std::move(events);
    else std::cerr << "eBPF unavailable: check privileges and kernel tracepoints; continuing without kernel rates\n";
#else
    std::cerr << "eBPF not compiled; continuing without kernel rates\n";
#endif
}
Extras::~Extras() = default;
void Extras::collect(v1::ProcfsMetrics& p, bool warmup) {
#ifdef LITE_ENABLE_EBPF
    if (impl_->events) {
        const auto counts = impl_->events->read();
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration<double>(now - std::exchange(impl_->last, now));
        const auto rates = impl_->window.observe(counts, elapsed.count());
        if (rates && !warmup) *p.mutable_ebpf() = *rates;
    }
#endif
    if (!warmup && impl_->nvml) {
        const bool missing = !impl_->nvml->read(p);
        if (missing && !impl_->gpu_missing) std::cerr << "no readable NVML GPU; continuing without GPU data\n";
        impl_->gpu_missing = missing;
    }
}
} // namespace lite
