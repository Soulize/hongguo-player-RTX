#pragma once
#include <windows.h>
#include <wincrypt.h>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>

// Used only by the one serialized XeSS presenter, with all XeSS swap-chain
// contexts destroyed. This owns no module references and never writes a DLL file.
class HgXessMfgCompat {
public:
    enum Status : LONG { inactive = 0, active = 1, unavailable = -1, failed_restore = -2 };

    Status Install(HMODULE module, const std::wstring& path, UINT count) {
        if (failed_) return failed_restore;
        if (image_ || count < 2 || count > 5 || !module) return unavailable;
        auto* image = reinterpret_cast<unsigned char*>(module);
        if (!KnownImage(image) || !KnownFile(module, path)) return unavailable;
        const auto result = Transition(image, count, true);
        if (result == Outcome::changed) { image_ = image; count_ = count; return active; }
        if (result == Outcome::unsafe) { failed_ = true; return failed_restore; }
        return unavailable;
    }

    bool Restore() {
        if (failed_) return false;
        if (!image_) return true;
        if (Transition(image_, count_, false) != Outcome::changed) {
            failed_ = true;
            return false;
        }
        image_ = nullptr;
        count_ = 0;
        return true;
    }
    bool Active() const { return image_ != nullptr; }

private:
    // Observed instructions from libxess_fg 1.3.1.78, as identified by
    // Veyra XessMfgUnlock and OptiScaler's XeFGUnlock (70676c5f037c8c26).
    using Bytes = std::array<unsigned char, 10>;
    struct Site { DWORD rva; SIZE_T size; Bytes original; };
    static constexpr std::array<Site, 5> sites_{{
        {0x20da4f, 6, {0x0f,0x85,0xcc,0,0,0}},      // XeLL version branch
        {0x1a5de4, 2, {0x74,0x09}},                 // Single-frame model branch
        {0x1a517d, 5, {0xbb,0x03,0,0,0}},           // Model interpolation count
        {0x1a45c2, 10,{0xc7,0x87,0x6c,0x01,0,0,1,0,0,0}}, // Context override
        {0x20973b, 5, {0xb8,1,0,0,0}},              // Reported interpolation ceiling
    }};
    static constexpr DWORD size_of_image_ = 0x015ed000;
    static constexpr DWORD timestamp_ = 0x69cb0f4d;
    static constexpr LONGLONG file_size_ = 22957432;
    static constexpr char sha256_[] = "ec5e0c65e075570c6ede72618bb666d0be0c2e10b2ea9762c0fe8cb8e375ab27";
    unsigned char* image_{};
    UINT count_{};
    bool failed_{};

