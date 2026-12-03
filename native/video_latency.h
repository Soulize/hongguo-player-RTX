#pragma once
#include "vsr_shared.h"
#include <dxgi.h>
#include <array>

// Source PTS is measured against the undelayed HTML media clock. This includes
// decoding, VSR/NR/HDR and interpolation once, independent of the stage order.
inline bool HgVideoLatencyPublish(HgVsrShared& shared, LONG epoch, double pts,
        std::uint32_t rate, double age_ms = 0, LONG source = 1) {
    double media{};
    if (!rate || !HgVideoClockNow(shared, epoch, media)) return false;
    const double lag = (media - pts) * 1000.0 / rate - age_ms;
    if (!(lag >= 0 && lag <= 750)) return false;
    InterlockedExchange(&shared.video_delay_us, static_cast<LONG>(lag * 1000));
    InterlockedExchange(&shared.video_latency_source, source);
    InterlockedExchange64(&shared.video_latency_tick, static_cast<LONG64>(GetTickCount64()));
    InterlockedExchange(&shared.video_latency_epoch, epoch);
    return true;
}

// Flip-model statistics refine the Present-return sample when the driver
// supplies an unambiguous scanout timestamp. No GPU/CPU wait is introduced.
struct HgVideoPresentationClock {
    struct Tag { UINT count{}; LONG epoch{-1}; double pts{}; std::uint32_t rate{}; };
    std::array<Tag, 128> tags{};
    void Reset() { tags = {}; }
    void Presented(IDXGISwapChain* swap, HgVsrShared& shared, LONG epoch,
            double pts, std::uint32_t rate, UINT count = 1, double media_step = 0) {
        HgVideoLatencyPublish(shared, epoch, pts, rate);
        UINT last{};
        if (FAILED(swap->GetLastPresentCount(&last)) || !last) return;
        count = count > 0 && count <= 8 ? count : 1;
        for (UINT i = 0; i < count && last >= i; ++i)
            tags[(last-i) % tags.size()] = {last-i, epoch, pts-i*media_step, rate};
        DXGI_FRAME_STATISTICS stats{};
        if (FAILED(swap->GetFrameStatistics(&stats)) || !stats.PresentCount ||
                stats.SyncRefreshCount != stats.PresentRefreshCount || !stats.SyncQPCTime.QuadPart) return;
        const auto& tag = tags[stats.PresentCount % tags.size()];
        if (tag.count != stats.PresentCount || tag.epoch != epoch || tag.rate != rate) return;
        LARGE_INTEGER now{}, frequency{};
        QueryPerformanceCounter(&now); QueryPerformanceFrequency(&frequency);
        const double age = (now.QuadPart-stats.SyncQPCTime.QuadPart)*1000.0/frequency.QuadPart;
        if (age >= 0 && age <= 500)
            HgVideoLatencyPublish(shared, epoch, tag.pts, rate, age, 2);
    }
};
