#pragma once
#include <array>
#include <cstdint>

inline constexpr std::uint32_t kHgVsrEffect = 1;
inline constexpr std::uint32_t kHgHdrEffect = 2;
inline constexpr std::uint32_t kHgDlssEffect = 4;
inline constexpr std::uint32_t kHgXessFgEffect = 8; // Presentation endpoint, after the selected image stages.
// Keep the existing wire/preference IDs for the two retained orders.
inline constexpr std::uint32_t kHgVideoNrFirstOrder = 1;
inline constexpr std::uint32_t kHgVideoVsrFirstOrder = 3;
inline constexpr std::uint32_t kHgVideoDefaultOrder = kHgVideoVsrFirstOrder;
inline constexpr std::array<std::array<std::uint32_t, 3>, 2> kHgVideoOrders{{
    {kHgDlssEffect, kHgVsrEffect, kHgHdrEffect},
    {kHgVsrEffect, kHgDlssEffect, kHgHdrEffect},
}};
inline constexpr bool HgVideoValidOrder(std::uint32_t order) {
    return order == kHgVideoNrFirstOrder || order == kHgVideoVsrFirstOrder;
}
inline constexpr bool HgVsrValidEffects(std::uint32_t effects) {
    return effects && (effects & ~(kHgVsrEffect | kHgHdrEffect | kHgDlssEffect | kHgXessFgEffect)) == 0;
}

struct HgVideoStage {
    std::uint32_t effect{}, width{}, height{};
    bool hdr{};
};
struct HgVideoPlan {
    std::array<HgVideoStage, 3> stages{};
    std::uint32_t count{};
};

// Dimensions change at VSR, and the HDR transfer/precision begins at TrueHDR.
// Later stages preserve that color contract regardless of their position.
inline constexpr bool HgVideoMakePlan(std::uint32_t effects, std::uint32_t order,
        std::uint32_t input_width, std::uint32_t input_height,
        std::uint32_t output_width, std::uint32_t output_height, HgVideoPlan& plan) {
    if (!HgVsrValidEffects(effects) || !HgVideoValidOrder(order) || !input_width || !input_height ||
            (!(effects & kHgVsrEffect) && (input_width != output_width || input_height != output_height)))
        return false;
    plan = {};
    auto width = input_width, height = input_height;
    bool hdr{};
    for (const auto effect : kHgVideoOrders[order == kHgVideoVsrFirstOrder ? 1 : 0]) {
        if (!(effects & effect)) continue;
        if (effect == kHgVsrEffect) { width = output_width; height = output_height; }
        if (effect == kHgHdrEffect) hdr = true;
        plan.stages[plan.count++] = {effect, width, height, hdr};
    }
    return true;
}
