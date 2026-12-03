#pragma once
#include <d3d11.h>
#include <cstdint>
#include <memory>
#include "vsr_shared.h"

class HgNgxHdr {
public:
    HgNgxHdr();
    ~HgNgxHdr();
    HgNgxHdr(const HgNgxHdr&) = delete;
    HgNgxHdr& operator=(const HgNgxHdr&) = delete;
    std::uint32_t Evaluate(ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* input, ID3D11Texture2D* output, HgVsrShared* shared);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