    static bool KnownFile(HMODULE module, const std::wstring& path) {
        std::wstring mapped(32768, L'\0');
        const DWORD n = GetModuleFileNameW(module, mapped.data(), static_cast<DWORD>(mapped.size()));
        if (!n || n >= mapped.size() || CompareStringOrdinal(mapped.data(), n,
                path.c_str(), -1, TRUE) != CSTR_EQUAL) return false;
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        HCRYPTPROV provider{};
        HCRYPTHASH hash{};
        bool ok = GetFileSizeEx(file, &size) && size.QuadPart == file_size_ &&
            CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) &&
            CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash);
        std::array<BYTE, 32768> chunk;
        LONGLONG total{};
        while (ok) {
            DWORD read{};
            ok = ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &read, nullptr) != FALSE;
            if (!ok || !read) break;
            total += read;
            ok = CryptHashData(hash, chunk.data(), read, 0) != FALSE;
        }
        std::array<BYTE, 32> digest;
        DWORD bytes = static_cast<DWORD>(digest.size());
        ok = ok && total == file_size_ && CryptGetHashParam(hash, HP_HASHVAL, digest.data(), &bytes, 0) &&
            bytes == digest.size();
        constexpr char hex[] = "0123456789abcdef";
        for (std::size_t i = 0; ok && i < digest.size(); ++i)
            ok = sha256_[i*2] == hex[digest[i] >> 4] && sha256_[i*2+1] == hex[digest[i] & 15];
        if (hash) CryptDestroyHash(hash);
        if (provider) CryptReleaseContext(provider, 0);
        CloseHandle(file);
        return ok;
    }

    static bool MappedRead(unsigned char* image, const void* start, SIZE_T bytes, bool code) {
        MEMORY_BASIC_INFORMATION page{};
        if (!VirtualQuery(start, &page, sizeof(page)) || page.State != MEM_COMMIT ||
            page.Type != MEM_IMAGE || page.AllocationBase != image) return false;
        if (code ? (page.Protect != PAGE_EXECUTE_READ && page.Protect != PAGE_EXECUTE_WRITECOPY) :
            (page.Protect != PAGE_READONLY && page.Protect != PAGE_READWRITE)) return false;
        const auto offset = reinterpret_cast<std::uintptr_t>(start) - reinterpret_cast<std::uintptr_t>(page.BaseAddress);
        return offset <= page.RegionSize && bytes <= page.RegionSize - offset;
    }

    static bool KnownImage(unsigned char* image) {
        if (!MappedRead(image, image, sizeof(IMAGE_DOS_HEADER), false)) return false;
        const auto& dos = *reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
        if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 || dos.e_lfanew > 0x1000) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos.e_lfanew);
        if (!MappedRead(image, nt, sizeof(*nt), false) || nt->Signature != IMAGE_NT_SIGNATURE ||
            nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 || nt->FileHeader.TimeDateStamp != timestamp_ ||
            nt->FileHeader.SizeOfOptionalHeader != sizeof(IMAGE_OPTIONAL_HEADER64) ||
            nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
            nt->OptionalHeader.SizeOfImage != size_of_image_) return false;
        auto* section = IMAGE_FIRST_SECTION(nt);
        const auto sections = nt->FileHeader.NumberOfSections;
        if (!sections || sections > 96 || !MappedRead(image, section, sections * sizeof(*section), false)) return false;
        while (sections > 0 && section < IMAGE_FIRST_SECTION(nt) + sections) {
            constexpr char code_name[IMAGE_SIZEOF_SHORT_NAME] = ".text";
            if (std::memcmp(section->Name, code_name, sizeof(code_name)) == 0) break;
            ++section;
        }
        if (section == IMAGE_FIRST_SECTION(nt) + sections || !(section->Characteristics & IMAGE_SCN_MEM_EXECUTE)) return false;
        const auto start = section->VirtualAddress, size = section->Misc.VirtualSize;
        for (const auto& site : sites_) {
            if (site.rva < start || site.rva - start >= size || site.size > size - (site.rva - start) ||
                !MappedRead(image, image + site.rva, site.size, true)) return false;
        }
        return true;
    }

    enum class Outcome { changed, unchanged, unsafe };
    struct Page { unsigned char* address{}; DWORD protection{}; bool writable{}; };
    static Outcome Transition(unsigned char* image, UINT count, bool install) {
        SYSTEM_INFO sys{};
        GetSystemInfo(&sys);
        const SIZE_T page_size = sys.dwPageSize;
        const auto rate = static_cast<unsigned char>(count);
        const std::array<Bytes, sites_.size()> updated{{
            {0xe9,0xcd,0,0,0,0x90}, {0xeb,0x06}, {0xbb,rate,0,0,0},
            {0xc7,0x87,0x6c,0x01,0,0,rate,0,0,0}, {0xb8,rate,0,0,0}
        }};
        std::array<Page, sites_.size()> pages{};
        SIZE_T page_count{};
        for (SIZE_T i = 0; i < sites_.size(); ++i) {
            const auto& site = sites_[i];
            const auto& expected = install ? site.original : updated[i];
            auto* address = image + site.rva;
            const auto offset = site.rva % page_size;
            if (site.size > page_size - offset || !MappedRead(image, address, site.size, true) ||
                std::memcmp(address, expected.data(), site.size) != 0) return Outcome::unchanged;
            address -= offset;
            bool seen = false;
            for (SIZE_T j = 0; j < page_count; ++j) seen |= pages[j].address == address;
            if (!seen) pages[page_count++].address = address;
        }
        auto close = [&]() {
            bool ok = true;
            for (SIZE_T i = 0; i < page_count; ++i) {
                auto& page = pages[i];
                if (!page.writable) continue;
                DWORD ignored{};
                if (VirtualProtect(page.address, page_size, page.protection, &ignored)) page.writable = false;
                else ok = false;
            }
            return ok;
        };
        auto open = [&]() {
            for (SIZE_T i = 0; i < page_count; ++i) {
                auto& page = pages[i];
                if (!page.writable) {
                    if (!VirtualProtect(page.address, page_size, PAGE_EXECUTE_READWRITE, &page.protection)) return false;
                    page.writable = true;
                }
            }
            return true;
        };
        auto write = [&](bool patched) {
            bool ok = true;
            for (SIZE_T i = 0; i < sites_.size(); ++i) {
                const auto& site = sites_[i];
                auto* address = image + site.rva;
                const auto& data = patched ? updated[i] : site.original;
                std::memcpy(address, data.data(), site.size);
                if (std::memcmp(address, data.data(), site.size) != 0 ||
                    !FlushInstructionCache(GetCurrentProcess(), address, site.size)) ok = false;
            }
            return ok;
        };
        if (!open()) return close() ? Outcome::unchanged : Outcome::unsafe;
        if (write(install) && close()) return Outcome::changed;
        const bool rolled_back = open() && write(!install);
        const bool protected_again = close();
        return rolled_back && protected_again ? Outcome::unchanged : Outcome::unsafe;
    }
};
