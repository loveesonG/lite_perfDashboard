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
} // namespace

int main() {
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
    std::ifstream stat("/proc/stat"), info("/proc/meminfo");
    const auto real = lite::parse_memory(info);
    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    check(lite::parse_cpu(stat).has_value() && real && online > 0, "live Linux procfs");
    std::cout << "PASS aggregate=" << *usage << " warmup rollback zero precision units missing; "
              << "live cores=" << online << " total_bytes=" << real->total_bytes << '\n';
}
