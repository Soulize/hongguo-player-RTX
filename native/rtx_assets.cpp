#include "rtx_assets.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <wincrypt.h>
#pragma comment(lib, "crypt32.lib")
#include "rtx_assets_config.h"

namespace {
struct EmbeddedFile {
    const char* name;
    std::size_t name_length;
    const char* data;
    std::size_t data_length;
    std::array<BYTE, 16> hash;
};
static_assert(sizeof(EmbeddedFile) == 48);
static_assert(offsetof(EmbeddedFile, data) == 16);

struct Replacement {
    EmbeddedFile* file{};
    const char* data{};
    std::size_t length{};
};
struct WritablePage {
    void* address{};
    DWORD protection{};
};

struct ReadOnlyData {
    BYTE* start{};
    std::size_t length{};

    bool Contains(const void* pointer, std::size_t bytes) const noexcept {
        const auto relative = reinterpret_cast<std::uintptr_t>(pointer) - reinterpret_cast<std::uintptr_t>(start);
        return relative <= length && bytes <= length - relative;
    }
};

bool Readable(const BYTE* image, const BYTE* start, std::size_t length) noexcept {
    auto address = reinterpret_cast<std::uintptr_t>(start);
    while (length) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) ||
                region.State != MEM_COMMIT || region.AllocationBase != image ||
                (region.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
        const auto available = region.RegionSize - (address - reinterpret_cast<std::uintptr_t>(region.BaseAddress));
        if (available >= length) return true;
        address += available;
        length -= available;
    }
    return true;
}

const IMAGE_NT_HEADERS64* FindReadOnlyData(BYTE* image, ReadOnlyData& data) noexcept {
    if (!Readable(image, image, sizeof(IMAGE_DOS_HEADER))) return nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < sizeof(IMAGE_DOS_HEADER) ||
            dos->e_lfanew > 65536 || !Readable(image, image + dos->e_lfanew, sizeof(IMAGE_NT_HEADERS64))) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
            nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
            nt->FileHeader.SizeOfOptionalHeader != sizeof(IMAGE_OPTIONAL_HEADER64)) return nullptr;
    const auto headers_end = std::size_t(dos->e_lfanew) + sizeof(*nt) +
        std::size_t(nt->FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER);
    if (headers_end > nt->OptionalHeader.SizeOfHeaders || headers_end > nt->OptionalHeader.SizeOfImage ||
            !Readable(image, image, headers_end)) return nullptr;
    const auto* section = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
        if (std::memcmp(section->Name, ".rdata\0", IMAGE_SIZEOF_SHORT_NAME)) continue;
        const auto rva = section->VirtualAddress;
        const auto length = section->Misc.VirtualSize;
        constexpr DWORD section_flags = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE;
        if (data.start || (section->Characteristics & section_flags) != IMAGE_SCN_MEM_READ ||
                rva < headers_end || rva % alignof(EmbeddedFile) || rva > nt->OptionalHeader.SizeOfImage ||
                length < sizeof(EmbeddedFile) || length > nt->OptionalHeader.SizeOfImage - rva ||
                !Readable(image, image + rva, length)) return nullptr;
        data = {image + rva, length};
    }
    return data.start ? nt : nullptr;
}

bool HashMatches(const void* data, std::size_t length, const std::array<BYTE, 16>& expected) noexcept {
    if (length > MAXDWORD) return false;
    std::array<BYTE, 32> digest{};
    DWORD digest_size = static_cast<DWORD>(digest.size());
    return CryptHashCertificate2(L"SHA256", 0, nullptr, static_cast<const BYTE*>(data),
        static_cast<DWORD>(length), digest.data(), &digest_size) && digest_size == digest.size() &&
        std::memcmp(digest.data(), expected.data(), expected.size()) == 0;
}

template<class Asset>
constexpr bool has_original_payload_hash = requires (const Asset& asset) { asset.original_payload_hash; };

template<class Asset>
bool PayloadMatches(const EmbeddedFile& file, const Asset& asset) noexcept {
    if constexpr (has_original_payload_hash<Asset>)
        return HashMatches(file.data, file.data_length, asset.original_payload_hash);
    else
        return true; // Older generated headers retain the exact-layout path only.
}

bool DescriptorMatches(const EmbeddedFile& file, const HgRtxAssetSpec& asset, const ReadOnlyData& data) noexcept {
    return file.name_length == asset.name_length && file.data_length == asset.original_length &&
        file.hash == asset.original_hash && data.Contains(file.name, file.name_length) &&
        data.Contains(file.data, file.data_length) && std::memcmp(file.name, asset.name, file.name_length) == 0;
}
} // namespace

