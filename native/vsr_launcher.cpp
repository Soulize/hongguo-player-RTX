// Static versions process video frames through the SDK in the player host.
#include <winsock2.h>
#include <windows.h>
#include <dxgi1_2.h>
#ifndef HG_VSR_STATIC_PROXY
#include <shellapi.h>
#include <tlhelp32.h>
#include <winternl.h>
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <memory>
#include <new>
#include <process.h>
#include <string>
#include <string_view>
#include <thread>
#ifndef HG_VSR_STATIC_PROXY
#include <unordered_map>
#endif
#include <utility>
#include <vector>

#include "vsr_config.h"
#include "vsr_shared.h"
#ifdef HG_RTX_ADAPTIVE_HOST
#include "player_identity.h"
#endif
#ifdef HG_VSR_STATIC_PROXY
#include "sdk_host.h"
#include "ngx_dlss.h"
#include "xess_fg.h"
#include "nvfg.h"
#include "hdr_display.h"
#ifndef HG_VSR_HOST_PROBE
#include "webview_attach.h"
#endif
#elif defined(HG_VSR_HOST_PROBE)
#error HG_VSR_HOST_PROBE requires HG_VSR_STATIC_PROXY
#endif

namespace {
#ifdef HG_VSR_STATIC_PROXY
#ifndef HG_VSR_HOST_PROBE
constexpr std::wstring_view kPlayer = L"hongguo-v1.2.32-windows-amd64.exe";
constexpr std::wstring_view kHook = L"version.dll";
#endif
constexpr std::string_view kFrameType = "application/octet-stream";
constexpr std::size_t kMaxFrameRequest = sizeof(HgVsrFrameRequest) + kHgVsrFrameMaxBytes;
#else
constexpr std::wstring_view kPlayer = L"hongguo-player.exe";
constexpr std::wstring_view kHook = L"hongguo-vsr-hook.dll";
constexpr std::wstring_view kWebView = L"msedgewebview2.exe";
constexpr std::wstring_view kBrowserArgs = L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS=";
constexpr DWORD kCallTimeout = 5000;
#endif
constexpr std::string_view kOrigin = "http://wails.localhost";
constexpr std::string_view kToken = HG_VSR_TOKEN;
constexpr int kHttpLimit = 8192;
constexpr DWORD kHttpTimeout = 2000;
static_assert(HG_VSR_PORT > 0 && HG_VSR_PORT <= 65535);
static_assert(kToken.size() == 64);

struct Handle {
    HANDLE value{};
    explicit Handle(HANDLE h = nullptr) : value(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    ~Handle() { if (value) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const { return value != nullptr; }
};

struct Socket {
    SOCKET value{INVALID_SOCKET};
    ~Socket() { if (value != INVALID_SOCKET) closesocket(value); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    explicit Socket(SOCKET s) : value(s) {}
    explicit operator bool() const { return value != INVALID_SOCKET; }
};

struct Winsock {
    WSADATA data{};
    int result = WSAStartup(MAKEWORD(2, 2), &data);
    ~Winsock() { if (result == 0) WSACleanup(); }
};

#ifndef HG_VSR_STATIC_PROXY
struct SharedView {
    HgVsrShared* value{};
    ~SharedView() { if (value) UnmapViewOfFile(value); }
};
#endif

#ifndef HG_VSR_HOST_PROBE
std::wstring ModulePath(HMODULE module = nullptr) {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length == path.size()) return {};
    path.resize(length);
    return path;
}

std::wstring_view FileName(std::wstring_view path) {
    const auto slash = path.find_last_of(L"\\/");
    return slash == std::wstring_view::npos ? path : path.substr(slash + 1);
}

bool EqualPath(std::wstring_view a, std::wstring_view b) {
    return !a.empty() && a.size() == b.size() &&
        CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
            b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
#endif

#ifndef HG_VSR_STATIC_PROXY
std::vector<std::wstring> SplitCommandLine(const wchar_t* command) {
    int argc{};
    LPWSTR* argv = CommandLineToArgvW(command, &argc);
    if (!argv) return {};
    std::vector<std::wstring> result(argv, argv + argc);
    LocalFree(argv);
    return result;
}

std::wstring Quote(std::wstring_view value) {
    std::wstring quoted(1, L'"');
    std::size_t slashes = 0;
    for (wchar_t ch : value) {
        if (ch == L'\\') { ++slashes; continue; }
        quoted.append(ch == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        quoted.push_back(ch);
        slashes = 0;
    }
    quoted.append(2 * slashes, L'\\');
    quoted.push_back(L'"');
    return quoted;
}
#endif

std::wstring SelectAdapter(HgVsrShared& shared) {
    IDXGIFactory1* factory{};
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return {};
    std::wstring flag;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* adapter{};
        if (FAILED(factory->EnumAdapters1(i, &adapter))) break;
        DXGI_ADAPTER_DESC1 info{};
        const HRESULT hr = adapter->GetDesc1(&info);
        adapter->Release();
        if (FAILED(hr) || info.VendorId != 0x10de || (info.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        wcsncpy_s(shared.adapter_name, _countof(shared.adapter_name), info.Description, _TRUNCATE);
        InterlockedExchange(&shared.nvidia_found, 1);
#ifndef HG_VSR_STATIC_PROXY
        flag = L"--use-adapter-luid=" + std::to_wstring(info.AdapterLuid.HighPart) +
            L"," + std::to_wstring(info.AdapterLuid.LowPart);
#endif
        break;
    }
    factory->Release();
    return flag;
}

#ifndef HG_VSR_STATIC_PROXY
std::wstring BrowserArgs(std::wstring_view inherited, const std::wstring& adapter) {
    const auto args = SplitCommandLine((L"webview " + std::wstring(inherited)).c_str());
    std::wstring merged;
    std::wstring disabled;
    constexpr std::wstring_view disable = L"--disable-features=";
    bool added_overlay = false;
    bool forced_overlay = false;
    const auto append = [&](std::wstring_view argument) {
        if (!merged.empty()) merged.push_back(L' ');
        if (argument.find_first_of(L" \t\"") == std::wstring_view::npos && !argument.empty())
            merged.append(argument);
        else merged += Quote(argument);
    };
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::wstring_view arg = args[i];
        if (arg.starts_with(disable)) {
            if (!disabled.empty()) disabled.push_back(L',');
            disabled.append(arg.substr(disable.size()));
        } else if (arg == L"--disable-features" || arg.starts_with(L"--use-angle=") ||
            (!adapter.empty() && arg.starts_with(L"--use-adapter-luid="))) {
            continue;
        } else {
            if (arg == L"--enable-direct-composition-video-overlays") added_overlay = true;
            if (arg == L"--force-video-overlays") forced_overlay = true;
            append(arg);
        }
    }
    append(L"--use-angle=d3d11");
    if (!added_overlay) append(L"--enable-direct-composition-video-overlays");
    if (!forced_overlay) append(L"--force-video-overlays");
    if (!disabled.empty()) disabled.push_back(L',');
    // Avoid stacking Edge super resolution with the SDK; leave HDR and GPU workarounds untouched.
    disabled += L"msSuperResolution";
    append(std::wstring(disable) + disabled);
    if (!adapter.empty()) append(adapter);
    return merged;
}

std::wstring PlayerEnvironment(const std::wstring& adapter) {
    LPWCH entries = GetEnvironmentStringsW();
    if (!entries) return {};
    std::vector<std::wstring> env;
    std::wstring inherited;
    for (const wchar_t* p = entries; *p; p += std::wcslen(p) + 1) {
        const std::wstring_view entry(p);
        if (entry.size() >= kBrowserArgs.size() && EqualPath(entry.substr(0, kBrowserArgs.size()), kBrowserArgs))
            inherited = entry.substr(kBrowserArgs.size());
        else env.emplace_back(entry);
    }
    FreeEnvironmentStringsW(entries);
    env.emplace_back(std::wstring(kBrowserArgs) + BrowserArgs(inherited, adapter));
    std::sort(env.begin(), env.end(), [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    std::wstring block;
    for (const auto& entry : env) {
        block += entry;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}
#endif

LONG Read(volatile LONG& field) { return InterlockedCompareExchange(&field, 0, 0); }
LONG64 Read(volatile LONG64& field) { return InterlockedCompareExchange64(&field, 0, 0); }

std::string Utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto len = static_cast<int>(text.size());
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), len, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string out(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), len, out.data(), bytes, nullptr, nullptr);
    return out;
}

std::string JsonString(std::string_view input) {
    std::string result(1, '"');
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char c : input) {
        if (c < 32) {
            result += "\\u00";
            result += hex[c >> 4];
            result += hex[c & 15];
        } else {
            if (c == '"' || c == '\\') result += '\\';
            result += static_cast<char>(c);
        }
    }
    result += '"';
    return result;
}

std::string Status(HgVsrShared& shared) {
    std::string json("{");
    const auto property = [&](const char* name) {
        if (json.size() != 1) json += ',';
        json += '"'; json += name; json += "\":";
    };
    const auto boolean = [&](const char* name, bool value) { property(name); json += value ? "true" : "false"; };
    const auto number = [&](const char* name, LONG64 value) { property(name); json += std::to_string(value); };
    boolean("connected", Read(shared.owner_alive) != 0);
#ifdef HG_VSR_STATIC_PROXY
    property("backend"); json += "\"host-shared-buffer\"";
    number("sharedWebviews", Read(shared.shared_webviews));
    number("sharedBridgeError", static_cast<DWORD>(Read(shared.shared_bridge_error)));
    number("loaderHooks", Read(shared.loader_hooks));
    boolean("staticBootstrap", true);
    number("hostPid", static_cast<DWORD>(Read(shared.host_pid)));
    boolean("sdkLoaded", Read(shared.sdk_loaded) != 0);
    boolean("sdkInitialized", Read(shared.sdk_initialized) != 0);
    number("sdkResult", static_cast<DWORD>(Read(shared.sdk_result)));
    number("sdkFrames", Read(shared.sdk_frames));
    number("framePipelineSlots", 2);
    number("presentedFrames", Read(shared.presented_frames));
    const auto metrics_tick = static_cast<ULONGLONG>(Read(shared.frame_metrics_tick));
    const bool metrics_live = metrics_tick && GetTickCount64() - metrics_tick < 5000;
    boolean("frameMetricsLive", metrics_live);
    property("presentedFps"); json += std::to_string(metrics_live ? Read(shared.presented_fps_x100) / 100.0 : 0.0);
    const auto duration = [&](const char* name, volatile LONG& field) {
        property(name); json += metrics_live ? std::to_string(Read(field) / 1000.0) : "null";
    };
    duration("captureMs", shared.capture_us); duration("presentMs", shared.present_us);
    duration("roundTripMs", shared.round_trip_us); duration("nativeMs", shared.native_us);
    boolean("dlssRuntimePresent", Read(shared.dlss_runtime_present) != 0);
    boolean("dlssEnabled", Read(shared.dlss_enabled) != 0);
    boolean("dlssSdkLoaded", Read(shared.dlss_sdk_loaded) != 0);
    boolean("dlssSdkInitialized", Read(shared.dlss_sdk_initialized) != 0);
    number("dlssSdkResult", static_cast<DWORD>(Read(shared.dlss_sdk_result)));
    number("dlssStage", Read(shared.dlss_stage));
    number("dlssApiCalls", Read(shared.dlss_api_calls));
    number("dlssApiAccepted", Read(shared.dlss_api_accepted));
    number("dlssApiFailed", Read(shared.dlss_api_failed));
    number("dlssFrames", Read(shared.dlss_frames));
    number("pipelineOrder", Read(shared.pipeline_order));
    number("lastPipelineOrder", Read(shared.last_pipeline_order));
    const auto dlss = HgDlssReadParameters(shared);
    property("dlssParameters");
    json += "{\"intensity\":" + std::to_string(dlss.intensity) + ",\"preset\":" +
        std::to_string(dlss.preset) + ",\"style\":" + std::to_string(dlss.style) +
        ",\"localToneStrength\":" + std::to_string(dlss.local_tone_strength) +
        ",\"localStructureStrength\":" + std::to_string(dlss.local_structure_strength) +
        ",\"skinStructureStrength\":" + std::to_string(dlss.skin_structure_strength) +
        ",\"useAutoMask\":" + std::to_string(dlss.use_auto_mask) +
        ",\"uiCorrection\":" + std::to_string(dlss.ui_correction) +
        ",\"useMotion\":" + std::to_string(dlss.use_motion) + '}';
    number("motionSource", Read(shared.motion_source));
    number("motionResult", static_cast<DWORD>(Read(shared.motion_result)));
    number("motionResets", Read(shared.motion_resets));
    number("motionEvaluations",Read(shared.motion_evaluations)); number("motionCacheHits",Read(shared.motion_cache_hits));
    number("motionWidth",Read(shared.motion_width)); number("motionHeight",Read(shared.motion_height));
    boolean("motionAfterVsr",Read(shared.motion_after_vsr)!=0);
    boolean("gpuInputActive",Read(shared.gpu_input_active)!=0);
    number("gpuInputResult",static_cast<DWORD>(Read(shared.gpu_input_result)));
    number("gpuInputDeltaUs",Read(shared.gpu_input_delta_us));
    number("gpuInputFrames",Read(shared.gpu_input_frames)); number("gpuInputFailures",Read(shared.gpu_input_failures));
    number("nrMaxHeight",Read(shared.nr_max_height)); number("nrReuseLevel",Read(shared.nr_reuse_level));
    number("nrWidth",Read(shared.nr_width)); number("nrHeight",Read(shared.nr_height));
    number("nrInferred",Read(shared.nr_inferred)); number("nrReused",Read(shared.nr_reused));
    boolean("xessFgRuntimePresent", HgXessFgRuntimePresent());
    boolean("nvfgRuntimePresent", HgNvFgRuntimePresent());
    number("fgBackend", Read(shared.fg_backend));
    number("nvfgMultiplier", Read(shared.nvfg_multiplier));number("nvfgQuality", Read(shared.nvfg_quality));
    number("nvfgSceneDetection", Read(shared.nvfg_scene_detection));
    boolean("nvfgLoaded", Read(shared.nvfg_loaded)!=0);boolean("nvfgInitialized", Read(shared.nvfg_initialized)!=0);
    number("nvfgResult", Read(shared.nvfg_result));number("nvfgCudaResult", Read(shared.nvfg_cuda_result));
    number("nvfgStage", Read(shared.nvfg_stage));number("nvfgPresentResult", static_cast<DWORD>(Read(shared.nvfg_present_result)));
    number("nvfgPairUs", Read(shared.nvfg_pair_us));number("nvfgSubmissions", Read(shared.nvfg_submissions));
    number("nvfgGenerated", Read(shared.nvfg_generated));number("nvfgFrames", Read(shared.nvfg_frames));
    number("nvfgFailures", Read(shared.nvfg_failures));number("nvfgDropped", Read(shared.nvfg_dropped));
    number("nvfgRebuilds",Read(shared.nvfg_rebuilds));number("nvfgRateChanges",Read(shared.nvfg_rate_changes));
    number("nvfgTimelineResets",Read(shared.nvfg_timeline_resets));number("nvfgReadyEpoch",Read(shared.nvfg_ready_epoch));
    number("historyEpoch",Read(shared.history_epoch));
    number("videoDelayUs",Read(shared.video_delay_us));number("videoLatencyEpoch",Read(shared.video_latency_epoch));
    number("videoLatencySource",Read(shared.video_latency_source));
    number("nvfgReplacedInputs",Read(shared.nvfg_replaced_inputs));number("nvfgReplacedPackets",Read(shared.nvfg_replaced_packets));
    boolean("xessFgEnabled", Read(shared.xess_fg_enabled) != 0);
    number("xessFgMultiplier",Read(shared.xess_fg_multiplier)); number("xessFgMaxMultiplier",Read(shared.xess_fg_max_multiplier));
    number("xessFgEffectiveMultiplier",Read(shared.xess_fg_effective_multiplier)); number("xessMfgCompat",Read(shared.xess_mfg_compat));
    boolean("xessFgLoaded", Read(shared.xess_fg_loaded) != 0);
    boolean("xessFgInitialized", Read(shared.xess_fg_initialized) != 0);
    number("xessFgResult", Read(shared.xess_fg_result));
    number("xessFgStage", Read(shared.xess_fg_stage));
    number("xessFgPresentResult", static_cast<DWORD>(Read(shared.xess_fg_present_result)));
    number("xessFgLastCount", Read(shared.xess_fg_last_count));
    number("xessFgSubmissions", Read(shared.xess_fg_submissions));
    number("xessFgFrames", Read(shared.xess_fg_frames));
    number("xessFgFailures", Read(shared.xess_fg_failures));
    boolean("hdrEnabled", Read(shared.hdr_enabled) != 0);
    boolean("hdrSdkLoaded", Read(shared.hdr_sdk_loaded) != 0);
    boolean("hdrSdkInitialized", Read(shared.hdr_sdk_initialized) != 0);
    number("hdrSdkResult", static_cast<DWORD>(Read(shared.hdr_sdk_result)));
    number("hdrApiCalls", Read(shared.hdr_api_calls));
    number("hdrApiAccepted", Read(shared.hdr_api_accepted));
    number("hdrApiFailed", Read(shared.hdr_api_failed));
    number("hdrFrames", Read(shared.hdr_frames));
    const HWND parent = reinterpret_cast<HWND>(static_cast<INT_PTR>(Read(shared.webview_parent_window)));
    const double white_nits = HgHdrSdrWhiteNits(parent);
    if (white_nits > 0) {
        property("hdrSdrWhiteNits");
        json += std::to_string(white_nits);
    }
    const auto hdr = HgHdrReadParameters(shared);
    property("hdrParameters");
    json += "{\"contrast\":" + std::to_string(hdr.contrast) + ",\"saturation\":" +
        std::to_string(hdr.saturation) + ",\"middleGray\":" + std::to_string(hdr.middle_gray) +
        ",\"peakNits\":" + std::to_string(hdr.peak_nits) + '}';
    const auto parameters = HgVsrReadParameters(shared);
    property("sdkParameters");
    json += "{\"qualityLevel\":" + std::to_string(parameters.quality_level) + ",\"modelStrength\":";
    std::array<char, 32> strength{};
    const auto formatted = std::to_chars(strength.data(), strength.data() + strength.size(), parameters.model_strength);
    json.append(strength.data(), formatted.ptr);
    json += '}';
#else
    boolean("injected", Read(shared.initialized_gpus) > 0);
    number("initializedGpus", Read(shared.initialized_gpus));
    number("hookTables", Read(shared.hook_tables));
    number("hookError", Read(shared.hook_error));
    number("injectionFailures", Read(shared.injection_failures));
    number("lastWin32Error", Read(shared.last_win32_error));
    number("blits", Read(shared.blits));
#endif
    boolean("enabled", Read(shared.enabled) != 0);
    boolean("nvidiaFound", Read(shared.nvidia_found) != 0);
    boolean("fallbackDisabled", Read(shared.fallback_disabled) != 0);
    number("apiCalls", Read(shared.api_calls));
    number("apiAccepted", Read(shared.api_accepted));
    number("apiFailed", Read(shared.api_failed));
    number("fallbacks", Read(shared.fallbacks));
    number("lastExtensionHr", Read(shared.last_extension_hr));
    number("lastBlitHr", Read(shared.last_blit_hr));
    number("lastBltTick", Read(shared.last_tick));
    property("adapter"); json += JsonString(Utf8(shared.adapter_name));
    json += '}';
    return json;
}

int SocketReady(SOCKET socket, DWORD ms, bool writing = false) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(socket, &set);
    timeval interval{static_cast<long>(ms / 1000), static_cast<long>((ms % 1000) * 1000)};
    return select(0, writing ? nullptr : &set, writing ? &set : nullptr, nullptr, &interval);
}

bool SendBefore(SOCKET socket, const char* bytes, std::size_t size, ULONGLONG deadline) {
    while (size) {
        const auto now = GetTickCount64();
        if (now >= deadline || SocketReady(socket, static_cast<DWORD>(deadline - now), true) != 1) return false;
        const int n = send(socket, bytes, static_cast<int>(size), 0);
        if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) continue;
        if (n <= 0) return false;
        bytes += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

void RespondBytes(SOCKET socket, std::string_view code, std::string_view content_type,
        const void* body, std::size_t length, bool cors) {
    std::string header("HTTP/1.1 ");
    header += code;
    header += "\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n";
    if (cors) {
        header += "Access-Control-Allow-Origin: http://wails.localhost\r\n"
            "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
            "Access-Control-Allow-Headers: X-Hg-Vsr-Key, Content-Type\r\n"
            "Access-Control-Allow-Private-Network: true\r\n"
            "Access-Control-Max-Age: 300\r\n"
            "Vary: Origin, Access-Control-Request-Method, Access-Control-Request-Headers\r\n";
    }
    if (code != "204 No Content") {
        header += "Content-Type: "; header += content_type;
        header += "\r\nContent-Length: "; header += std::to_string(length); header += "\r\n";
    }
    header += "\r\n";
    const auto deadline = GetTickCount64() + kHttpTimeout;
    if (SendBefore(socket, header.data(), header.size(), deadline))
        SendBefore(socket, static_cast<const char*>(body), length, deadline);
}

void Respond(SOCKET socket, std::string_view code, std::string_view body = {}, bool cors = false) {
    RespondBytes(socket, code, "application/json; charset=utf-8", body.data(), body.size(), cors);
}

void RespondError(SOCKET socket, std::string_view status, std::string_view code, bool cors = true) {
    Respond(socket, status, "{\"error\":" + JsonString(code) + "}", cors);
}

constexpr int kReceiveTimeout = -2;
int ReceiveBefore(SOCKET socket, char* target, std::size_t bytes, ULONGLONG deadline) {
    for (;;) {
        const auto now = GetTickCount64();
        if (now >= deadline) return kReceiveTimeout;
        const int ready = SocketReady(socket, static_cast<DWORD>(deadline - now));
        if (ready != 1) return ready == 0 ? kReceiveTimeout : SOCKET_ERROR;
        const int n = recv(socket, target, static_cast<int>(bytes), 0);
        if (n != SOCKET_ERROR || WSAGetLastError() != WSAEWOULDBLOCK) return n;
    }
}

enum class BodyRead { complete, timeout, incomplete };

struct RequestBody {
    SOCKET socket;
    const char* buffered;
    std::size_t available;
    ULONGLONG deadline;

    BodyRead ReadBytes(void* destination, std::size_t bytes) {
        auto* target = static_cast<char*>(destination);
        const auto copied = std::min(bytes, available);
        if (copied) {
            std::memcpy(target, buffered, copied);
            buffered += copied;
            available -= copied;
            target += copied;
            bytes -= copied;
        }
        while (bytes) {
            const int n = ReceiveBefore(socket, target, bytes, deadline);
            if (n == kReceiveTimeout) return BodyRead::timeout;
            if (n <= 0) return BodyRead::incomplete;
            target += n;
            bytes -= static_cast<std::size_t>(n);
        }
        return BodyRead::complete;
    }
};

bool RequireBody(SOCKET socket, BodyRead result) {
    if (result == BodyRead::complete) return true;
    if (result == BodyRead::timeout) RespondError(socket, "408 Request Timeout", "body_timeout");
    else RespondError(socket, "400 Bad Request", "incomplete_body");
    return false;
}

#ifdef HG_VSR_STATIC_PROXY
bool ValidFrameDimension(std::uint32_t input, std::uint32_t output) {
    return input && output >= input && output <= kHgVsrFrameMaxDimension && output <= 4 * input;
}

void ServeFrame(SOCKET socket, HgVsrShared& shared, RequestBody& body, std::size_t length) {
    if (length > kMaxFrameRequest) return RespondError(socket, "413 Content Too Large", "frame_too_large");
    if (length < sizeof(HgVsrFrameRequest)) return RespondError(socket, "400 Bad Request", "frame_header_missing");
    std::array<unsigned char, sizeof(HgVsrFrameRequest)> header{};
    if (!RequireBody(socket, body.ReadBytes(header.data(), header.size()))) return;
    HgVsrFrameRequest request{};
    std::memcpy(&request, header.data(), sizeof(request));
    if (request.magic != kHgVsrFrameMagic || request.version != kHgVsrFrameVersion ||
            !HgVsrValidEffects(request.effects) || !HgVideoValidOrder(request.pipeline_order) ||
            !ValidFrameDimension(request.input_width, request.output_width) ||
            !ValidFrameDimension(request.input_height, request.output_height))
        return RespondError(socket, "400 Bad Request", "invalid_frame_header");
    const auto input_size = std::size_t{request.input_width} * request.input_height * 4;
    if (length != header.size() + input_size)
        return RespondError(socket, "400 Bad Request", "invalid_frame_length");

    HRESULT hr = E_UNEXPECTED;
    std::vector<unsigned char> output;
    try {
        auto pixels = std::make_unique_for_overwrite<unsigned char[]>(input_size);
        if (!RequireBody(socket, body.ReadBytes(pixels.get(), input_size))) return;
        if (!HgVideoEnabled(shared)) return RespondError(socket, "409 Conflict", "video_effects_disabled");
        hr = HgVsrCpuFrame(request, pixels.get(), input_size, output, &shared);
        const auto output_size = sizeof(HgVsrFrameResponse) +
            std::size_t{request.output_width} * request.output_height * 4;
        if (SUCCEEDED(hr) && output.size() != output_size) hr = E_UNEXPECTED;
    } catch (const std::bad_alloc&) {
        hr = E_OUTOFMEMORY;
    } catch (...) {
        hr = E_UNEXPECTED;
    }
    InterlockedExchange(&shared.last_blit_hr, hr);
    if (FAILED(hr)) {
        InterlockedIncrement64(&shared.fallbacks);
        Respond(socket, "503 Service Unavailable", "{\"error\":\"frame_processing_failed\",\"hresult\":" +
            std::to_string(hr) + ",\"sdkResult\":" + std::to_string(static_cast<DWORD>(Read(shared.sdk_result))) + "}", true);
        return;
    }
    RespondBytes(socket, "200 OK", kFrameType, output.data(), output.size(), true);
}
#endif

std::string_view Trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t");
    return first == std::string_view::npos ? std::string_view{} :
        value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

bool HeaderName(std::string_view input, std::string_view name) {
    if (input.size() != name.size()) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const auto ch = input[i];
        if ((ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch) != name[i]) return false;
    }
    return true;
}

void ServeRequest(SOCKET socket, HgVsrShared& shared) {
    u_long nonblocking = 1;
    if (ioctlsocket(socket, FIONBIO, &nonblocking) == SOCKET_ERROR) return;
    const auto deadline = GetTickCount64() + kHttpTimeout;
    std::array<char, kHttpLimit> raw{};
    constexpr std::array<char, 4> header_end{'\r', '\n', '\r', '\n'};
    std::size_t used = 0, headers_size = 0;
    for (;;) {
        if (used == raw.size()) return RespondError(socket, "431 Request Header Fields Too Large", "headers_too_large", false);
        const int n = ReceiveBefore(socket, raw.data() + used, raw.size() - used, deadline);
        if (n <= 0) return;
        used += static_cast<std::size_t>(n);
        const auto end = std::search(raw.data(), raw.data() + used, header_end.begin(), header_end.end());
        if (end == raw.data() + used) continue;
        headers_size = static_cast<std::size_t>(end - raw.data());
        break;
    }
    const std::string_view headers(raw.data(), headers_size);
    const auto break_at = headers.find("\r\n");
    const auto request = headers.substr(0, break_at);
    const auto space = request.find(' '), second = request.rfind(' ');
    if (break_at == std::string_view::npos || space == second || request.substr(second + 1) != "HTTP/1.1")
        return RespondError(socket, "400 Bad Request", "invalid_request_line", false);
    const auto method = request.substr(0, space);
    const auto path = request.substr(space + 1, second - space - 1);
    std::string_view host, origin, token, preflight, content_type;
    std::size_t length = 0;
    unsigned fields = 0;
    std::size_t cursor = break_at + 2;
    while (cursor < headers.size()) {
        const auto next = headers.find("\r\n", cursor);
        const auto line = headers.substr(cursor, next == std::string_view::npos ? next : next - cursor);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0 || line.find('\0') != std::string_view::npos ||
            line.front() == ' ' || line.front() == '\t')
            return RespondError(socket, "400 Bad Request", "invalid_header", false);
        const auto name = line.substr(0, colon), value = Trim(line.substr(colon + 1));
        unsigned field = 0;
        if (HeaderName(name, "host")) { field = 1; host = value; }
        else if (HeaderName(name, "origin")) { field = 2; origin = value; }
        else if (HeaderName(name, "x-hg-vsr-key")) { field = 4; token = value; }
        else if (HeaderName(name, "access-control-request-method")) { field = 8; preflight = value; }
        else if (HeaderName(name, "content-length")) {
            field = 16;
            if (value.empty()) return RespondError(socket, "400 Bad Request", "invalid_content_length", false);
            const auto parse = std::from_chars(value.data(), value.data() + value.size(), length);
            if (parse.ec != std::errc{} || parse.ptr != value.data() + value.size())
                return RespondError(socket, "400 Bad Request", "invalid_content_length", false);
        } else if (HeaderName(name, "content-type")) { field = 32; content_type = value; }
        else if (HeaderName(name, "transfer-encoding"))
            return RespondError(socket, "400 Bad Request", "transfer_encoding_not_supported", false);
        if (field & fields) return RespondError(socket, "400 Bad Request", "duplicate_header", false);
        fields |= field;
        if (next == std::string_view::npos) break;
        cursor = next + 2;
    }
    if (host != "127.0.0.1:" + std::to_string(HG_VSR_PORT) || origin != kOrigin)
        return RespondError(socket, "403 Forbidden", "unexpected_origin_or_host", false);
    const bool is_frame =
#ifdef HG_VSR_STATIC_PROXY
        path == "/frame";
#else
        false;
#endif
    if (path != "/state" && path != "/status" && !is_frame)
        return RespondError(socket, "404 Not Found", "unknown_route");
    const auto body_at = headers_size + header_end.size();
    const auto buffered = used - body_at;
    if (buffered > length) return RespondError(socket, "400 Bad Request", "unexpected_body_bytes");
    if (method == "OPTIONS") {
        if (length || preflight != (path == "/status" ? "GET" : "POST"))
            return RespondError(socket, "400 Bad Request", "invalid_preflight");
        return Respond(socket, "204 No Content", {}, true);
    }
    if (token != kToken || !Read(shared.owner_alive)) return RespondError(socket, "403 Forbidden", "forbidden");
    if (method == "GET" && path == "/status" && length == 0) return Respond(socket, "200 OK", Status(shared), true);
    if (method != "POST" || path == "/status") return RespondError(socket, "405 Method Not Allowed", "invalid_method");
    RequestBody body{socket, raw.data() + body_at, buffered, deadline};
#ifdef HG_VSR_STATIC_PROXY
    if (is_frame) {
        if (!HeaderName(content_type, kFrameType))
            return RespondError(socket, "415 Unsupported Media Type", "expected_octet_stream");
        return ServeFrame(socket, shared, body, length);
    }
#endif
    std::array<char, 1024> text{};
    if (!length || length > text.size()) return RespondError(socket, "400 Bad Request", "invalid_state_length");
    if (!RequireBody(socket, body.ReadBytes(text.data(), length))) return;
    const std::string_view value(text.data(), length);
    HgVideoPipelineSettings settings{{Read(shared.enabled) != 0, Read(shared.hdr_enabled) != 0,
        HgVsrReadParameters(shared), HgHdrReadParameters(shared)}, Read(shared.dlss_enabled) != 0,
        HgDlssReadParameters(shared), static_cast<std::uint32_t>(Read(shared.pipeline_order)),
        static_cast<std::uint32_t>(Read(shared.motion_source)), static_cast<std::uint32_t>(Read(shared.xess_fg_enabled)),
        static_cast<std::uint32_t>(Read(shared.fg_backend)),static_cast<std::uint32_t>(Read(shared.nvfg_multiplier)),
        static_cast<std::uint32_t>(Read(shared.nvfg_quality)),static_cast<std::uint32_t>(Read(shared.nvfg_scene_detection)),
        static_cast<std::uint32_t>(Read(shared.xess_fg_multiplier)),static_cast<std::uint32_t>(Read(shared.nr_max_height)),
        static_cast<std::uint32_t>(Read(shared.nr_reuse_level))};
    if (!HgVideoParsePipelineSettings(value, settings))
        return RespondError(socket, "400 Bad Request", "invalid_state");
    if (Read(shared.owner_alive)) {
        HgVsrWriteParameters(shared, settings.video.vsr);
        HgHdrWriteParameters(shared, settings.video.hdr);
        HgDlssWriteParameters(shared, settings.dlss);
        InterlockedExchange(&shared.dlss_enabled, settings.dlss_enabled ? 1 : 0);
        InterlockedExchange(&shared.pipeline_order, static_cast<LONG>(settings.order));
        InterlockedExchange(&shared.motion_source, static_cast<LONG>(settings.motion_source));
        InterlockedExchange(&shared.xess_fg_enabled, static_cast<LONG>(settings.xess_fg_enabled));
        InterlockedExchange(&shared.fg_backend,static_cast<LONG>(settings.fg_backend));
        InterlockedExchange(&shared.nvfg_multiplier,static_cast<LONG>(settings.nvfg_multiplier));
        InterlockedExchange(&shared.nvfg_quality,static_cast<LONG>(settings.nvfg_quality));
        InterlockedExchange(&shared.nvfg_scene_detection,static_cast<LONG>(settings.nvfg_scene_detection));
        InterlockedExchange(&shared.xess_fg_multiplier,static_cast<LONG>(settings.xess_fg_multiplier));
        InterlockedExchange(&shared.nr_max_height,static_cast<LONG>(settings.nr_max_height));
        InterlockedExchange(&shared.nr_reuse_level,static_cast<LONG>(settings.nr_reuse_level));
        InterlockedIncrement(&shared.history_epoch);
        InterlockedExchange(&shared.fallback_disabled, 0);
        InterlockedExchange(&shared.enabled, settings.video.vsr_enabled ? 1 : 0);
        InterlockedExchange(&shared.hdr_enabled, settings.video.hdr_enabled ? 1 : 0);
    }
    Respond(socket, "200 OK", Status(shared), true);
}

int BindBridge(SOCKET socket) {
    const BOOL exclusive = TRUE;
    if (setsockopt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == SOCKET_ERROR)
        return WSAGetLastError();
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(HG_VSR_PORT));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR || listen(socket, 8) == SOCKET_ERROR)
        return WSAGetLastError();
    return 0;
}

