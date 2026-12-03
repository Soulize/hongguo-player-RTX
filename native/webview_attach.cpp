#include "webview_attach.h"
#include <ole2.h>
#include <WebView2.h>
#include <wrl.h>
#include <array>
#include <atomic>
#include <cstring>
#include "shared_vsr.h"

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {
using InternalCreate = HRESULT (WINAPI*)(int, int, PCWSTR,
    ICoreWebView2EnvironmentOptions*, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
using PublicCreate = HRESULT (WINAPI*)(PCWSTR, PCWSTR,
    ICoreWebView2EnvironmentOptions*, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
using CreateController = HRESULT (STDMETHODCALLTYPE*)(ICoreWebView2Environment*, HWND,
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler*);
using GetProc = FARPROC (WINAPI*)(HMODULE, LPCSTR);

std::atomic<InternalCreate> g_internal{};
std::atomic<PublicCreate> g_public{};
GetProc g_get_proc = ::GetProcAddress;
HgVsrShared* g_shared{};
struct EnvironmentTable { void** table{}; CreateController original{}; };
std::array<EnvironmentTable, 16> g_tables{};
SRWLOCK g_table_lock = SRWLOCK_INIT;
std::size_t g_table_count{};

HRESULT STDMETHODCALLTYPE AttachController(ICoreWebView2Environment* environment, HWND parent,
        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler* completed) {
    CreateController original{};
    void** table = *reinterpret_cast<void***>(environment);
    AcquireSRWLockShared(&g_table_lock);
    for (std::size_t i = 0; i < g_table_count; ++i)
        if (g_tables[i].table == table) { original = g_tables[i].original; break; }
    ReleaseSRWLockShared(&g_table_lock);
    if (!original) return E_UNEXPECTED;
    if (!completed) return original(environment, parent, completed);
    try {
        auto wrapper = Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [env = ComPtr<ICoreWebView2Environment>(environment), parent,
             downstream = ComPtr<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(completed)]
            (HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
                if (SUCCEEDED(result) && controller) {
                    InterlockedExchange64(&g_shared->webview_parent_window,
                        static_cast<LONG64>(reinterpret_cast<INT_PTR>(parent)));
                    ComPtr<ICoreWebView2> core;
                    if (SUCCEEDED(controller->get_CoreWebView2(&core)) && core)
                        HgVsrBindWebView(env.Get(), core.Get(), controller, g_shared);
                }
                return downstream->Invoke(result, controller);
            });
        if (wrapper) return original(environment, parent, wrapper.Get());
    } catch (...) {
        InterlockedExchange(&g_shared->shared_bridge_error, E_OUTOFMEMORY);
    }
    return original(environment, parent, completed);
}

void AttachEnvironment(ICoreWebView2Environment* environment) noexcept {
    if (!environment) return;
    // The Go loader's installed and redistributable paths both return this
    // base interface. Its CreateCoreWebView2Controller is the first COM method
    // after IUnknown; only its data slot is replaced, never executable bytes.
    void** table = *reinterpret_cast<void***>(environment);
    AcquireSRWLockExclusive(&g_table_lock);
    for (std::size_t i = 0; i < g_table_count; ++i) {
        if (g_tables[i].table == table) { ReleaseSRWLockExclusive(&g_table_lock); return; }
    }
    if (g_table_count == g_tables.size()) {
        InterlockedExchange(&g_shared->shared_bridge_error, E_OUTOFMEMORY);
        ReleaseSRWLockExclusive(&g_table_lock);
        return;
    }
    auto* slot = table + 3;
    DWORD protection{};
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &protection)) {
        InterlockedExchange(&g_shared->shared_bridge_error, HRESULT_FROM_WIN32(GetLastError()));
        ReleaseSRWLockExclusive(&g_table_lock);
        return;
    }
    g_tables[g_table_count++] = {table, reinterpret_cast<CreateController>(*slot)};
    InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(slot),
        reinterpret_cast<PVOID>(&AttachController));
    DWORD ignored{};
    VirtualProtect(slot, sizeof(void*), protection, &ignored);
    ReleaseSRWLockExclusive(&g_table_lock);
}