DWORD HgRtxPatchAssets(HMODULE image, HMODULE resources) noexcept {
    if (!image || !resources) return ERROR_INVALID_PARAMETER;
    auto* base = reinterpret_cast<BYTE*>(image);
    ReadOnlyData rdata{};
    const auto* nt = FindReadOnlyData(base, rdata);
    if (!nt) return ERROR_BAD_EXE_FORMAT;
    std::array<Replacement, kHgRtxAssets.size()> updates{};
    bool exact_layout = nt->FileHeader.TimeDateStamp == kHgRtxImageTimestamp &&
        nt->OptionalHeader.SizeOfImage == kHgRtxImageSize && nt->OptionalHeader.AddressOfEntryPoint == kHgRtxImageEntry;
    for (std::size_t index = 0; exact_layout && index < updates.size(); ++index) {
        const auto& asset = kHgRtxAssets[index];
        auto* record = reinterpret_cast<EmbeddedFile*>(base + asset.record_rva);
        exact_layout = rdata.Contains(record, sizeof(*record)) && DescriptorMatches(*record, asset, rdata) &&
            record->name == reinterpret_cast<const char*>(base + asset.name_rva) &&
            record->data == reinterpret_cast<const char*>(base + asset.data_rva);
        if (exact_layout) updates[index].file = record;
    }
    if (!exact_layout) {
        if constexpr (!has_original_payload_hash<HgRtxAssetSpec>) return ERROR_REVISION_MISMATCH;
        // An update can move the Go embed table without changing resource bytes.
        // Admit only one complete resource match per name, in read-only data.
        updates = {};
        for (std::size_t offset = 0; offset <= rdata.length - sizeof(EmbeddedFile); offset += alignof(EmbeddedFile)) {
            auto* location = rdata.start + offset;
            std::size_t name_length{};
            std::memcpy(&name_length, location + offsetof(EmbeddedFile, name_length), sizeof(name_length));
            for (std::size_t index = 0; index < updates.size(); ++index) {
                const auto& asset = kHgRtxAssets[index];
                if (name_length != asset.name_length) continue;
                EmbeddedFile candidate{};
                std::memcpy(&candidate, location, sizeof(candidate));
                if (!DescriptorMatches(candidate, asset, rdata)) continue;
                auto& update = updates[index];
                if (update.file) return ERROR_REVISION_MISMATCH;
                update.file = reinterpret_cast<EmbeddedFile*>(location);
            }
        }
    }
    // All originals and replacements must match before making any page writable.
    for (std::size_t index = 0; index < updates.size(); ++index) {
        const auto& asset = kHgRtxAssets[index];
        auto* record = updates[index].file;
        if (!record || !PayloadMatches(*record, asset)) return ERROR_REVISION_MISMATCH;
        const HRSRC resource = FindResourceW(resources, MAKEINTRESOURCEW(asset.resource_id), RT_RCDATA);
        if (!resource) return GetLastError();
        const DWORD length = SizeofResource(resources, resource);
        if (length != asset.replacement_length) return ERROR_INVALID_DATA;
        const HGLOBAL loaded = LoadResource(resources, resource);
        if (!loaded) return GetLastError();
        const auto* data = static_cast<const char*>(LockResource(loaded));
        if (!data || !HashMatches(data, length, asset.replacement_hash)) return ERROR_INVALID_DATA;
        updates[index] = {record, data, length};
    }
    // Obtain all write permissions first. On failure, only protection changes
    // need rolling back: the original frontend is still completely intact.
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    std::array<WritablePage, kHgRtxAssets.size() * 2> pages{};
    std::size_t page_count{};
    for (const auto& update : updates) {
        const auto start = reinterpret_cast<std::uintptr_t>(update.file);
        const auto first = start - start % system.dwPageSize;
        const auto last_byte = start + sizeof(EmbeddedFile) - 1;
        const auto last = last_byte - last_byte % system.dwPageSize;
        for (auto page = first; page <= last; page += system.dwPageSize) {
            bool present{};
            for (std::size_t index = 0; index < page_count; ++index)
                if (pages[index].address == reinterpret_cast<void*>(page)) present = true;
            if (!present) pages[page_count++].address = reinterpret_cast<void*>(page);
        }
    }
    for (std::size_t index = 0; index < page_count; ++index) {
        auto& page = pages[index];
        if (!VirtualProtect(page.address, system.dwPageSize, PAGE_READWRITE, &page.protection)) {
            const DWORD error = GetLastError();
            for (std::size_t previous = index; previous > 0; --previous) {
                DWORD ignored{};
                auto& rollback = pages[previous - 1];
                VirtualProtect(rollback.address, system.dwPageSize, rollback.protection, &ignored);
            }
            return error;
        }
    }
    for (std::size_t index = 0; index < updates.size(); ++index) {
        auto& update = updates[index];
        update.file->data = update.data;
        update.file->data_length = update.length;
        update.file->hash = kHgRtxAssets[index].replacement_hash;
    }
    DWORD restore_error{};
    for (std::size_t index = page_count; index > 0; --index) {
        auto& page = pages[index - 1];
        DWORD ignored{};
        if (!VirtualProtect(page.address, system.dwPageSize, page.protection, &ignored))
            restore_error = GetLastError();
    }
    return restore_error;
}