void Serve(std::stop_token stop, SOCKET listener, HgVsrShared& shared) {
    while (!stop.stop_requested() && Read(shared.owner_alive)) {
        if (SocketReady(listener, 120) != 1) continue;
        Socket client(accept(listener, nullptr, nullptr));
        if (client) ServeRequest(client.value, shared);
    }
}

#ifndef HG_VSR_STATIC_PROXY
struct ProcessEntry { DWORD parent; std::wstring image; };
using ProcessTree = std::unordered_map<DWORD, ProcessEntry>;

ProcessTree SnapshotProcesses() {
    ProcessTree result;
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot) return result;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot.value, &entry)) return result;
    do { result.try_emplace(entry.th32ProcessID, ProcessEntry{entry.th32ParentProcessID, entry.szExeFile}); }
    while (Process32NextW(snapshot.value, &entry));
    return result;
}

bool OwnedWebView(const ProcessTree& tree, DWORD pid, DWORD root) {
    const auto gpu = tree.find(pid);
    if (gpu == tree.end()) return false;
    // GPU children are launched by a WebView2 browser descended from this invocation.
    DWORD parent = gpu->second.parent;
    const auto browser = tree.find(parent);
    if (browser == tree.end() || !EqualPath(browser->second.image, kWebView)) return false;
    for (std::size_t i = 0; i < tree.size() && parent; ++i) {
        if (parent == root) return true;
        const auto next = tree.find(parent);
        if (next == tree.end() || parent == next->second.parent) break;
        parent = next->second.parent;
    }
    return false;
}

