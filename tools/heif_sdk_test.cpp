// Focused checks for the HEIF boundary and non-executing asset replacement.
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>
#include "rtx_assets.h"
#include "rtx_assets_config.h"

namespace {
struct EmbeddedFile {
    const char* name;
    std::size_t name_length;
    const char* data;
    std::size_t data_length;
    std::array<BYTE, 16> hash;
};

int Failed(const char* message) { std::fprintf(stderr, "%s (win32=%lu)\n", message, GetLastError()); return 1; }

BYTE* MapWithoutExecuting(const wchar_t* path) {
    const HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 64 * 1024 * 1024) {
        CloseHandle(file); return nullptr;
    }
    std::vector<BYTE> bytes(static_cast<std::size_t>(size.QuadPart));
    DWORD count{};
    const BOOL read = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr);
    CloseHandle(file);
    if (!read || count != bytes.size()) return nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(bytes.data());
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(bytes.data() + dos->e_lfanew);
    auto* mapped = static_cast<BYTE*>(VirtualAlloc(nullptr, nt->OptionalHeader.SizeOfImage,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!mapped) return nullptr;
    std::memcpy(mapped, bytes.data(), nt->OptionalHeader.SizeOfHeaders);
    const auto* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section)
        std::memcpy(mapped + section->VirtualAddress, bytes.data() + section->PointerToRawData, section->SizeOfRawData);
    // Only the selected descriptors are read by the tested code. Rebase their
    // pointers as the Windows loader would, without executing a single EXE instruction.
    for (const auto& asset : kHgRtxAssets) {
        auto* record = reinterpret_cast<EmbeddedFile*>(mapped + asset.record_rva);
        record->name = reinterpret_cast<const char*>(mapped + asset.name_rva);
        record->data = reinterpret_cast<const char*>(mapped + asset.data_rva);
    }
    DWORD ignored{};
    if (!VirtualProtect(mapped, nt->OptionalHeader.SizeOfImage, PAGE_READONLY, &ignored)) {
        VirtualFree(mapped, 0, MEM_RELEASE); return nullptr;
    }
    return mapped;
}

bool SameRecord(const EmbeddedFile& a, const EmbeddedFile& b) {
    return a.name == b.name && a.name_length == b.name_length && a.data == b.data &&
        a.data_length == b.data_length && a.hash == b.hash;
}

EmbeddedFile* BlankRecords(BYTE* image) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    const auto* section = IMAGE_FIRST_SECTION(nt);
    constexpr auto bytes = sizeof(EmbeddedFile) * kHgRtxAssets.size();
    for (unsigned index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
        if (std::memcmp(section->Name, ".rdata\0", IMAGE_SIZEOF_SHORT_NAME)) continue;
        for (std::size_t offset = 0; offset + bytes <= section->Misc.VirtualSize; offset += alignof(EmbeddedFile)) {
            auto* start = image + section->VirtualAddress + offset;
            if (std::all_of(start, start + bytes, [](BYTE value) { return value == 0; }))
                return reinterpret_cast<EmbeddedFile*>(start);
        }
    }
    return nullptr;
}

