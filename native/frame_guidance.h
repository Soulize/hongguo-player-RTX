#pragma once
#include <d3d11.h>
#include <cstdint>
#include <memory>
struct HgVsrShared;

struct HgVideoTiming {
    std::uint32_t timestamp_ms{}, source_frame{};
    std::uint32_t rate_milli{1000};
};
struct HgVideoMotion {
    ID3D11Texture2D* texture{};
    bool reset{};
};

class HgFrameGuidance {
public:
    HgFrameGuidance();
    ~HgFrameGuidance();
    HRESULT Evaluate(ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* color, HgVsrShared& shared, bool enabled,
        const HgVideoTiming& timing, ID3D11Texture2D** motion, bool* reset);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
