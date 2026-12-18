#pragma once
#include <cstddef>
#include <string_view>

namespace lite {
inline constexpr int max_gpus = 64;
inline constexpr int max_cores = 8192;
inline constexpr int max_devices = 4096;
inline constexpr int max_softirqs = 256;
inline constexpr std::size_t max_procfs_bytes = 1024 * 1024;

// Restrict labels to printable ASCII without separators or JSON escapes.
[[nodiscard]] inline bool valid_metric_name(std::string_view name, std::size_t limit) {
    if (name.empty() || name.size() > limit) return false;
    for (const char c : name)
        if (c < '!' || c > '~' || c == ':' || c == '/' || c == '"' || c == '\\') return false;
    return true;
}
inline constexpr std::size_t max_disk_name = 63;
inline constexpr std::size_t max_interface_name = 15;
inline constexpr std::size_t max_softirq_name = 32;
} // namespace lite
