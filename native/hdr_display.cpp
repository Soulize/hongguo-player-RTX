#include "hdr_display.h"

#include <vector>

namespace {
constexpr UINT32 kDisplayFlags = QDC_ONLY_ACTIVE_PATHS;
constexpr int kDisplayQueryAttempts = 3;
}

double HgHdrSdrWhiteNits(HWND window) noexcept {
    const HMONITOR monitor = window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) :
        MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW monitor_info{};
    monitor_info.cbSize = sizeof(monitor_info);
    if (!monitor || !GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO*>(&monitor_info))) return 0.0;

    try {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths;
        std::vector<DISPLAYCONFIG_MODE_INFO> modes;
        for (int attempt = 0; attempt < kDisplayQueryAttempts; ++attempt) {
            UINT32 path_count{}, mode_count{};
            if (GetDisplayConfigBufferSizes(kDisplayFlags, &path_count, &mode_count) != ERROR_SUCCESS ||
                !path_count || !mode_count) return 0.0;
            paths.resize(path_count);
            modes.resize(mode_count);
            const LONG status = QueryDisplayConfig(kDisplayFlags, &path_count, paths.data(),
                &mode_count, modes.data(), nullptr);
            // A monitor can be connected between the size and contents queries.
            if (status == ERROR_INSUFFICIENT_BUFFER) continue;
            if (status != ERROR_SUCCESS) return 0.0;

            for (UINT32 i = 0; i < path_count; ++i) {
                const auto& path = paths[i];
                DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
                source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                source.header.size = sizeof(source);
                source.header.adapterId = path.sourceInfo.adapterId;
                source.header.id = path.sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
                    CompareStringOrdinal(monitor_info.szDevice, -1, source.viewGdiDeviceName, -1, TRUE) != CSTR_EQUAL)
                    continue;

                DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
                white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
                white.header.size = sizeof(white);
                white.header.adapterId = path.targetInfo.adapterId;
                white.header.id = path.targetInfo.id;
                if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel)
                    return white.SDRWhiteLevel * 80.0 / 1000.0;
            }
            return 0.0;
        }
    } catch (...) {
        // A failed allocation must leave the caller free to use its fallback.
    }
    return 0.0;
}
