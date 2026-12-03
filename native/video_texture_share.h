#pragma once
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

inline constexpr UINT kHgVideoSharedTextureFlags =
    D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

inline HRESULT HgVideoCreateShareableTexture(ID3D11Device* device, D3D11_TEXTURE2D_DESC desc,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& output) {
    desc.MiscFlags |= kHgVideoSharedTextureFlags;
    auto hr = device->CreateTexture2D(&desc, nullptr, &output);
    // Preserve support for devices that cannot share this particular format
    // or bind-flag combination. The consumer will use its existing copy.
    if (FAILED(hr)) {
        desc.MiscFlags &= ~kHgVideoSharedTextureFlags;
        hr = device->CreateTexture2D(&desc, nullptr, &output);
    }
    return hr;
}

// D3D12CreateDevice returns the process's existing device for an adapter.
// Cache its resource view on the D3D11 texture itself: only the first consumer
// calls CreateSharedHandle, and NR, AMDOF and XeSS can reuse the same view.
// Each caller uses the video render thread and fences its own GPU submissions.
inline HRESULT HgVideoOpenSharedTexture(ID3D12Device* device, ID3D11Texture2D* texture,
        Microsoft::WRL::ComPtr<ID3D12Resource>& output) {
    using Microsoft::WRL::ComPtr;
    static constexpr GUID key{0x0b9d49fd, 0x2aae, 0x4284, {0xbe, 0xe0, 0x65, 0x91, 0xa6, 0x58, 0x81, 0xa3}};
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if ((desc.MiscFlags & kHgVideoSharedTextureFlags) != kHgVideoSharedTextureFlags) return E_NOINTERFACE;

    ComPtr<ID3D12Resource> view;
    UINT size = sizeof(ID3D12Resource*);
    const HRESULT cached = texture->GetPrivateData(key, &size, view.GetAddressOf());
    if (SUCCEEDED(cached)) {
        if (size != sizeof(ID3D12Resource*) || !view) return E_UNEXPECTED;
        ComPtr<ID3D12Device> owner;
        const HRESULT hr = view->GetDevice(IID_PPV_ARGS(&owner));
        if (FAILED(hr)) return hr;
        if (owner.Get() != device) return E_INVALIDARG;
    } else {
        if (cached != DXGI_ERROR_NOT_FOUND) return cached;
        ComPtr<IDXGIResource1> resource;
        HRESULT hr = texture->QueryInterface(IID_PPV_ARGS(&resource));
        HANDLE handle{};
        if (SUCCEEDED(hr)) hr = resource->CreateSharedHandle(nullptr,
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
        if (SUCCEEDED(hr)) hr = device->OpenSharedHandle(handle, IID_PPV_ARGS(&view));
        if (handle) CloseHandle(handle);
        if (SUCCEEDED(hr)) hr = texture->SetPrivateDataInterface(key, view.Get());
        if (FAILED(hr)) return hr;
    }
    output = view;
    return S_OK;
}
