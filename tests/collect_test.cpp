#include "worker/procfs.hpp"
#include <cmath>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace {
void check(bool ok, const char* name) {
    if (!ok) throw std::runtime_error(name);
}
auto cpu(const std::string& s) {
    std::istringstream input(s);
    return lite::parse_cpu(input);
}
auto mem(const std::string& s) {
    std::istringstream input(s);
    return lite::parse_memory(input);
}
template<class T>
T read(const std::string& text, T (*parse)(std::istream&)) {
    std::istringstream in(text);
    return parse(in);
}

void extended() {
    using namespace lite;
    CoreWindows cores;
    const auto first = read("cpu 10 0 0 20 0 0 0 0\ncpu8 10 0 0 20 0 0 0 0\ncpu2 10 0 0 20 0 0 0 0", parse_cpus);
    check(first.total && first.cores.size() == 2 && cores.observe(first.cores).empty(), "core warmup, sparse IDs");
    const auto second = read("cpu2 10 0 0 22 0 0 0 0\ncpu8 12 0 0 22 0 0 0 0\ncpu4 2 0 0 2 0 0 0 0", parse_cpus);
    const auto per_core = cores.observe(second.cores);
    check(per_core.size() == 2 && per_core.at(2) == 0.0 && per_core.at(8) == 50.0, "core zero, busy, new");
    const auto third = read("cpu4 3 0 0 3 0 0 0 0\ncpu8 0 0 0 25 0 0 0 0\ncpu2 malformed", parse_cpus);
    check(cores.observe(third.cores) == std::map<std::uint32_t, double>{{4, 50.0}}, "core rollback and malformed isolate");
    check(cores.observe(first.cores).empty(), "reappearing CPU needs baseline");
    check(!read("cpu 1 1 1 1 1 1 1 1\ncpu 1 1 1 1 1 1 1 1", parse_cpus).total, "duplicate aggregate");
    check(read("0.00 2.50 3.25 1/512 123", parse_load) == Load{0, 2.5, 3.25}, "load order and zero");
    for (const char* bad : {"1.2 1.3", "1.0x 1 1", "1 1 -1", "nan 0 0", "inf 0 0"})
        check(!read(bad, parse_load), "invalid load");

    DiskWindow disks;
    const auto a = read("8 16 sdb 1 0 10 0 3 0 20 0 0 0 0\n8 0 sda 10 1 100 2 20 3 200 4 5 6 7 9 9 9 9", parse_disks);
    const auto b = read("8 0 sda 14 1 108 2 22 3 230 4 5 6 7\n8 16 renamed 2 0 20 0 4 0 90 0 0 0 0", parse_disks);
    check(a && b && disks.observe(a, 0).empty(), "disk warmup");
    const auto da = disks.observe(b, 2);
    check(da.size() == 1 && da.at({8, 0}).name == "sda" && da.at({8, 0}).values == Rates{2048, 7680, 2, 1},
          "disk major/minor, sector 512 B, operation rates, rename, read/write direction");
    check(disks.observe(a, 2).empty() && disks.observe(std::nullopt, 1).empty() && disks.observe(a, 1).empty(),
          "disk reset and missing window");
    check(!read("8 0 sda 1 2", parse_disks), "short disk row");

    NetWindow net;
    const std::string headings = "Inter-| Receive | Transmit\n face |bytes packets |bytes packets\n";
    const auto n1 = read(headings + " eth0: 101 3 0 0 0 0 0 0 207 5 0 0 0 0 0 0", parse_interfaces);
    const auto n2 = read(headings + " eth0: 121 5 0 0 0 0 0 0 267 13 0 0 0 0 0 0", parse_interfaces);
    check(n1 && n2 && net.observe(n1, 0).empty(), "net warmup");
    check(net.observe(n2, 2).at("eth0") == Rates{10, 30, 1, 4}, "net receive/transmit bytes and packets");
    check(net.observe(n2, 0).empty() && net.observe(n2, 2).at("eth0") == Rates{}, "bad interval versus valid zero");
    check(net.observe(n1, 2).empty() && net.observe(std::nullopt, 2).empty() && net.observe(n2, 2).empty(), "net reset/read recovery");
    check(!read(headings + " eth0: 1 2 3", parse_interfaces), "short net row");

    SoftirqWindow soft;
    const auto s1 = read("CPU8 CPU2\n TIMER: 18446744073709551610 20\nNET_RX: 5 10", parse_softirqs);
    const auto s2 = read("CPU2 CPU8\n TIMER: 23 18446744073709551612\nNET_RX: 9 99", parse_softirqs);
    check(s1 && s2 && soft.observe(s1, 0).empty(), "softirq warmup");
    const auto irq = soft.observe(s2, 2);
    check(irq.size() == 1 && irq.at("TIMER") == 2.5, "softirq CPU-ID match, integer difference, hidden per-core reset");
    check(soft.observe(read("CPU8\nTIMER: 1", parse_softirqs), 2).empty(), "softirq topology changes");
    check(!read("CPU0 CPU0\nTIMER: 1 2", parse_softirqs) && !read("CPU0 CPU9\nTIMER: 1", parse_softirqs), "malformed softirq");
}
} // namespace