ULONGLONG CreationTime(HANDLE process) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
    return (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

bool HasGpuIdentity(HANDLE process, ULONGLONG root_created) {
    if (WaitForSingleObject(process, 0) != WAIT_TIMEOUT || CreationTime(process) < root_created) return false;
    std::wstring path(32768, L'\0');
    DWORD chars = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process, 0, path.data(), &chars)) return false;
    path.resize(chars);
    if (!EqualPath(FileName(path), kWebView)) return false;
    using Query = NTSTATUS (NTAPI*)(HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
    const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    if (!query) return false;
    // ProcessCommandLineInformation (class 60) returns a UNICODE_STRING pointing into the output buffer.
    std::vector<std::max_align_t> buffer((65536 + sizeof(UNICODE_STRING) + sizeof(std::max_align_t) - 1) /
        sizeof(std::max_align_t));
    const auto bytes = static_cast<ULONG>(buffer.size() * sizeof(std::max_align_t));
    ULONG written{};
    if (query(process, static_cast<PROCESSINFOCLASS>(60), buffer.data(), bytes, &written) < 0 ||
        written < sizeof(UNICODE_STRING) || written > bytes) return false;
    UNICODE_STRING line{};
    std::memcpy(&line, buffer.data(), sizeof(line));
    const auto start = reinterpret_cast<std::uintptr_t>(buffer.data());
    const auto text = reinterpret_cast<std::uintptr_t>(line.Buffer);
    if (line.Length == 0 || line.Length % sizeof(wchar_t) || text < start + sizeof(line) ||
        text > start + written || line.Length > start + written - text) return false;
    const std::wstring command(line.Buffer, line.Length / sizeof(wchar_t));
    const auto args = SplitCommandLine(command.c_str());
    const auto has = [&](std::wstring_view required) {
        return std::find(args.begin(), args.end(), required) != args.end();
    };
    constexpr std::wstring_view webview_tag = L"--webview-exe-name=";
    const bool expected_host = std::any_of(args.begin(), args.end(), [&](const std::wstring& arg) {
        return arg.starts_with(webview_tag) && EqualPath(std::wstring_view(arg).substr(webview_tag.size()), kPlayer);
    });
    return has(L"--type=gpu-process") && expected_host;
}

