// Isolated entry checks use a test-only host name and a fake SDK backend.
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef HG_HEIF_TEST_BACKEND
namespace { LONG g_initializations{}; }
extern "C" __declspec(dllexport) LONG WINAPI HgRtxInitializationCount() noexcept {
    return g_initializations;
}
#ifndef HG_HEIF_TEST_NO_INITIALIZE
extern "C" __declspec(dllexport) DWORD WINAPI HgRtxInitialize() noexcept {
    InterlockedIncrement(&g_initializations);
    return ERROR_SUCCESS;
}
#endif
#else
namespace {
int Failed(const char* message) {
    std::fprintf(stderr, "%s (win32=%lu)\n", message, GetLastError());
    return 1;
}
}

int main(int argc, char** argv) {
    if (argc != 2) return Failed("expected bootstrap result argument");
    const DWORD expected = std::strtoul(argv[1], nullptr, 10);
    const HMODULE entry = LoadLibraryW(L"libheif.dll");
    if (!entry || GetModuleHandleW(L"hongguo-rtx-sdk.dll"))
        return Failed("entry DllMain must not load the SDK");
    using Probe = int (*)();
    const auto major = reinterpret_cast<Probe>(GetProcAddress(entry, "heif_get_version_number_major"));
    const auto minor = reinterpret_cast<Probe>(GetProcAddress(entry, "heif_get_version_number_minor"));
    if (!major || !minor || minor() != 0 || GetProcAddress(entry, "heif_context_alloc") ||
            GetModuleHandleW(L"hongguo-rtx-sdk.dll")) return Failed("native HEIF fallback boundary");
    if (major() != 0 || major() != 0) return Failed("version probes must survive SDK failure");
    const HMODULE backend = GetModuleHandleW(L"hongguo-rtx-sdk.dll");
    if (expected == ERROR_MOD_NOT_FOUND) {
        if (backend) return Failed("missing SDK must stay absent");
    } else {
        using Count = LONG (WINAPI*)();
        const auto count = backend ? reinterpret_cast<Count>(GetProcAddress(backend, "HgRtxInitializationCount")) : nullptr;
        if (!count || count() != (expected == ERROR_SUCCESS ? 1 : 0))
            return Failed("direct SDK initialization must run exactly once");
    }
    if (!FreeLibrary(entry) || major() != 0) return Failed("entry must remain pinned after HEIF cleanup");
    const HANDLE log = CreateFileW(L"libheif-bootstrap.log", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE) return Failed("bootstrap log");
    char text[512]{};
    DWORD length{};
    const BOOL read = ReadFile(log, text, sizeof(text) - 1, &length, nullptr);
    CloseHandle(log);
    char result[96]{};
    sprintf_s(result, "sdk=hongguo-rtx-sdk.dll bootstrap=%lu\r\n", expected);
    const auto* newline = std::strchr(text, '\n');
    if (!read || !std::strstr(text, result) || !newline || newline[1])
        return Failed("one direct bootstrap log with the expected result");
    std::printf("PASS: direct entry result=%lu; no loader-lock bootstrap; once-only call; HEIF fallback; pinned entry\n", expected);
    return 0;
}
#endif
