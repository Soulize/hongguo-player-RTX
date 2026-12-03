#pragma once
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include "video_texture_share.h"

// A same-adapter D3D11/D3D12 handoff. All shared images return to COMMON
// before the other API consumes them. The fence also retires command allocators.
struct HgVideoDx12 {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11Device5> device11;
    Ptr<ID3D11DeviceContext4> context11;
    Ptr<ID3D12Device> device12;
    Ptr<ID3D12CommandQueue> queue;
    Ptr<ID3D12CommandAllocator> allocator;
    Ptr<ID3D12GraphicsCommandList> commands;
    Ptr<ID3D11Fence> fence11;
    Ptr<ID3D12Fence> fence12;
    HANDLE event{};
    UINT64 value{}, pending{};
    ~HgVideoDx12() { Wait(); if (event) CloseHandle(event); }

    HRESULT Initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
        if (commands && fence12 && event) return S_OK;
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&device11));
        if (SUCCEEDED(hr)) hr = context->QueryInterface(IID_PPV_ARGS(&context11));
        Ptr<IDXGIDevice> dxgi;
        Ptr<IDXGIAdapter> adapter;
        if (SUCCEEDED(hr)) hr = device->QueryInterface(IID_PPV_ARGS(&dxgi));
        if (SUCCEEDED(hr)) hr = dxgi->GetAdapter(&adapter);
        if (SUCCEEDED(hr)) hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12));
        D3D12_COMMAND_QUEUE_DESC desc{};
        if (SUCCEEDED(hr)) hr = device12->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue));
        if (SUCCEEDED(hr)) hr = device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
        if (SUCCEEDED(hr)) hr = device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator.Get(), nullptr, IID_PPV_ARGS(&commands));
        if (SUCCEEDED(hr)) hr = commands->Close();
        if (SUCCEEDED(hr)) hr = device11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence11));
        HANDLE handle{};
        if (SUCCEEDED(hr)) hr = fence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle);
        if (SUCCEEDED(hr)) hr = device12->OpenSharedHandle(handle, IID_PPV_ARGS(&fence12));
        if (handle) CloseHandle(handle);
        if (SUCCEEDED(hr)) {
            event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event) hr = HRESULT_FROM_WIN32(GetLastError());
        }
        return hr;
    }
    HRESULT Wait() {
        if (!pending || !fence12) return S_OK;
        const auto completed = fence12->GetCompletedValue();
        if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        if (completed >= pending) return S_OK;
        HRESULT hr = fence12->SetEventOnCompletion(pending, event);
        if (SUCCEEDED(hr) && WaitForSingleObject(event, 10000) != WAIT_OBJECT_0)
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        return hr;
    }
    HRESULT Begin() {
        HRESULT hr = Wait();
        const auto input = ++value;
        if (SUCCEEDED(hr)) hr = context11->Signal(fence11.Get(), input);
        context11->Flush();
        if (SUCCEEDED(hr)) hr = queue->Wait(fence12.Get(), input);
        if (SUCCEEDED(hr)) hr = allocator->Reset();
        if (SUCCEEDED(hr)) hr = commands->Reset(allocator.Get(), nullptr);
        return hr;
    }
    HRESULT End() {
        HRESULT hr = commands->Close();
        if (FAILED(hr)) return hr;
        ID3D12CommandList* lists[]{commands.Get()};
        queue->ExecuteCommandLists(1, lists);
        return Retire();
    }
    HRESULT Retire() {
        pending = ++value;
        HRESULT hr = queue->Signal(fence12.Get(), pending);
        if (SUCCEEDED(hr)) hr = context11->Wait(fence11.Get(), pending);
        return hr;
    }
    HRESULT Share(ID3D11Texture2D* texture, Ptr<ID3D12Resource>& output) {
        return HgVideoOpenSharedTexture(device12.Get(), texture, output);
    }
    HRESULT Texture(UINT w, UINT h, DXGI_FORMAT format, Ptr<ID3D11Texture2D>& a, Ptr<ID3D12Resource>& b) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w; desc.Height = h; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = format;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        desc.MiscFlags = kHgVideoSharedTextureFlags;
        HRESULT hr = device11->CreateTexture2D(&desc, nullptr, &a);
        return SUCCEEDED(hr) ? Share(a.Get(), b) : hr;
    }
    static D3D12_RESOURCE_BARRIER Barrier(ID3D12Resource* resource,
            D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        return b;
    }
};
