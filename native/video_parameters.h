#pragma once
#include "hdr_parameters.h"
#include "video_pipeline.h"

struct HgDlssParameters {
    float intensity{1.0f};
    std::uint32_t preset{1}; // Magpie: 0 DLL default, 1 HT, 2 CC Small FP8.
    std::uint32_t style{1};
    float local_tone_strength{1.0f};
    float local_structure_strength{1.0f};
    float skin_structure_strength{0.3f};
    std::uint32_t use_auto_mask{1}, ui_correction{}, use_motion{1};
};
inline bool HgDlssValidParameters(HgDlssParameters value) {
    const auto strength = [](float v) { return std::isfinite(v) && v >= 0 && v <= 2; };
    return strength(value.intensity) && strength(value.local_tone_strength) &&
        strength(value.local_structure_strength) && strength(value.skin_structure_strength) &&
        value.preset <= 2 && value.style <= 2 && value.use_auto_mask <= 1 &&
        value.ui_correction <= 1 && value.use_motion <= 1;
}
inline constexpr std::uint64_t HgDlssPackParameters(HgDlssParameters value) {
    return (std::uint64_t{std::bit_cast<std::uint32_t>(value.intensity)} << 32) |
        (value.preset << 8) | value.style | (value.use_auto_mask << 16) |
        (value.ui_correction << 17) | (value.use_motion << 18);
}
inline constexpr HgDlssParameters HgDlssUnpackParameters(std::uint64_t value) {
    HgDlssParameters p{std::bit_cast<float>(static_cast<std::uint32_t>(value >> 32)),
        static_cast<std::uint32_t>((value >> 8) & 0xff), static_cast<std::uint32_t>(value & 0xff)};
    p.use_auto_mask = (value >> 16) & 1;
    p.ui_correction = (value >> 17) & 1;
    p.use_motion = (value >> 18) & 1;
    return p;
}
inline constexpr std::uint64_t HgVideoPackFloats(float a, float b) {
    return (std::uint64_t{std::bit_cast<std::uint32_t>(a)} << 32) | std::bit_cast<std::uint32_t>(b);
}
inline constexpr std::uint32_t kHgMotionQuick = 0, kHgMotionAmd = 1;
inline constexpr std::uint32_t kHgFgXeSS = 0, kHgFgNvidia = 1;
struct HgVideoPipelineSettings {
    HgVideoSettings video;
    bool dlss_enabled{};
    HgDlssParameters dlss;
    std::uint32_t order{kHgVideoDefaultOrder};
    std::uint32_t motion_source{kHgMotionAmd};
    std::uint32_t xess_fg_enabled{};
    std::uint32_t fg_backend{kHgFgXeSS}, nvfg_multiplier{2}, nvfg_quality{}, nvfg_scene_detection{1};
    std::uint32_t xess_fg_multiplier{2}, nr_max_height{1080}, nr_reuse_level{};
};
inline bool HgVideoParsePipelineSettings(std::string_view body, HgVideoPipelineSettings& settings) {
    const auto suffix = body.find("&dlssEnabled=");
    auto next = settings;
    if (!HgVideoParseSettings(body.substr(0, suffix), next.video)) return false;
    if (suffix != std::string_view::npos) {
        body.remove_prefix(suffix + sizeof("&dlssEnabled=") - 1);
        if (body.empty() || (body.front() != '0' && body.front() != '1')) return false;
        next.dlss_enabled = body.front() == '1';
        body.remove_prefix(1);
        const auto field = [&body](std::string_view key, auto& value) {
            if (!body.starts_with(key)) return false;
            body.remove_prefix(key.size());
            const auto end = body.find('&');
            const auto number = body.substr(0, end);
            if (number.empty()) return false;
            const auto parsed = std::from_chars(number.data(), number.data() + number.size(), value);
            if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size()) return false;
            body.remove_prefix(number.size());
            return true;
        };
        if (!field("&dlssIntensity=", next.dlss.intensity) || !field("&dlssPreset=", next.dlss.preset) ||
                !field("&dlssStyle=", next.dlss.style) || !field("&pipelineOrder=", next.order)) return false;
        if (!body.empty() &&
                (!field("&dlssLocalToneStrength=", next.dlss.local_tone_strength) ||
                 !field("&dlssLocalStructureStrength=", next.dlss.local_structure_strength) ||
                 !field("&dlssSkinStructureStrength=", next.dlss.skin_structure_strength) ||
                 !field("&dlssUseAutoMask=", next.dlss.use_auto_mask) ||
                 !field("&dlssUiCorrection=", next.dlss.ui_correction) ||
                 !field("&dlssUseMotion=", next.dlss.use_motion) ||
                 !field("&motionSource=", next.motion_source) ||
                 !field("&xessFgEnabled=", next.xess_fg_enabled))) return false;
        if (!body.empty() && (!field("&fgBackend=", next.fg_backend) ||
                !field("&nvfgMultiplier=", next.nvfg_multiplier) || !field("&nvfgQuality=", next.nvfg_quality) ||
                !field("&nvfgSceneDetection=", next.nvfg_scene_detection))) return false;
        if (!body.empty() && (!field("&xessFgMultiplier=", next.xess_fg_multiplier) ||
                !field("&nrMaxHeight=", next.nr_max_height) || !field("&nrReuseLevel=", next.nr_reuse_level))) return false;
        if (!body.empty() || !HgDlssValidParameters(next.dlss) || !HgVideoValidOrder(next.order) ||
                next.motion_source > kHgMotionAmd || next.xess_fg_enabled > 1 || next.fg_backend > kHgFgNvidia ||
                next.nvfg_multiplier < 2 || next.nvfg_multiplier > 8 || next.nvfg_quality > 2 || next.nvfg_scene_detection > 1 ||
                next.xess_fg_multiplier < 2 || next.xess_fg_multiplier > 6 || next.nr_reuse_level > 3 ||
                (next.nr_max_height != 0 && next.nr_max_height != 720 && next.nr_max_height != 1080)) return false;
    }
    settings = next;
    return true;
}