struct Module { std::uintptr_t base{}; DWORD size{}; };

Module FindModule(DWORD pid, std::wstring_view path) {
    for (unsigned tries = 0; tries < 5; ++tries) {
        Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid));
        if (!snapshot) {
            if (GetLastError() == ERROR_BAD_LENGTH) continue;
            return {};
        }
        MODULEENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        if (!Module32FirstW(snapshot.value, &entry)) return {};
        do {
            if (EqualPath(entry.szExePath, path))
                return {reinterpret_cast<std::uintptr_t>(entry.modBaseAddr), entry.modBaseSize};
        } while (Module32NextW(snapshot.value, &entry));
        SetLastError(ERROR_MOD_NOT_FOUND);
        return {};
    }
    return {};
}

struct RemoteMemory {
    HANDLE process;
    void* ptr;
    RemoteMemory(HANDLE target, SIZE_T size) : process(target), ptr(VirtualAllocEx(target, nullptr, size,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {}
    ~RemoteMemory() { if (ptr) VirtualFreeEx(process, ptr, 0, MEM_RELEASE); }
    RemoteMemory(const RemoteMemory&) = delete;
    RemoteMemory& operator=(const RemoteMemory&) = delete;
    void let_remote_finish() { ptr = nullptr; }
    bool write(const void* data, SIZE_T size) const {
        SIZE_T written = 0;
        return WriteProcessMemory(process, ptr, data, size, &written) && written == size;
    }
};

DWORD WaitForRemote(HANDLE thread, HANDLE player, RemoteMemory& memory) {
    const HANDLE wait[]{thread, player};
    const DWORD result = WaitForMultipleObjects(_countof(wait), wait, FALSE, kCallTimeout);
    if (result == WAIT_OBJECT_0) return ERROR_SUCCESS;
    const DWORD err = result == WAIT_OBJECT_0 + 1 ? ERROR_PROCESS_ABORTED :
        result == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
    // Memory may still be read by an in-flight call; the process will free it on exit.
    memory.let_remote_finish();
    return err;
}

DWORD InjectGpu(DWORD pid, ULONGLONG created, HANDLE player, HANDLE mapping,
        const std::wstring& dll, std::uintptr_t initialize_offset) {
    constexpr DWORD access = PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
        PROCESS_VM_WRITE | PROCESS_VM_READ | PROCESS_DUP_HANDLE | SYNCHRONIZE;
    Handle process(OpenProcess(access, FALSE, pid));
    if (!process) return GetLastError();
    if (WaitForSingleObject(process.value, 0) != WAIT_TIMEOUT || CreationTime(process.value) != created ||
        WaitForSingleObject(player, 0) != WAIT_TIMEOUT) return ERROR_PROCESS_ABORTED;
    USHORT guest{}, native{};
    if (!IsWow64Process2(process.value, &guest, &native)) return GetLastError();
    if ((guest ? guest : native) != IMAGE_FILE_MACHINE_AMD64) return ERROR_BAD_EXE_FORMAT;

    const auto local_load = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    MEMORY_BASIC_INFORMATION local_region{};
    if (!local_load || !VirtualQuery(reinterpret_cast<const void*>(local_load), &local_region, sizeof(local_region)))
        return ERROR_PROC_NOT_FOUND;
    // Resolve the actual implementation (often forwarded to KernelBase) at the
    // target process's module base; never cast the local address into the target.
    const auto load_offset = reinterpret_cast<std::uintptr_t>(local_load) -
        reinterpret_cast<std::uintptr_t>(local_region.AllocationBase);
    const auto load_module = FindModule(pid, ModulePath(static_cast<HMODULE>(local_region.AllocationBase)));
    if (!load_module.base || load_offset >= load_module.size) return ERROR_PROC_NOT_FOUND;
    {
        const std::size_t size = (dll.size() + 1) * sizeof(wchar_t);
        RemoteMemory path(process.value, size);
        if (!path.ptr || !path.write(dll.c_str(), size)) return GetLastError();
        Handle thread(CreateRemoteThread(process.value, nullptr, 0,
            reinterpret_cast<LPTHREAD_START_ROUTINE>(load_module.base + load_offset), path.ptr, 0, nullptr));
        if (!thread) return GetLastError();
        if (const DWORD status = WaitForRemote(thread.value, player, path)) return status;
    }
    // A remote thread's DWORD result cannot carry an x64 HMODULE. Locate the
    // exact file in the target's module snapshot after the load completes.
    const auto remote = FindModule(pid, dll);
    if (!remote.base || initialize_offset >= remote.size) return ERROR_MOD_NOT_FOUND;
    RemoteMemory args_memory(process.value, sizeof(HgVsrInitArgs));
    if (!args_memory.ptr) return GetLastError();
    HANDLE remote_mapping{};
    if (!DuplicateHandle(GetCurrentProcess(), mapping, process.value, &remote_mapping,
        FILE_MAP_READ | FILE_MAP_WRITE, FALSE, 0)) return GetLastError();
    const HgVsrInitArgs args{kHgVsrMagic, kHgVsrProtocol, remote_mapping};
    const auto close_unclaimed = [&]() {
        DuplicateHandle(process.value, remote_mapping, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    };
    if (!args_memory.write(&args, sizeof(args))) {
        const DWORD error = GetLastError(); close_unclaimed(); return error;
    }
    Handle initialize(CreateRemoteThread(process.value, nullptr, 0,
        reinterpret_cast<LPTHREAD_START_ROUTINE>(remote.base + initialize_offset), args_memory.ptr, 0, nullptr));
    if (!initialize) {
        const DWORD error = GetLastError(); close_unclaimed(); return error;
    }
    // The exported initializer now owns remote_mapping, even on failure.
    if (const DWORD status = WaitForRemote(initialize.value, player, args_memory)) return status;
    DWORD code{};
    return GetExitCodeThread(initialize.value, &code) ? code : GetLastError();
}

void MonitorPlayer(HANDLE player, DWORD root, HANDLE mapping, HgVsrShared& shared,
        const std::wstring& dll, std::uintptr_t initialize_offset) {
    std::unordered_map<DWORD, ULONGLONG> attempted;
    const auto root_created = CreationTime(player);
    do {
        if (!root_created || !Read(shared.nvidia_found)) continue;
        const auto tree = SnapshotProcesses();
        for (auto it = attempted.begin(); it != attempted.end();) {
            if (!tree.contains(it->first)) it = attempted.erase(it);
            else ++it;
        }
        for (const auto& [pid, info] : tree) {
            if (!EqualPath(info.image, kWebView) || !OwnedWebView(tree, pid, root)) continue;
            Handle candidate(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
            if (!candidate) continue;
            const auto created = CreationTime(candidate.value);
            if (!created) continue;
            const auto found = attempted.find(pid);
            if (found != attempted.end() && found->second == created) continue;
            if (!HasGpuIdentity(candidate.value, root_created)) continue;
            attempted[pid] = created;
            const auto code = InjectGpu(pid, created, player, mapping, dll, initialize_offset);
            if (code != ERROR_SUCCESS && code != ERROR_PROCESS_ABORTED) {
                InterlockedIncrement(&shared.injection_failures);
                InterlockedExchange(&shared.last_win32_error, static_cast<LONG>(code));
            }
        }
    } while (Read(shared.owner_alive) && WaitForSingleObject(player, 300) == WAIT_TIMEOUT);
}

int Fail(std::wstring_view message, DWORD code = 0) {
    std::wstring description(message);
    if (code) description += L"\n\n错误代码：" + std::to_wstring(code);
    MessageBoxW(nullptr, description.c_str(), L"红果 RTX VSR", MB_OK | MB_ICONERROR);
    return 1;
}
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    const std::wstring own = ModulePath();
    if (own.empty()) return Fail(L"无法定位 VSR 启动器目录。");
    const std::wstring directory = own.substr(0, own.find_last_of(L"\\/") + 1);
    const std::wstring player_path = directory + std::wstring(kPlayer), hook_path = directory + std::wstring(kHook);
    HMODULE hook = LoadLibraryExW(hook_path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!hook) return Fail(L"找不到或无法读取同目录的 hongguo-vsr-hook.dll。", GetLastError());
    const auto entry = GetProcAddress(hook, "HgVsrInitialize");
    const auto offset = entry ? reinterpret_cast<std::uintptr_t>(entry) - reinterpret_cast<std::uintptr_t>(hook) : 0;
    FreeLibrary(hook);
    if (!offset) return Fail(L"同目录的 VSR DLL 与启动器不匹配。");

    Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(HgVsrShared)), nullptr));
    if (!mapping) return Fail(L"无法创建 VSR 状态映射。", GetLastError());
    SharedView shared{static_cast<HgVsrShared*>(MapViewOfFile(mapping.value,
        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(HgVsrShared)))};
    if (!shared.value) return Fail(L"无法访问 VSR 状态映射。", GetLastError());
    shared.value->magic = kHgVsrMagic;
    shared.value->version = kHgVsrProtocol;
    const auto adapter = SelectAdapter(*shared.value);
    std::wstring environment = PlayerEnvironment(adapter);
    if (environment.empty()) return Fail(L"无法为播放器准备 WebView2 参数。", GetLastError());

