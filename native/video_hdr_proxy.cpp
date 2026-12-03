#include "video_hdr_proxy.h"
#include "dlss_shaders.h"
#include <d3dcompiler.h>

using Microsoft::WRL::ComPtr;
namespace {
HRESULT Compile(ID3D11Device* device, const char* entry, ComPtr<ID3D11ComputeShader>& shader) {
    ComPtr<ID3DBlob> code, errors;
    const HRESULT result = D3DCompile(kHgDlssShaders, sizeof(kHgDlssShaders) - 1, "hongguo-hdr-proxy",
        nullptr, nullptr, entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(result)) {
        if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
        return result;
    }
    return device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader);
}
} // namespace

HRESULT HgHdrProxy::Ensure(ID3D11DeviceContext* context) {
    if (sampler_) return S_OK;
    context->GetDevice(&device_);
    HRESULT hr = Compile(device_.Get(), "ProxyHdr", encode_);
    if (SUCCEEDED(hr)) hr = Compile(device_.Get(), "CompositeHdr", composite_);
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = 16;
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (SUCCEEDED(hr)) hr = device_->CreateBuffer(&buffer, nullptr, &constants_);
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    if (SUCCEEDED(hr)) hr = device_->CreateSamplerState(&sampler, &sampler_);
    return hr;
}

void HgHdrProxy::Run(ID3D11DeviceContext* context, ID3D11ComputeShader* shader,
        ID3D11ShaderResourceView* const* inputs, ID3D11UnorderedAccessView* output,
        UINT width, UINT height, float peak_nits) {
    const struct { UINT width, height, unused; float peak; } values{width, height, 0, peak_nits};
    context->UpdateSubresource(constants_.Get(), 0, nullptr, &values, 0, 0);
    ID3D11Buffer* cb = constants_.Get();
    ID3D11SamplerState* sampler = sampler_.Get();
    context->CSSetConstantBuffers(0, 1, &cb);
    context->CSSetSamplers(0, 1, &sampler);
    context->CSSetShaderResources(0, 3, inputs);
    context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
    context->CSSetShader(shader, nullptr, 0);
    context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    ID3D11ShaderResourceView* no_inputs[3]{};
    ID3D11UnorderedAccessView* no_output{};
    context->CSSetShaderResources(0, 3, no_inputs);
    context->CSSetUnorderedAccessViews(0, 1, &no_output, nullptr);
    context->CSSetShader(nullptr, nullptr, 0);
}

HRESULT HgHdrProxy::Encode(ID3D11DeviceContext* context, ID3D11Texture2D* hdr,
        ID3D11Texture2D* proxy, float peak_nits) {
    HRESULT hr = Ensure(context);
    if (SUCCEEDED(hr) && hdr_.Get() != hdr) {
        hr = device_->CreateShaderResourceView(hdr, nullptr, &hdr_view_);
        hdr_ = SUCCEEDED(hr) ? hdr : nullptr;
    }
    if (SUCCEEDED(hr) && proxy_.Get() != proxy) {
        hr = device_->CreateUnorderedAccessView(proxy, nullptr, &proxy_uav_);
        if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(proxy, nullptr, &proxy_view_);
        proxy_ = SUCCEEDED(hr) ? proxy : nullptr;
    }
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC desc{};
    proxy->GetDesc(&desc);
    ID3D11ShaderResourceView* inputs[]{hdr_view_.Get(), nullptr, nullptr};
    Run(context, encode_.Get(), inputs, proxy_uav_.Get(), desc.Width, desc.Height, peak_nits);
    return S_OK;
}

HRESULT HgHdrProxy::Composite(ID3D11DeviceContext* context, ID3D11Texture2D* hdr,
        ID3D11Texture2D* proxy, ID3D11Texture2D* enhanced, ID3D11Texture2D* output, float peak_nits) {
    if (hdr_.Get() != hdr || proxy_.Get() != proxy) return E_UNEXPECTED;
    HRESULT hr = S_OK;
    if (enhanced_.Get() != enhanced) {
        hr = device_->CreateShaderResourceView(enhanced, nullptr, &enhanced_view_);
        enhanced_ = SUCCEEDED(hr) ? enhanced : nullptr;
    }
    if (SUCCEEDED(hr) && output_.Get() != output) {
        hr = device_->CreateUnorderedAccessView(output, nullptr, &output_uav_);
        output_ = SUCCEEDED(hr) ? output : nullptr;
    }
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC desc{};
    output->GetDesc(&desc);
    ID3D11ShaderResourceView* inputs[]{hdr_view_.Get(), proxy_view_.Get(), enhanced_view_.Get()};
    Run(context, composite_.Get(), inputs, output_uav_.Get(), desc.Width, desc.Height, peak_nits);
    return S_OK;
}
