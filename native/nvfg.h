#pragma once
#include <d3d11.h>
#include <memory>
#include "frame_guidance.h"
struct HgVsrShared;

bool HgNvFgRuntimePresent();
class HgNvFg {
public:
    HgNvFg();
    ~HgNvFg();
    HRESULT Present(ID3D11Device*, ID3D11DeviceContext*, ID3D11Texture2D*,
        HgVsrShared&, const HgVideoTiming&);
    void Suspend();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