bool WriteMemory(void* to, const void* from, std::size_t bytes) {
    DWORD previous{}, ignored{};
    if (!VirtualProtect(to, bytes, PAGE_READWRITE, &previous)) return false;
    std::memcpy(to, from, bytes);
    return VirtualProtect(to, bytes, previous, &ignored) != FALSE;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) return Failed("usage: heif-sdk-test.exe ORIGINAL_EXE ENTRY_DLL");
    const HMODULE entry = LoadLibraryExW(argv[2], nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!entry) return Failed("load optional-library entry");
    using VersionProbe = int (*)();
    const auto major = reinterpret_cast<VersionProbe>(GetProcAddress(entry, "heif_get_version_number_major"));
    const auto minor = reinterpret_cast<VersionProbe>(GetProcAddress(entry, "heif_get_version_number_minor"));
    if (!major || !minor || major() != 0 || minor() != 0 || GetProcAddress(entry, "heif_context_alloc"))
        return Failed("preserve unsupported native HEIF boundary");
    if (GetModuleHandleW(L"hongguo-rtx-sdk.dll"))
        return Failed("production entry must reject unrelated host executables");

    BYTE* mapped = MapWithoutExecuting(argv[1]);
    if (!mapped) return Failed("read-only original image mapping");
    std::array<EmbeddedFile, kHgRtxAssets.size()> originals{};
    for (std::size_t index = 0; index < kHgRtxAssets.size(); ++index)
        originals[index] = *reinterpret_cast<const EmbeddedFile*>(mapped + kHgRtxAssets[index].record_rva);
    // Changing actual bytes while preserving the stored Go hash must fail too.
    auto* payload = const_cast<char*>(originals.back().data);
    const char original_byte = *payload, changed_byte = original_byte ^ 1;
    if (!WriteMemory(payload, &changed_byte, 1)) return Failed("payload mismatch setup");
    if (HgRtxPatchAssets(reinterpret_cast<HMODULE>(mapped), GetModuleHandleW(nullptr)) != ERROR_REVISION_MISMATCH ||
            !SameRecord(originals.front(), *reinterpret_cast<const EmbeddedFile*>(mapped + kHgRtxAssets.front().record_rva)))
        return Failed("changed original payload must preserve all descriptors");
    if (!WriteMemory(payload, &original_byte, 1)) return Failed("payload mismatch cleanup");
    // A mismatch in the second resource must leave the first resource intact.
    auto* mismatch = reinterpret_cast<EmbeddedFile*>(mapped + kHgRtxAssets.back().record_rva);
    DWORD previous{}, ignored{};
    if (!VirtualProtect(mismatch, sizeof(*mismatch), PAGE_READWRITE, &previous)) return Failed("test setup protection");
    mismatch->hash[0] ^= 1;
    VirtualProtect(mismatch, sizeof(*mismatch), previous, &ignored);
    if (HgRtxPatchAssets(reinterpret_cast<HMODULE>(mapped), GetModuleHandleW(nullptr)) != ERROR_REVISION_MISMATCH)
        return Failed("reject mismatched original asset");
    if (!SameRecord(originals.front(), *reinterpret_cast<const EmbeddedFile*>(mapped + kHgRtxAssets.front().record_rva)))
        return Failed("failure must preserve earlier resource");
    VirtualProtect(mismatch, sizeof(*mismatch), PAGE_READWRITE, &previous);
    mismatch->hash[0] ^= 1;
    VirtualProtect(mismatch, sizeof(*mismatch), previous, &ignored);
    if (HgRtxPatchAssets(reinterpret_cast<HMODULE>(mapped), GetModuleHandleW(nullptr)) != ERROR_SUCCESS)
        return Failed("replace mapped embed.FS descriptors");
    for (const auto& asset : kHgRtxAssets) {
        const auto* record = reinterpret_cast<const EmbeddedFile*>(mapped + asset.record_rva);
        const auto resource = FindResourceW(nullptr, MAKEINTRESOURCEW(asset.resource_id), RT_RCDATA);
        const auto* replacement = static_cast<const char*>(LockResource(LoadResource(nullptr, resource)));
        if (record->data != replacement || record->data_length != asset.replacement_length ||
                record->hash != asset.replacement_hash) return Failed("mapped frontend payload");
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(record, &region, sizeof(region)) || region.Protect != PAGE_READONLY)
            return Failed("restore read-only descriptor pages");
    }
    if (HgRtxPatchAssets(reinterpret_cast<HMODULE>(mapped), GetModuleHandleW(nullptr)) != ERROR_REVISION_MISMATCH)
        return Failed("reject duplicate asset patch");
    VirtualFree(mapped, 0, MEM_RELEASE);

    mapped = MapWithoutExecuting(argv[1]);
    if (!mapped) return Failed("relocated image mapping");
    for (std::size_t index = 0; index < kHgRtxAssets.size(); ++index)
        originals[index] = *reinterpret_cast<const EmbeddedFile*>(mapped + kHgRtxAssets[index].record_rva);
    auto* relocated = BlankRecords(mapped);
    if (!relocated) return Failed("find unused read-only test slots");
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(mapped + reinterpret_cast<IMAGE_DOS_HEADER*>(mapped)->e_lfanew);
    const DWORD changed_timestamp = nt->FileHeader.TimeDateStamp ^ 1;
    if (!WriteMemory(&nt->FileHeader.TimeDateStamp, &changed_timestamp, sizeof(changed_timestamp)) ||
            !WriteMemory(relocated, originals.data(), sizeof(originals)))
        return Failed("relocated image setup");
    // Both old and copied records match: never guess between duplicate targets.
    if (HgRtxPatchAssets(reinterpret_cast<HMODULE>(mapped), GetModuleHandleW(nullptr)) != ERROR_REVISION_MISMATCH)
        return Failed("reject ambiguous relocation");
    for (std::size_t index = 0; index < kHgRtxAssets.size(); ++index) {
        const auto* current = reinterpret_cast<const EmbeddedFile*>(mapped + kHgRtxAssets[index].record_rva);
        if (!SameRecord(originals[index], *current) || !SameRecord(originals[index], relocated[index]))
            return Failed("ambiguous relocation must preserve every descriptor");
        const EmbeddedFile empty{};
        if (!WriteMemory(const_cast<EmbeddedFile*>(current), &empty, sizeof(empty)))
            return Failed("move embed descriptor setup");
    }
    if (HgRtxPatchAssets(reinterpret_cast<HMODULE>(mapped), GetModuleHandleW(nullptr)) != ERROR_SUCCESS)
        return Failed("rebind relocated same-content frontend");
    for (std::size_t index = 0; index < kHgRtxAssets.size(); ++index) {
        const auto& asset = kHgRtxAssets[index];
        const auto resource = FindResourceW(nullptr, MAKEINTRESOURCEW(asset.resource_id), RT_RCDATA);
        const auto* replacement = static_cast<const char*>(LockResource(LoadResource(nullptr, resource)));
        MEMORY_BASIC_INFORMATION region{};
        if (relocated[index].data != replacement || relocated[index].data_length != asset.replacement_length ||
                !VirtualQuery(relocated + index, &region, sizeof(region)) || region.Protect != PAGE_READONLY)
            return Failed("relocated frontend and protection");
    }
    VirtualFree(mapped, 0, MEM_RELEASE);
    std::printf("PASS: optional HEIF boundary; production host guard; %zu in-memory assets; payload/hash mismatch rollback; page protection; relocated same-content binding; ambiguous relocation rejection\n",
        kHgRtxAssets.size());
    return 0;
}
