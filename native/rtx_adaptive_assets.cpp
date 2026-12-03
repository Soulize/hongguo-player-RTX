#include "rtx_assets.h"
#include "rtx_frontend.h"
#include "rtx_adaptive_config.h"
#include <array>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <wincrypt.h>
#pragma comment(lib,"crypt32.lib")

namespace {
struct File {
    const char* name;std::size_t name_length;
    const char* data;std::size_t length;std::array<BYTE,16> hash;
};
static_assert(sizeof(File)==48);
struct Range {
    BYTE* start{};std::size_t length{};
    bool Has(const void* p,std::size_t size) const {
        const auto offset=reinterpret_cast<std::uintptr_t>(p)-reinterpret_cast<std::uintptr_t>(start);
        return offset<=length&&size<=length-offset;
    }
};
struct Page {void* address;DWORD protection;};
struct Allocation {void* data{};~Allocation(){if(data)VirtualFree(data,0,MEM_RELEASE);}};
DWORD Error() {const auto error=GetLastError();return error?error:ERROR_INVALID_DATA;}
bool Readable(BYTE* image,const void* pointer,std::size_t length) {
    auto address=reinterpret_cast<std::uintptr_t>(pointer);
    while(length) {
        MEMORY_BASIC_INFORMATION info{};
        if(!VirtualQuery(reinterpret_cast<void*>(address),&info,sizeof(info))||info.State!=MEM_COMMIT||
                info.AllocationBase!=image||(info.Protect&(PAGE_NOACCESS|PAGE_GUARD)))return false;
        const auto available=info.RegionSize-(address-reinterpret_cast<std::uintptr_t>(info.BaseAddress));
        if(available>=length)return true;
        address+=available;length-=available;
    }
    return true;
}
Range ReadOnlyData(BYTE* image) {
    if(!Readable(image,image,sizeof(IMAGE_DOS_HEADER)))return {};
    const auto* dos=reinterpret_cast<IMAGE_DOS_HEADER*>(image);
    if(dos->e_magic!=IMAGE_DOS_SIGNATURE||dos->e_lfanew<sizeof(*dos)||dos->e_lfanew>65536||
            !Readable(image,image+dos->e_lfanew,sizeof(IMAGE_NT_HEADERS64)))return {};
    const auto* nt=reinterpret_cast<IMAGE_NT_HEADERS64*>(image+dos->e_lfanew);
    if(nt->Signature!=IMAGE_NT_SIGNATURE||nt->FileHeader.Machine!=IMAGE_FILE_MACHINE_AMD64||
            nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR64_MAGIC||nt->FileHeader.NumberOfSections>96||
            nt->FileHeader.SizeOfOptionalHeader!=sizeof(IMAGE_OPTIONAL_HEADER64))return {};
    const auto end=dos->e_lfanew+sizeof(*nt)+nt->FileHeader.NumberOfSections*sizeof(IMAGE_SECTION_HEADER);
    if(end>nt->OptionalHeader.SizeOfHeaders||!Readable(image,image,end))return {};
    Range result{};
    auto* section=IMAGE_FIRST_SECTION(nt);
    for(unsigned i=0;i<nt->FileHeader.NumberOfSections;++i,++section) {
        if(!std::memcmp(section->Name,".hgp\0",5))return {};
        if(std::memcmp(section->Name,".rdata\0",7))continue;
        const auto start=section->VirtualAddress,length=section->Misc.VirtualSize;
        if(result.start||start<end||start%alignof(File)||start>nt->OptionalHeader.SizeOfImage||
                length<sizeof(File)||length>nt->OptionalHeader.SizeOfImage-start||
                (section->Characteristics&(IMAGE_SCN_MEM_READ|IMAGE_SCN_MEM_WRITE|IMAGE_SCN_MEM_EXECUTE))!=IMAGE_SCN_MEM_READ||
                !Readable(image,image+start,length))return {};
        result={image+start,length};
    }
    return result;
}
bool Hash(const void* data,std::size_t length,std::array<BYTE,16>& result) {
    if(length>MAXDWORD)return false;
    std::array<BYTE,32> digest{};DWORD size=static_cast<DWORD>(digest.size());
    if(!CryptHashCertificate2(L"SHA256",0,nullptr,static_cast<const BYTE*>(data),static_cast<DWORD>(length),digest.data(),&size))return false;
    std::memcpy(result.data(),digest.data(),result.size());return true;
}
File* Find(const Range& range,std::string_view name) {
    File* result{};
    for(std::size_t offset=0;offset<=range.length-sizeof(File);offset+=alignof(File)) {
        auto* file=reinterpret_cast<File*>(range.start+offset);
        if(file->name_length!=name.size()||!range.Has(file->name,name.size())||
                std::memcmp(file->name,name.data(),name.size()))continue;
        if(result)throw std::runtime_error("ambiguous-resource:"+std::string(name));
        if(!file->length||file->length>16*1024*1024||!range.Has(file->data,file->length))
            throw std::runtime_error("invalid-resource:"+std::string(name));
        result=file;
    }
    if(!result)throw std::runtime_error("missing-resource:"+std::string(name));
    return result;
}
std::string_view Resource(HMODULE module,std::size_t index) {
    const auto& spec=kHgRtxRuntimeResources[index];
    const auto resource=FindResourceW(module,MAKEINTRESOURCEW(spec.id),RT_RCDATA);
    if(!resource||SizeofResource(module,resource)!=spec.length)throw std::runtime_error("recipe-size");
    const auto loaded=LoadResource(module,resource);
    const auto* data=static_cast<const char*>(loaded?LockResource(loaded):nullptr);
    std::array<BYTE,16> hash{};
    if(!data||!Hash(data,spec.length,hash)||hash!=spec.hash)throw std::runtime_error("recipe-hash");
    return {data,spec.length};
}
void Log(HMODULE module,DWORD result,ULONGLONG start,std::string_view reason,std::string_view entry,const HgRtxBindings& binding) {
    wchar_t path[MAX_PATH]{};const auto n=GetModuleFileNameW(module,path,MAX_PATH);
    if(!n||n>=MAX_PATH)return;
    auto* slash=wcsrchr(path,L'\\');if(!slash)return;slash[1]=0;
    if(wcscat_s(path,L"rtx-adaptation.log"))return;
    const auto file=CreateFileW(path,FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file==INVALID_HANDLE_VALUE)return;
    const auto message="pid="+std::to_string(GetCurrentProcessId())+" mode=native-semantic result="+std::to_string(result)+
        " ms="+std::to_string(GetTickCount64()-start)+" entry="+std::string(entry)+" prefs="+binding.prefs+
        " element="+binding.element+" reason="+std::string(reason)+"\r\n";
    DWORD written{};WriteFile(file,message.data(),static_cast<DWORD>(message.size()),&written,nullptr);CloseHandle(file);
}
}

