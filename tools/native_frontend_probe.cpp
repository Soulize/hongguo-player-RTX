#include "rtx_frontend.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
std::string Read(const std::filesystem::path& file) {
    std::ifstream input(file,std::ios::binary);
    if(!input)throw std::runtime_error("input-missing");
    return {std::istreambuf_iterator<char>(input),std::istreambuf_iterator<char>()};
}
int wmain(int argc,wchar_t** argv) {
    if(argc!=5)return 1;
    try {
        const auto start=std::chrono::steady_clock::now();
        const std::filesystem::path recipe=argv[1], input=argv[2], output=argv[3], html=argv[4];
        const auto settings=Read(recipe/L"settings.txt"),quick=Read(recipe/L"quick.txt"),defaults=Read(recipe/L"defaults.txt");
        std::string entry,reason,patched;std::size_t insert{};HgRtxBindings bindings;
        if(!HgRtxFrontendEntry(Read(html),entry,insert,reason)||
                !HgRtxFrontendPatch(Read(input),{{},settings,quick,defaults},patched,bindings,reason)) {
            std::cout<<"REJECT "<<reason<<std::endl;return 2;
        }
        std::ofstream destination(output,std::ios::binary);destination.write(patched.data(),patched.size());
        const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
        std::cout<<"PASS entry="<<entry<<" prefs="<<bindings.prefs<<" element="<<bindings.element<<" ms="<<elapsed<<std::endl;
        return destination?0:1;
    }catch(const std::exception& e){std::cout<<"FAIL "<<e.what()<<std::endl;return 1;}
}