    Winsock winsock;
    if (winsock.result != 0) return Fail(L"无法初始化 VSR 本地连接。", static_cast<DWORD>(winsock.result));
    Socket bridge(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!bridge) return Fail(L"无法创建 VSR 本地连接。", static_cast<DWORD>(WSAGetLastError()));
    if (const int error = BindBridge(bridge.value))
        return Fail(L"VSR 本地端口 " + std::to_wstring(HG_VSR_PORT) + L" 无法绑定，请先关闭其他 VSR 启动器。", static_cast<DWORD>(error));

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info{};
    std::wstring command = Quote(player_path);
    InterlockedExchange(&shared.value->owner_alive, 1);
    std::jthread server([&](std::stop_token stop) { Serve(stop, bridge.value, *shared.value); });
    if (!CreateProcessW(player_path.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT,
        environment.data(), directory.c_str(), &startup, &info)) {
        const DWORD err = GetLastError();
        InterlockedExchange(&shared.value->owner_alive, 0);
        server.request_stop(); server.join();
        return Fail(L"无法启动同目录的 hongguo-player.exe。", err);
    }
    Handle player(info.hProcess);
    CloseHandle(info.hThread);
    const auto started = GetTickCount64();
    MonitorPlayer(player.value, info.dwProcessId, mapping.value, *shared.value, hook_path, offset);
    const auto elapsed = GetTickCount64() - started;
    InterlockedExchange(&shared.value->owner_alive, 0);
    server.request_stop(); server.join();
    InterlockedExchange(&shared.value->enabled, 0);
    DWORD exit_code = 0;
    GetExitCodeProcess(player.value, &exit_code);
    if (elapsed < 2500) return Fail(L"播放器启动后立即退出。请先关闭已运行的红果客户端，再从本启动器打开。", exit_code);
    return static_cast<int>(exit_code);
}