DWORD HgRtxPatchAssets(HMODULE module,HMODULE recipes) noexcept {
    const auto start=GetTickCount64();
    std::string reason,entry;HgRtxBindings bindings;
    DWORD result=ERROR_REVISION_MISMATCH;
    try {
        if(!module||!recipes)return ERROR_INVALID_PARAMETER;
        const auto range=ReadOnlyData(reinterpret_cast<BYTE*>(module));
        if(!range.start)return ERROR_BAD_EXE_FORMAT;
        File* html=Find(range,"frontend/dist/index.html");
        if(html->length>1024*1024)throw std::runtime_error("html-size");
        std::string original_html(html->data,html->length);std::size_t insert{};
        if(!HgRtxFrontendEntry(original_html,entry,insert,reason))throw std::runtime_error(reason);
        File* script=Find(range,"frontend/dist/"+entry);
        const std::array<File,2> originals{*html,*script};
        const std::string source(script->data,script->length);
        HgRtxRecipe recipe{Resource(recipes,0),Resource(recipes,1),Resource(recipes,2),Resource(recipes,3)};
        std::string patched_script;
        if(!HgRtxFrontendPatch(source,recipe,patched_script,bindings,reason))throw std::runtime_error(reason);
        auto patched_html=original_html;patched_html.insert(insert,"<script id=\"hg-vsr-boot\">"+std::string(recipe.boot)+"</script>\n  ");
        const std::array<std::string_view,2> payloads{patched_html,patched_script};
        const std::array<File*,2> files{html,script};
        std::array<File,2> replacements{};
        std::array<Allocation,2> allocations{};
        for(std::size_t i=0;i<2;++i) {
            if(std::memcmp(files[i],&originals[i],sizeof(File))||
                    std::string_view(originals[i].data,originals[i].length)!=(i?source:original_html))
                throw std::runtime_error("resource-changed-during-adaptation");
            auto& replacement=replacements[i];replacement=originals[i];replacement.length=payloads[i].size();
            if(!Hash(payloads[i].data(),payloads[i].size(),replacement.hash))throw std::runtime_error("output-hash");
            allocations[i].data=VirtualAlloc(nullptr,payloads[i].size(),MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
            if(!allocations[i].data)throw std::bad_alloc();
            std::memcpy(allocations[i].data,payloads[i].data(),payloads[i].size());
            replacement.data=static_cast<const char*>(allocations[i].data);
            DWORD previous{};
            if(!VirtualProtect(allocations[i].data,payloads[i].size(),PAGE_READONLY,&previous))throw std::runtime_error("output-protection");
        }
        SYSTEM_INFO system{};GetSystemInfo(&system);std::vector<Page> pages;
        for(auto* file:files) {
            const auto at=reinterpret_cast<std::uintptr_t>(file);
            for(auto page=at-at%system.dwPageSize;page<=at+sizeof(File)-1;page+=system.dwPageSize) {
                bool found=false;for(const auto& old:pages)if(old.address==reinterpret_cast<void*>(page))found=true;
                if(!found)pages.push_back({reinterpret_cast<void*>(page),0});
            }
        }
        std::size_t writable{};
        for(;writable<pages.size();++writable) {
            auto& page=pages[writable];
            if(!VirtualProtect(page.address,system.dwPageSize,PAGE_READWRITE,&page.protection))break;
        }
        if(writable!=pages.size()) {
            result=Error();
            for(std::size_t i=0;i<writable;++i) {DWORD ignored{};VirtualProtect(pages[i].address,system.dwPageSize,pages[i].protection,&ignored);}
            throw std::runtime_error("descriptor-protection");
        }
        // Commit both descriptors only after discovery, transformation,
        // allocation and every page permission have succeeded.
        for(std::size_t i=0;i<2;++i) {*files[i]=replacements[i];allocations[i].data=nullptr;}
        result=ERROR_SUCCESS;
        for(auto& page:pages) {DWORD ignored{};if(!VirtualProtect(page.address,system.dwPageSize,page.protection,&ignored))result=Error();}
    }catch(const std::bad_alloc&) {result=ERROR_NOT_ENOUGH_MEMORY;reason="allocation";}
    catch(const std::exception& error) {reason=error.what();}
    catch(...) {result=ERROR_UNHANDLED_EXCEPTION;reason="native-exception";}
    try{Log(recipes,result,start,reason,entry,bindings);}catch(...){}
    return result;
}
