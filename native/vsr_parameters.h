#pragma once

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <string_view>

struct HgVsrParameters {
    unsigned int quality_level{19u};
    float model_strength{1.0f};
};

static_assert(sizeof(unsigned int) == sizeof(std::uint32_t));
static_assert(sizeof(float) == sizeof(std::uint32_t));

inline constexpr std::uint64_t HgVsrPackParameters(HgVsrParameters value) {
    return (std::uint64_t{std::bit_cast<std::uint32_t>(value.model_strength)} << 32) |
        value.quality_level;
}

inline constexpr HgVsrParameters HgVsrUnpackParameters(std::uint64_t value) {
    return {static_cast<unsigned int>(value),
        std::bit_cast<float>(static_cast<std::uint32_t>(value >> 32))};
}

// The bridge sends a fixed-order, ASCII control body, separately from video pixels.
// Legacy toggle-only requests preserve the current parameter values.
inline bool HgVsrParseSettings(std::string_view body, bool& enabled, HgVsrParameters& parameters) {
    if (!body.starts_with("enabled=0") && !body.starts_with("enabled=1")) return false;
    const bool next_enabled = body[8] == '1';
    if (body.size() == 9) {
        enabled = next_enabled;
        return true;
    }
    body.remove_prefix(9);
    constexpr std::string_view quality_key = "&qualityLevel=";
    constexpr std::string_view strength_key = "&modelStrength=";
    if (!body.starts_with(quality_key)) return false;
    body.remove_prefix(quality_key.size());
    const auto separator = body.find(strength_key);
    if (separator == std::string_view::npos || separator == 0) return false;
    const auto quality = body.substr(0, separator);
    const auto strength = body.substr(separator + strength_key.size());
    if (strength.empty()) return false;
    HgVsrParameters next;
    const auto q = std::from_chars(quality.data(), quality.data() + quality.size(), next.quality_level);
    const auto s = std::from_chars(strength.data(), strength.data() + strength.size(), next.model_strength);
    if (q.ec != std::errc{} || q.ptr != quality.data() + quality.size() ||
            s.ec != std::errc{} || s.ptr != strength.data() + strength.size() ||
            !std::isfinite(next.model_strength) || next.model_strength < 0.0f || next.model_strength > 1.0f)
        return false;
    enabled = next_enabled;
    parameters = next;
    return true;
}
