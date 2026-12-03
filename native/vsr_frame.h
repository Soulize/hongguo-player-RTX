#pragma once
#include <cstdint>
#include "video_pipeline.h"

inline constexpr std::uint32_t kHgVsrFrameMagic = 0x48564631;
inline constexpr std::uint32_t kHgVsrFrameVersion = 3;
inline constexpr std::uint32_t kHgVsrRgba8 = 1;
inline constexpr std::uint32_t kHgVsrHdrRgb10 = 2;
inline constexpr std::uint32_t kHgVsrNativeSurface = 3; // Header-only acknowledgment; pixels remain on the GPU.
inline constexpr std::uint32_t kHgVsrFrameMaxDimension = 4096;
inline constexpr std::uint64_t kHgVsrFrameMaxBytes =
    std::uint64_t{kHgVsrFrameMaxDimension} * kHgVsrFrameMaxDimension * 4;

// Both messages use little-endian uint32 fields followed by tightly packed
// four-byte pixels. Input is RGBA8; HDR output is PQ/Rec.2020 RGB10A2.
// No video URL, decoder state, or browser credentials cross IPC.
struct HgVsrFrameRequest {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t input_width;
    std::uint32_t input_height;
    std::uint32_t output_width;
    std::uint32_t output_height;
    std::uint32_t effects{kHgVsrEffect};
    std::uint32_t pipeline_order{kHgVideoDefaultOrder};
};

struct HgVsrFrameResponse {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t pixel_format{kHgVsrRgba8};
    std::uint32_t effects{kHgVsrEffect};
};
static_assert(sizeof(HgVsrFrameRequest) == 32);
static_assert(sizeof(HgVsrFrameResponse) == 24);
