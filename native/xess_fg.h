#pragma once
#include <d3d11.h>
#include <memory>
#include <string_view>
#include "frame_guidance.h"
struct HgVsrShared;

inline constexpr LONG kHgXessFgMaxMultiplier = 6;

bool HgXessFgRuntimePresent();
HWND HgXessFgCreateWindow(HWND parent, HgVsrShared* shared);
HRESULT HgXessFgViewport(HWND window, std::wstring_view layout);

class HgXessFg {
public:
    HgXessFg();
    ~HgXessFg();
    HRESULT Present(ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* color, ID3D11Texture2D* source, HgVsrShared& shared,
        const HgVideoTiming& timing, HgFrameGuidance* common_guidance = nullptr);
    void Suspend(HgVsrShared* shared = nullptr);
    void Release(HgVsrShared* shared = nullptr);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