#else // HG_VSR_STATIC_PROXY

struct StaticBridge {
    HgVsrShared shared{};
    Winsock winsock;
    Socket listener{INVALID_SOCKET};
};

LONG g_bootstrap_state{}; // 0: idle/failed; 1: initializing; 2: ready

unsigned __stdcall ServeStatic(void* data) noexcept {
    auto& bridge = *static_cast<StaticBridge*>(data);
    try {
        Serve(std::stop_token{}, bridge.listener.value, bridge.shared);
        return ERROR_SUCCESS;
    } catch (...) {
        InterlockedExchange(&bridge.shared.owner_alive, 0);
        OutputDebugStringW(L"Hongguo RTX: local SDK bridge stopped unexpectedly.\n");
        return ERROR_UNHANDLED_EXCEPTION;
    }
}

DWORD BeginStaticBridge() {
    auto bridge = std::make_unique<StaticBridge>();
    if (bridge->winsock.result) return static_cast<DWORD>(bridge->winsock.result);
    bridge->listener.value = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr,
        0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (!bridge->listener) return static_cast<DWORD>(WSAGetLastError());
    if (const int err = BindBridge(bridge->listener.value)) return static_cast<DWORD>(err);

    auto& shared = bridge->shared;
    shared.magic = kHgVsrMagic;
    shared.version = kHgVsrProtocol;
    InterlockedExchange(&shared.host_pid, static_cast<LONG>(GetCurrentProcessId()));
    InterlockedExchange(&shared.dlss_runtime_present, HgDlssRuntimePresent() ? 1 : 0);
    SelectAdapter(shared);
    InterlockedExchange(&shared.owner_alive, 1);
#ifndef HG_VSR_HOST_PROBE
    const DWORD attach_error = HgInstallWebViewAttach(&shared);
    if (attach_error != ERROR_SUCCESS)
        InterlockedExchange(&shared.shared_bridge_error, HRESULT_FROM_WIN32(attach_error));
#endif

    // Called outside the loader lock. WebView2 flags stay untouched; the server
    // initializes the SDK only when an enabled, authenticated frame arrives.
    Handle server(reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, ServeStatic, bridge.get(), 0, nullptr)));
    if (!server) return ERROR_NOT_ENOUGH_MEMORY;

    // The imported proxy and its bridge stay alive for the executing host.
    (void)bridge.release();
    return ERROR_SUCCESS;
}
} // namespace

