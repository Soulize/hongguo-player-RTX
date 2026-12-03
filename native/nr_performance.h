// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "frame_guidance.h"
#include <memory>
class HgNgxDlss;
struct HgVsrShared;

class HgNrProcessor {
public:
    HgNrProcessor();
    ~HgNrProcessor();
    std::uint32_t Evaluate(HgNgxDlss& dlss, ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* input, ID3D11Texture2D* output, ID3D11Texture2D* motion_input,
        HgVsrShared& shared, const HgVideoTiming& timing, HgFrameGuidance& source_guidance);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
