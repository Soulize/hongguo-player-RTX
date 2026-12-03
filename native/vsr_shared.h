#pragma once

#include <windows.h>
#include <cstdint>
#include "vsr_parameters.h"
#include "hdr_parameters.h"
#include "video_parameters.h"

inline constexpr std::uint32_t kHgVsrMagic = 0x48565352;
inline constexpr std::uint32_t kHgVsrProtocol = 14;

// Only counters and controls are shared. Handles are duplicated into the GPU
// process explicitly; no world-writable named object or elevated token is used.
struct alignas(8) HgVsrShared {
    std::uint32_t magic;
    std::uint32_t version;
    volatile LONG owner_alive;
    volatile LONG enabled;
    volatile LONG nvidia_found;
    volatile LONG initialized_gpus;
    volatile LONG hook_tables;
    volatile LONG hook_error;
    volatile LONG injection_failures;
    volatile LONG last_win32_error;
    volatile LONG fallback_disabled;
    volatile LONG last_extension_hr;
    volatile LONG last_blit_hr;
    volatile LONG host_pid;
    volatile LONG gpu_pid;
    volatile LONG sdk_loaded;
    volatile LONG sdk_initialized;
    volatile LONG sdk_result;
    volatile LONG hdr_enabled;
    volatile LONG hdr_sdk_loaded;
    volatile LONG hdr_sdk_initialized;
    volatile LONG hdr_sdk_result;
    volatile LONG dlss_enabled;
    volatile LONG dlss_sdk_loaded;
    volatile LONG dlss_sdk_initialized;
    volatile LONG dlss_sdk_result;
    volatile LONG dlss_stage;
    volatile LONG pipeline_order{kHgVideoDefaultOrder};
    volatile LONG last_pipeline_order;
    volatile LONG dlss_runtime_present;
    volatile LONG history_epoch;
    volatile LONG motion_source{kHgMotionAmd};
    volatile LONG motion_result;
    volatile LONG motion_resets;
    volatile LONG xess_fg_enabled;
    volatile LONG xess_fg_multiplier{2}, xess_fg_max_multiplier{2}, xess_fg_effective_multiplier{2}, xess_mfg_compat{};
    volatile LONG nr_max_height{1080}, nr_reuse_level{}, nr_width{}, nr_height{};
    alignas(8) volatile LONG64 nr_inferred{}, nr_reused{}, motion_evaluations{}, motion_cache_hits{};
    volatile LONG fg_backend{kHgFgXeSS}, nvfg_multiplier{2}, nvfg_quality{}, nvfg_scene_detection{1};
    volatile LONG nvfg_loaded{}, nvfg_initialized{}, nvfg_result{}, nvfg_cuda_result{}, nvfg_stage{}, nvfg_present_result{}, nvfg_pair_us{}, nvfg_ready_epoch{-1};
    alignas(8) volatile LONG64 nvfg_submissions{}, nvfg_generated{}, nvfg_frames{}, nvfg_failures{}, nvfg_dropped{};
    alignas(8) volatile LONG64 nvfg_rebuilds{}, nvfg_rate_changes{}, nvfg_timeline_resets{};
    volatile LONG xess_fg_loaded;
    volatile LONG xess_fg_initialized;
    volatile LONG xess_fg_result;
    volatile LONG xess_fg_stage;
    volatile LONG xess_fg_present_result;
    volatile LONG xess_fg_last_count;
    alignas(8) volatile LONG64 xess_fg_window;
    alignas(8) volatile LONG64 xess_fg_last_tick;
    alignas(8) volatile LONG64 xess_fg_submissions;
    alignas(8) volatile LONG64 xess_fg_frames;
    alignas(8) volatile LONG64 xess_fg_failures;
    volatile LONG shared_webviews;
    volatile LONG shared_bridge_error;
    volatile LONG loader_hooks;
    alignas(8) volatile LONG64 webview_parent_window;
    alignas(8) volatile LONG64 sdk_parameters =
        std::bit_cast<LONG64>(HgVsrPackParameters(HgVsrParameters{}));
    alignas(8) volatile LONG64 hdr_parameters =
        std::bit_cast<LONG64>(HgHdrPackParameters(HgHdrParameters{}));
    alignas(8) volatile LONG64 dlss_parameters =
        std::bit_cast<LONG64>(HgDlssPackParameters(HgDlssParameters{}));
    alignas(8) volatile LONG64 dlss_local_parameters = std::bit_cast<LONG64>(HgVideoPackFloats(1, 1));
    alignas(8) volatile LONG64 dlss_skin_parameters =
        std::bit_cast<std::uint32_t>(HgDlssParameters{}.skin_structure_strength);
    alignas(8) volatile LONG64 dlss_api_calls;
    alignas(8) volatile LONG64 dlss_api_accepted;
    alignas(8) volatile LONG64 dlss_api_failed;
    alignas(8) volatile LONG64 dlss_frames;
    alignas(8) volatile LONG64 hdr_api_calls;
    alignas(8) volatile LONG64 hdr_api_accepted;
    alignas(8) volatile LONG64 hdr_api_failed;
    alignas(8) volatile LONG64 hdr_frames;
    alignas(8) volatile LONG64 blits;
    alignas(8) volatile LONG64 api_calls;
    alignas(8) volatile LONG64 api_accepted;
    alignas(8) volatile LONG64 api_failed;
    alignas(8) volatile LONG64 fallbacks;
    alignas(8) volatile LONG64 last_tick;
    alignas(8) volatile LONG64 sdk_frames;
    volatile LONG presented_fps_x100;
    volatile LONG capture_us, present_us, native_us, round_trip_us;
    alignas(8) volatile LONG64 presented_frames;
    alignas(8) volatile LONG64 frame_metrics_tick;
    WCHAR adapter_name[128];
    volatile LONG motion_width{}, motion_height{}, motion_after_vsr{};
    volatile LONG gpu_input_active{}, gpu_input_result{}, gpu_input_delta_us{};
    alignas(8) volatile LONG64 gpu_input_frames{}, gpu_input_failures{};
    volatile LONG video_clock_sequence{}, video_clock_epoch{-1}, video_clock_rate{1000};
    alignas(8) volatile LONG64 video_clock_media_ms{}, video_clock_tick{};
    volatile LONG video_delay_us{}, video_latency_epoch{-1}, video_latency_source{};
    alignas(8) volatile LONG64 video_latency_tick{}, nvfg_replaced_inputs{}, nvfg_replaced_packets{};
};

