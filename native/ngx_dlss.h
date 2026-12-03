#pragma once
#include <d3d11.h>
#include <cstdint>
#include <memory>
#include "vsr_shared.h"
#include "frame_guidance.h"

bool HgDlssRuntimePresent();

class HgNgxDlss {
public:
    HgNgxDlss();
    ~HgNgxDlss();
    HgNgxDlss(const HgNgxDlss&) = delete;
    HgNgxDlss& operator=(const HgNgxDlss&) = delete;
    std::uint32_t Evaluate(ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* input, ID3D11Texture2D* output, HgVsrShared* shared,
        const HgVideoTiming& timing = {}, const HgVideoMotion* prepared_motion = nullptr);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