int main() {
    extended();
    lite::CpuWindow window;
    check(!window.observe(cpu("cpu 0 0 0 0 0 0 0 0")), "warmup");
    const auto usage = window.observe(cpu("cpu0 300 0 0 0 0 0 0 0\ncpu 300 0 0 1900 0 0 0 0 98 22"));
    check(usage && std::abs(*usage - 100.0 * 300 / 2200) < 1e-10, "aggregate and guest");
    check(!window.observe(cpu("cpu 300 0 0 1900 0 0 0 0")), "zero delta");
    check(!window.observe(cpu("cpu 1 0 0 2000 0 0 0 0")), "rollback");
    check(window.observe(cpu("cpu 1 0 0 2001 1 0 0 0")) == 0.0, "legitimate idle");
    check(window.observe(cpu("cpu 1 0 0 2001 1 0 0 5")) == 100.0, "steal");
    check(!window.observe(std::nullopt), "missing");
    lite::CpuTicks a{};
    a.fill(1ULL << 55);
    check(!window.observe(a), "reset after missing");
    a[0] += 1; a[4] += 3;
    check(window.observe(a) == 25.0, "integer precision");
    check(!cpu("cpu0 11 1 1 1 1 1 1 1") && !cpu("cpu 1 2 3") &&
          !cpu("cpu -1 0 0 0 0 0 0 0"), "malformed CPU");
    const auto m = mem("MemAvailable: 0 kB\nMemFree: 42 kB\nMemTotal: 512 kB\n");
    check(m && m->total_bytes == 524288 && m->available_bytes == 0, "memory zero and unit");
    check(!mem("MemTotal: 4 kB\nMemFree: 2 kB") && !mem("MemTotal: 1 kB\nMemAvailable: 2 kB") &&
          !mem("MemTotal: 0 kB\nMemAvailable: 0 kB") && !mem("MemTotal: 4 MB\nMemAvailable: 2 kB") &&
          !mem("MemTotal: 18446744073709551615 kB\nMemAvailable: 0 kB") &&
          !mem("MemTotal: 4 kB\nMemAvailable: 0 kB\nMemAvailable: 2 kB"), "invalid memory");
    std::ifstream stat("/proc/stat"), info("/proc/meminfo"), load("/proc/loadavg"),
        disk("/proc/diskstats"), net("/proc/net/dev"), soft("/proc/softirqs");
    const auto real = lite::parse_memory(info);
    const auto live = lite::parse_cpus(stat);
    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    check(live.total && !live.cores.empty() && real && online > 0, "live Linux procfs base");
    check(lite::parse_load(load) && lite::parse_interfaces(net), "live load and net");
    // Minimal/container CI may mask diskstats or softirqs; require them in the two-host run.
    const auto disk_rows = lite::parse_disks(disk);
    const auto soft_rows = lite::parse_softirqs(soft);
    std::cout << "PASS aggregate=" << *usage << " warmup rollback zero precision units missing; "
              << "live cores=" << online << " total_bytes=" << real->total_bytes
              << " disks=" << (disk_rows ? disk_rows->size() : 0)
              << " softirqs=" << (soft_rows ? soft_rows->vectors.size() : 0) << '\n';
}
