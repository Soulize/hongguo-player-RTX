#pragma once
#include <d3d11.h>
#include <wrl/client.h>

// Run an SDR-only filter through an HDR10 stage. A bounded SDR proxy is only
// the filter input; its change is applied to the original linear HDR signal.
class HgHdrProxy {
public:
    HRESULT Encode(ID3D11DeviceContext* context, ID3D11Texture2D* hdr,
        ID3D11Texture2D* proxy, float peak_nits);
    HRESULT Composite(ID3D11DeviceContext* context, ID3D11Texture2D* hdr,
        ID3D11Texture2D* proxy, ID3D11Texture2D* enhanced,
        ID3D11Texture2D* output, float peak_nits);
private:
    HRESULT Ensure(ID3D11DeviceContext* context);
    void Run(ID3D11DeviceContext* context, ID3D11ComputeShader* shader,
        ID3D11ShaderResourceView* const* inputs, ID3D11UnorderedAccessView* output,
        UINT width, UINT height, float peak_nits);
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> encode_, composite_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> hdr_, proxy_, enhanced_, output_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> hdr_view_, proxy_view_, enhanced_view_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> proxy_uav_, output_uav_;
};