// One UI-thread writer; the presenter reads a consistent original HTML/audio
// clock without making COM calls or reading renderer-writable memory.
inline void HgVideoClockPublish(HgVsrShared& s, std::uint32_t media_ms, std::uint32_t rate) {
    InterlockedIncrement(&s.video_clock_sequence);
    InterlockedExchange64(&s.video_clock_media_ms, media_ms);
    InterlockedExchange64(&s.video_clock_tick, static_cast<LONG64>(GetTickCount64()));
    InterlockedExchange(&s.video_clock_rate, static_cast<LONG>(rate));
    InterlockedExchange(&s.video_clock_epoch, InterlockedCompareExchange(&s.history_epoch, 0, 0));
    InterlockedIncrement(&s.video_clock_sequence);
}
inline bool HgVideoClockNow(HgVsrShared& s, LONG epoch, double& media_ms) {
    for (unsigned i = 0; i != 4; ++i) {
        const auto sequence = InterlockedCompareExchange(&s.video_clock_sequence, 0, 0);
        if (sequence & 1) continue;
        const auto tick = InterlockedCompareExchange64(&s.video_clock_tick, 0, 0);
        const auto media = InterlockedCompareExchange64(&s.video_clock_media_ms, 0, 0);
        const auto rate = InterlockedCompareExchange(&s.video_clock_rate, 0, 0);
        const auto clock_epoch = InterlockedCompareExchange(&s.video_clock_epoch, 0, 0);
        if (sequence != InterlockedCompareExchange(&s.video_clock_sequence, 0, 0)) continue;
        const auto now = GetTickCount64();
        if (!tick || clock_epoch != epoch || !rate || now < static_cast<ULONGLONG>(tick) || now - tick > 2000) return false;
        media_ms = static_cast<double>(media) + (now - tick) * (static_cast<double>(rate) / 1000);
        return true;
    }
    return false;
}

inline HgVsrParameters HgVsrReadParameters(HgVsrShared& shared) {
    return HgVsrUnpackParameters(std::bit_cast<std::uint64_t>(
        InterlockedCompareExchange64(&shared.sdk_parameters, 0, 0)));
}

inline void HgVsrWriteParameters(HgVsrShared& shared, HgVsrParameters parameters) {
    InterlockedExchange64(&shared.sdk_parameters,
        std::bit_cast<LONG64>(HgVsrPackParameters(parameters)));
}

inline HgHdrParameters HgHdrReadParameters(HgVsrShared& shared) {
    return HgHdrUnpackParameters(std::bit_cast<std::uint64_t>(
        InterlockedCompareExchange64(&shared.hdr_parameters, 0, 0)));
}

inline void HgHdrWriteParameters(HgVsrShared& shared, HgHdrParameters parameters) {
    InterlockedExchange64(&shared.hdr_parameters,
        std::bit_cast<LONG64>(HgHdrPackParameters(parameters)));
}

inline bool HgVideoEnabled(HgVsrShared& shared) {
    return InterlockedCompareExchange(&shared.enabled, 0, 0) != 0 ||
        InterlockedCompareExchange(&shared.hdr_enabled, 0, 0) != 0 ||
        InterlockedCompareExchange(&shared.dlss_enabled, 0, 0) != 0 ||
        InterlockedCompareExchange(&shared.xess_fg_enabled, 0, 0) != 0;
}

inline HgDlssParameters HgDlssReadParameters(HgVsrShared& shared) {
    auto p = HgDlssUnpackParameters(std::bit_cast<std::uint64_t>(
        InterlockedCompareExchange64(&shared.dlss_parameters, 0, 0)));
    const auto local = std::bit_cast<std::uint64_t>(InterlockedCompareExchange64(&shared.dlss_local_parameters, 0, 0));
    p.local_tone_strength = std::bit_cast<float>(static_cast<std::uint32_t>(local >> 32));
    p.local_structure_strength = std::bit_cast<float>(static_cast<std::uint32_t>(local));
    p.skin_structure_strength = std::bit_cast<float>(static_cast<std::uint32_t>(
        InterlockedCompareExchange64(&shared.dlss_skin_parameters, 0, 0)));
    return p;
}
inline void HgDlssWriteParameters(HgVsrShared& shared, HgDlssParameters parameters) {
    InterlockedExchange64(&shared.dlss_local_parameters,
        std::bit_cast<LONG64>(HgVideoPackFloats(parameters.local_tone_strength, parameters.local_structure_strength)));
    InterlockedExchange64(&shared.dlss_skin_parameters, std::bit_cast<std::uint32_t>(parameters.skin_structure_strength));
    InterlockedExchange64(&shared.dlss_parameters, std::bit_cast<LONG64>(HgDlssPackParameters(parameters)));
}

struct HgVsrInitArgs {
    std::uint32_t magic;
    std::uint32_t version;
    HANDLE mapping; // already duplicated into the receiving process
};

static_assert(sizeof(void*) == 8, "The target and bridge must both be x64");
