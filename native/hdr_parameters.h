#pragma once

#include "vsr_parameters.h"
#include <array>

struct HgHdrParameters {
    unsigned int contrast{125u};
    unsigned int saturation{75u};
    unsigned int middle_gray{44u};
    unsigned int peak_nits{1000u};
};

inline constexpr bool HgHdrValidParameters(HgHdrParameters value) {
    return value.contrast <= 200u && value.saturation <= 200u &&
        value.middle_gray >= 10u && value.middle_gray <= 100u &&
        value.peak_nits >= 400u && value.peak_nits <= 2000u;
}

inline constexpr std::uint64_t HgHdrPackParameters(HgHdrParameters value) {
    return std::uint64_t{value.contrast} | (std::uint64_t{value.saturation} << 16) |
        (std::uint64_t{value.middle_gray} << 32) | (std::uint64_t{value.peak_nits} << 48);
}

inline constexpr HgHdrParameters HgHdrUnpackParameters(std::uint64_t value) {
    return {static_cast<unsigned int>(value & 0xffffu),
        static_cast<unsigned int>((value >> 16) & 0xffffu),
        static_cast<unsigned int>((value >> 32) & 0xffffu),
        static_cast<unsigned int>(value >> 48)};
}

struct HgVideoSettings {
    bool vsr_enabled{};
    bool hdr_enabled{};
    HgVsrParameters vsr;
    HgHdrParameters hdr;
};

inline bool HgVideoParseSettings(std::string_view body, HgVideoSettings& settings) {
    constexpr std::string_view hdr_key = "&hdrEnabled=";
    const auto hdr_start = body.find(hdr_key);
    auto next = settings;
    if (!HgVsrParseSettings(body.substr(0, hdr_start), next.vsr_enabled, next.vsr)) return false;
    if (hdr_start != std::string_view::npos) {
        body.remove_prefix(hdr_start + hdr_key.size());
        if (body.empty() || (body.front() != '0' && body.front() != '1')) return false;
        next.hdr_enabled = body.front() == '1';
        body.remove_prefix(1);
        constexpr std::array<std::string_view, 4> keys{
            "&hdrContrast=", "&hdrSaturation=", "&hdrMiddleGray=", "&hdrPeakNits="};
        std::array<unsigned int*, 4> values{&next.hdr.contrast, &next.hdr.saturation,
            &next.hdr.middle_gray, &next.hdr.peak_nits};
        for (std::size_t index = 0; index < keys.size(); ++index) {
            if (!body.starts_with(keys[index])) return false;
            body.remove_prefix(keys[index].size());
            const auto end = body.find('&');
            const auto number = body.substr(0, end);
            if (number.empty()) return false;
            const auto parsed = std::from_chars(number.data(), number.data() + number.size(), *values[index]);
            if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size()) return false;
            body.remove_prefix(number.size());
        }
        if (!body.empty() || !HgHdrValidParameters(next.hdr)) return false;
    }
    settings = next;
    return true;
}
