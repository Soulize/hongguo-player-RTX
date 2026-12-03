#pragma once
#include <d3d11.h>
#include <cstdint>
#include <memory>
#include <string>
#include "vsr_shared.h"

// The VSR and TrueHDR feature instances share a single NGX initialization per device.
std::wstring HgNgxDirectory();
std::uint32_t HgNgxInitializeD3D11(ID3D11Device* device, const std::wstring& directory);

class HgNgxVsr {
public:
    HgNgxVsr();
    ~HgNgxVsr();
    HgNgxVsr(const HgNgxVsr&) = delete;
    HgNgxVsr& operator=(const HgNgxVsr&) = delete;
    std::uint32_t Evaluate(ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* input, ID3D11Texture2D* output, HgVsrShared* shared);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