extern "C" __declspec(dllexport) DWORD WINAPI HgVsrBootstrap() noexcept {
    const LONG previous = InterlockedCompareExchange(&g_bootstrap_state, 1, 0);
    if (previous) return previous == 2 ? ERROR_SUCCESS : ERROR_BUSY;
    DWORD error = ERROR_NOT_SUPPORTED;
    try {
        HMODULE self{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&HgVsrBootstrap), &self)) {
            error = GetLastError();
        } else {
#ifdef HG_VSR_HOST_PROBE
            // Test-only entry must be linked into the calling executable.
            if (self == GetModuleHandleW(nullptr)) error = BeginStaticBridge();
#else
            const auto host_path = ModulePath();
#ifdef HG_RTX_ADAPTIVE_HOST
            if (HgRtxIsPlayerImage(GetModuleHandleW(nullptr))) {
#else
            if (EqualPath(FileName(host_path), kPlayer)) {
#endif
                const auto expected = host_path.substr(0, host_path.find_last_of(L"\\/") + 1) + std::wstring(kHook);
                if (EqualPath(ModulePath(self), expected)) error = BeginStaticBridge();
            }
#endif
        }
    } catch (const std::bad_alloc&) {
        error = ERROR_NOT_ENOUGH_MEMORY;
    } catch (...) {
        error = ERROR_UNHANDLED_EXCEPTION;
    }
    InterlockedExchange(&g_bootstrap_state, error == ERROR_SUCCESS ? 2 : 0);
    if (error != ERROR_SUCCESS && error != ERROR_NOT_SUPPORTED) {
        wchar_t message[96]{};
        swprintf_s(message, _countof(message), L"Hongguo RTX: bootstrap failed (%lu).\n", error);
        OutputDebugStringW(message);
    }
    return error;
}
#endif // HG_VSR_STATIC_PROXY
