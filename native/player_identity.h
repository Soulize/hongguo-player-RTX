#pragma once
#include <windows.h>
#include <string_view>

// Bind the loader to the actual application identity, not a release filename.
inline bool HgRtxIsPlayerImage(HMODULE image) noexcept {
    if(!image)return false;
    const auto resource=FindResourceW(image,MAKEINTRESOURCEW(1),RT_MANIFEST);
    if(!resource)return false;
    const auto size=SizeofResource(image,resource);
    const auto loaded=LoadResource(image,resource);
    const auto* data=static_cast<const char*>(loaded?LockResource(loaded):nullptr);
    if(!data||size>1024*1024)return false;
    const std::string_view manifest(data,size);
    return manifest.find("name=\"com.wails.hgplayer\"")!=std::string_view::npos||
        manifest.find("name='com.wails.hgplayer'")!=std::string_view::npos;
}
