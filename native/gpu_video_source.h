#pragma once
#include <d3d11.h>
#include <wrl/client.h>
#include <memory>
#include <string>
#include <string_view>

// The original player remains the audio/playback clock. Its local media proxy
// is decoded to DXGI surfaces on the same adapter as the enhancement graph.
// No decoded pixels cross the WebView2/CPU boundary on this path.
class HgGpuVideoSource {
public:
    explicit HgGpuVideoSource(std::wstring url);
    ~HgGpuVideoSource();
    HgGpuVideoSource(const HgGpuVideoSource&) = delete;
    HgGpuVideoSource& operator=(const HgGpuVideoSource&) = delete;

    static bool Accepts(std::wstring_view url) noexcept;
    // Called serially on the MTA frame worker. Keep the returned sample alive
    // until the graph's D3D11 fence retires its use of the decoder surface.
    HRESULT CopyFrame(ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* output, unsigned timestamp_ms,
        Microsoft::WRL::ComPtr<IUnknown>& lifetime);
    long TimestampDeltaUs() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
