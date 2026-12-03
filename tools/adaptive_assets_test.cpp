// Map supplied EXEs without executing their code, apply real DIR64 relocations,
// and exercise the production runtime adapter and its transactional rejection.
#include "rtx_assets.h"
#include "rtx_frontend.h"
#include <windows.h>
#include <array>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <vector>
namespace {
struct File {const char* name;std::size_t names;const char* data;std::size_t size;std::array<BYTE,16> hash;};
struct Image {
    BYTE* data{};BYTE* begin{};std::size_t length{};
    ~Image(){if(data)VirtualFree(data,0,MEM_RELEASE);}
    Image(const wchar_t* path) {
        std::ifstream input(std::filesystem::path(path),std::ios::binary);
        std::vector<char> bytes{std::istreambuf_iterator<char>(input),std::istreambuf_iterator<char>()};
        if(bytes.size()<sizeof(IMAGE_DOS_HEADER))throw std::runtime_error("input");
        const auto* dos=reinterpret_cast<IMAGE_DOS_HEADER*>(bytes.data());
        const auto* nt=reinterpret_cast<IMAGE_NT_HEADERS64*>(bytes.data()+dos->e_lfanew);
        data=static_cast<BYTE*>(VirtualAlloc(nullptr,nt->OptionalHeader.SizeOfImage,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE));
        if(!data)throw std::bad_alloc();
        std::memcpy(data,bytes.data(),nt->OptionalHeader.SizeOfHeaders);
        auto* section=IMAGE_FIRST_SECTION(nt);
        for(unsigned i=0;i<nt->FileHeader.NumberOfSections;++i,++section) {
            std::memcpy(data+section->VirtualAddress,bytes.data()+section->PointerToRawData,section->SizeOfRawData);
            if(!std::memcmp(section->Name,".rdata\0",7)){begin=data+section->VirtualAddress;length=section->Misc.VirtualSize;}
        }
        const auto& reloc=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
        const auto delta=reinterpret_cast<UINT_PTR>(data)-nt->OptionalHeader.ImageBase;
        for(std::size_t offset=0;offset<reloc.Size;) {
            const auto* block=reinterpret_cast<IMAGE_BASE_RELOCATION*>(data+reloc.VirtualAddress+offset);
            if(block->SizeOfBlock<sizeof(*block))throw std::runtime_error("relocation");
            const auto* item=reinterpret_cast<const WORD*>(block+1);
            const auto count=(block->SizeOfBlock-sizeof(*block))/sizeof(WORD);
            for(std::size_t i=0;i<count;++i)if(item[i]>>12==IMAGE_REL_BASED_DIR64)
                *reinterpret_cast<UINT_PTR*>(data+block->VirtualAddress+(item[i]&4095))+=delta;
            offset+=block->SizeOfBlock;
        }
        DWORD old{};if(!VirtualProtect(data,nt->OptionalHeader.SizeOfImage,PAGE_READONLY,&old))throw std::runtime_error("protection");
    }
    File* Find(std::string_view name) {
        for(std::size_t i=0;i+sizeof(File)<=length;i+=8) {
            auto* file=reinterpret_cast<File*>(begin+i);
            const auto pointer=reinterpret_cast<UINT_PTR>(file->name),base=reinterpret_cast<UINT_PTR>(begin);
            if(file->names==name.size()&&pointer>=base&&pointer<=base+length-name.size()&&
                    !std::memcmp(file->name,name.data(),name.size()))return file;
        }
        throw std::runtime_error("file-not-found");
    }
};
void Write(void* pointer,const void* bytes,std::size_t size) {
    DWORD old{},ignored{};
    if(!VirtualProtect(pointer,size,PAGE_READWRITE,&old))throw std::runtime_error("write");
    std::memcpy(pointer,bytes,size);
    if(!VirtualProtect(pointer,size,old,&ignored))throw std::runtime_error("restore");
}
void Require(bool value,const char* reason){if(!value)throw std::runtime_error(reason);}
}
int wmain(int argc,wchar_t** argv) {
    if(argc!=5)return 1;
    try {
        const auto library=LoadLibraryExW(argv[2],nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        Require(library!=nullptr,"entry-load");
        using Probe=int(*)();const auto probe=reinterpret_cast<Probe>(GetProcAddress(library,"heif_get_version_number_major"));
        Require(probe&&probe()==0&&!GetModuleHandleW(L"hongguo-rtx-sdk.dll"),"reject-foreign-host");
        Image image(argv[1]);auto* html=image.Find("frontend/dist/index.html");
        std::string entry,reason;std::size_t at{};
        Require(HgRtxFrontendEntry(std::string(html->data,html->size),entry,at,reason),"original-html-entry");
        auto* script=image.Find("frontend/dist/"+entry);
        const File original_html=*html,original_script=*script;
        const std::wstring mode=argv[3];
        if(mode==L"ambiguous") {
            File* empty{};
            for(std::size_t i=0;i+sizeof(File)<=image.length;i+=8)
                if(std::all_of(image.begin+i,image.begin+i+sizeof(File),[](BYTE c){return c==0;})){empty=reinterpret_cast<File*>(image.begin+i);break;}
            Require(empty!=nullptr,"empty-slot");Write(empty,html,sizeof(File));
        }else if(mode==L"semantic") {
            const std::string_view code(script->data,script->size);const auto key=code.find("hgplayer.player.prefs");
            Require(key!=std::string_view::npos,"storage-key");const char changed='!';Write(const_cast<char*>(script->data)+key,&changed,1);
        }else if(mode==L"pointer") {
            const char* bad=reinterpret_cast<const char*>(1);Write(&script->data,&bad,sizeof(bad));
        }else if(mode==L"recipe") {
            const auto resource=FindResourceW(nullptr,MAKEINTRESOURCEW(201),RT_RCDATA);
            auto* bytes=static_cast<BYTE*>(LockResource(LoadResource(nullptr,resource)));
            const BYTE changed=*bytes^1;Write(bytes,&changed,1);
        }
        const File before_html=*html,before_script=*script;
        const auto result=HgRtxPatchAssets(reinterpret_cast<HMODULE>(image.data),GetModuleHandleW(nullptr));
        if(mode!=L"success") {
            Require(result!=ERROR_SUCCESS,"bad-input-accepted");
            Require(!std::memcmp(html,&before_html,sizeof(File))&&!std::memcmp(script,&before_script,sizeof(File)),"partial-mutation");
            std::cout<<"PASS rejection and original descriptors preserved, result="<<result<<std::endl;return 0;
        }
        Require(result==ERROR_SUCCESS,"adaptation-failed");
        Require(html->data!=original_html.data&&script->data!=original_script.data,"missing-replacement");
        const std::filesystem::path prefix=argv[4];
        std::ofstream(prefix.wstring()+L".html",std::ios::binary).write(html->data,html->size);
        std::ofstream(prefix.wstring()+L".mjs",std::ios::binary).write(script->data,script->size);
        for(const auto* pointer:{static_cast<const void*>(html),static_cast<const void*>(script),static_cast<const void*>(html->data),static_cast<const void*>(script->data)}) {
            MEMORY_BASIC_INFORMATION info{};Require(VirtualQuery(pointer,&info,sizeof(info))&&info.Protect==PAGE_READONLY,"read-only-lifetime");
        }
        Require(HgRtxPatchAssets(reinterpret_cast<HMODULE>(image.data),GetModuleHandleW(nullptr))!=ERROR_SUCCESS,"duplicate-patch-accepted");
        std::cout<<"PASS adaptive asset transaction, protected lifetime, duplicate rejection, foreign-host guard"<<std::endl;
        return 0;
    }catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<std::endl;return 1;}
}