ComPtr<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> EnvironmentCallback(
        ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler* downstream) {
    if (!downstream) return {};
    return Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
        [callback = ComPtr<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(downstream)]
        (HRESULT result, ICoreWebView2Environment* environment) -> HRESULT {
            if (SUCCEEDED(result) && environment) AttachEnvironment(environment);
            return callback->Invoke(result, environment);
        });
}

HRESULT WINAPI InternalEnvironment(int unknown, int runtime_type, PCWSTR data_folder,
        ICoreWebView2EnvironmentOptions* options,
        ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler* completed) {
    const auto original = g_internal.load(std::memory_order_acquire);
    if (!original) return E_UNEXPECTED;
    try {
        auto wrapper = EnvironmentCallback(completed);
        return original(unknown, runtime_type, data_folder, options, wrapper ? wrapper.Get() : completed);
    } catch (...) { return original(unknown, runtime_type, data_folder, options, completed); }
}

HRESULT WINAPI PublicEnvironment(PCWSTR browser_folder, PCWSTR data_folder,
        ICoreWebView2EnvironmentOptions* options,
        ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler* completed) {
    const auto original = g_public.load(std::memory_order_acquire);
    if (!original) return E_UNEXPECTED;
    try {
        auto wrapper = EnvironmentCallback(completed);
        return original(browser_folder, data_folder, options, wrapper ? wrapper.Get() : completed);
    } catch (...) { return original(browser_folder, data_folder, options, completed); }
}

FARPROC WINAPI PlayerGetProcAddress(HMODULE module, LPCSTR name) {
    const FARPROC original = g_get_proc(module, name);
    if (!original || reinterpret_cast<std::uintptr_t>(name) <= 0xffff) return original;
    if (std::strcmp(name, "CreateWebViewEnvironmentWithOptionsInternal") == 0) {
        auto expected = static_cast<InternalCreate>(nullptr);
        const auto actual = reinterpret_cast<InternalCreate>(original);
        if (g_internal.compare_exchange_strong(expected, actual) || expected == actual) {
            InterlockedIncrement(&g_shared->loader_hooks);
            return reinterpret_cast<FARPROC>(&InternalEnvironment);
        }
    } else if (std::strcmp(name, "CreateCoreWebView2EnvironmentWithOptions") == 0) {
        auto expected = static_cast<PublicCreate>(nullptr);
        const auto actual = reinterpret_cast<PublicCreate>(original);
        if (g_public.compare_exchange_strong(expected, actual) || expected == actual) {
            InterlockedIncrement(&g_shared->loader_hooks);
            return reinterpret_cast<FARPROC>(&PublicEnvironment);
        }
    }
    return original;
}
} // namespace

DWORD HgInstallWebViewAttach(HgVsrShared* shared) noexcept {
    if (!shared) return ERROR_INVALID_PARAMETER;
    auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return ERROR_BAD_EXE_FORMAT;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return ERROR_BAD_EXE_FORMAT;
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress || directory.VirtualAddress >= nt->OptionalHeader.SizeOfImage)
        return ERROR_PROC_NOT_FOUND;
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
    for (; descriptor->Name; ++descriptor) {
        if (!descriptor->OriginalFirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->OriginalFirstThunk);
        auto* imports = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++imports) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const auto* name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(name->Name), "GetProcAddress") != 0) continue;
            DWORD protection{};
            if (!VirtualProtect(&imports->u1.Function, sizeof(void*), PAGE_READWRITE, &protection))
                return GetLastError();
            g_get_proc = reinterpret_cast<GetProc>(imports->u1.Function);
            g_shared = shared;
            InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&imports->u1.Function),
                reinterpret_cast<PVOID>(&PlayerGetProcAddress));
            DWORD ignored{};
            VirtualProtect(&imports->u1.Function, sizeof(void*), protection, &ignored);
            return ERROR_SUCCESS;
        }
    }
    return ERROR_PROC_NOT_FOUND;
}
