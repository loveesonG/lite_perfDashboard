#pragma once
#include <charconv>
#include <concepts>
#include <optional>
#include <string_view>

namespace lite {
template<std::unsigned_integral T>
[[nodiscard]] std::optional<T> decimal(std::string_view input) {
    if (input.empty()) return std::nullopt;
    T value{};
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, value, 10);
    if (result.ec != std::errc{} || result.ptr != end) return std::nullopt;
    return value;
}
} // namespace lite
