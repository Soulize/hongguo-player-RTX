#include <windows.h>
#include "rtx_assets.h"
#ifdef HG_RTX_ADAPTIVE_HOST
#include "player_identity.h"
#endif

extern "C" DWORD WINAPI HgVsrBootstrap() noexcept;

extern "C" __declspec(dllexport) DWORD WINAPI HgRtxInitialize() noexcept {
#ifdef HG_RTX_ADAPTIVE_HOST
    if(!HgRtxIsPlayerImage(GetModuleHandleW(nullptr)))return ERROR_NOT_SUPPORTED;
#endif
    HMODULE self{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&HgRtxInitialize), &self)) return GetLastError();
    const DWORD patched = HgRtxPatchAssets(GetModuleHandleW(nullptr), self);
    return patched == ERROR_SUCCESS ? HgVsrBootstrap() : patched;
}
