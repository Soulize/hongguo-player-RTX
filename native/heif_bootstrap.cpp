// The selected EXE probes libheif during package initialization. Its native
// decoder registration recovers missing APIs and keeps the built-in fallback.
// Expose only the two version probes, using their first normal call to start
// the SDK bridge outside the loader lock. No decoder is impersonated.
#include <windows.h>
#include <cstdio>
#include <cwchar>
#ifdef HG_RTX_ADAPTIVE_HOST
#include "player_identity.h"
#endif

#ifndef HG_HEIF_HOST_NAME
#include "heif_host_config.h"
#endif

namespace {
volatile LONG g_started{};
HMODULE g_self{};

void StartSdk() noexcept {
    if (InterlockedCompareExchange(&g_started, 1, 0)) return;
    wchar_t host[MAX_PATH]{}, module[MAX_PATH]{};
    const DWORD host_length = GetModuleFileNameW(nullptr, host, MAX_PATH);
    const DWORD module_length = GetModuleFileNameW(g_self, module, MAX_PATH);
    if (!host_length || host_length >= MAX_PATH || !module_length || module_length >= MAX_PATH) return;
    auto* host_file = wcsrchr(host, L'\\');
    auto* module_file = wcsrchr(module, L'\\');
    if (!host_file || !module_file || lstrcmpiW(module_file + 1, L"libheif.dll")) return;
#ifdef HG_RTX_ADAPTIVE_HOST
    if(!HgRtxIsPlayerImage(GetModuleHandleW(nullptr)))return;
#else
    if(lstrcmpiW(host_file + 1, HG_HEIF_HOST_NAME))return;
#endif
    host_file[1] = L'\0';
    module_file[1] = L'\0';
    if (lstrcmpiW(host, module)) return;
    HMODULE pinned{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&StartSdk), &pinned)) return;
    DWORD error = ERROR_FILENAME_EXCED_RANGE;
    wchar_t path[MAX_PATH]{};
    if (!wcscpy_s(path, host) && !wcscat_s(path, L"hongguo-rtx-sdk.dll")) {
        const HMODULE bridge = LoadLibraryExW(path, nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!bridge) error = GetLastError();
        else {
            using Bootstrap = DWORD (WINAPI*)();
            const auto initialize = reinterpret_cast<Bootstrap>(GetProcAddress(bridge, "HgRtxInitialize"));
            error = initialize ? initialize() : ERROR_PROC_NOT_FOUND;
        }
    }
    if (wcscpy_s(path, host) || wcscat_s(path, L"libheif-bootstrap.log")) return;
    const HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    char line[128]{};
    const int length = sprintf_s(line, "pid=%lu entry=libheif-version-probe sdk=hongguo-rtx-sdk.dll bootstrap=%lu\r\n",
        GetCurrentProcessId(), error);
    DWORD written{};
    if (length > 0) WriteFile(file, line, static_cast<DWORD>(length), &written, nullptr);
    CloseHandle(file);
}
} // namespace

extern "C" __declspec(dllexport) int heif_get_version_number_major() noexcept {
    StartSdk();
    return 0;
}

extern "C" __declspec(dllexport) int heif_get_version_number_minor() noexcept { return 0; }

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) g_self = self;
    return TRUE;
}
