#pragma once
#include <cstdint>
#include <string_view>

namespace fr {
// AC-123. Only the previous fixed port is allowed in the dynamic range.
// Neither endpoint probes other ports or silently substitutes a default.
inline constexpr uint16_t port = 42110;
inline constexpr uint16_t legacy_port = 52110;

constexpr bool valid_port(uint32_t value) noexcept
{
    return (value >= 1024 && value <= 49151) || value == legacy_port;
}

namespace detail {
template<class Char>
constexpr uint16_t parse_tcp_port(std::basic_string_view<Char> text) noexcept
{
    if (text.size() < 4 || text.size() > 5 || text.front() == '0')
        return 0;
    uint32_t value = 0;
    for (const auto c : text) {
        if (c < '0' || c > '9')
            return 0;
        value = value * 10 + static_cast<uint32_t>(c - '0');
    }
    return valid_port(value) ? static_cast<uint16_t>(value) : 0;
}
} // namespace detail

constexpr uint16_t parse_port(std::string_view text) noexcept { return detail::parse_tcp_port(text); }
constexpr uint16_t parse_port(std::wstring_view text) noexcept { return detail::parse_tcp_port(text); }
} // namespace fr
