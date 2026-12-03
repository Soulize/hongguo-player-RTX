#include "sdk_host.h"

#include <dxgi1_2.h>
#include <d3d11_4.h>
#include <wrl/client.h>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>
#include "ngx_vsr.h"
#include "ngx_hdr.h"
#include "ngx_dlss.h"
#include "nr_performance.h"
#include "xess_fg.h"
#include "nvfg.h"
#include "video_hdr_proxy.h"
#include "gpu_video_source.h"
#include "video_texture_share.h"

struct HgVideoReadback::Impl {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    Microsoft::WRL::ComPtr<ID3D11Fence> fence;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    Microsoft::WRL::ComPtr<IUnknown> input_lifetime;
    HANDLE event{};
    UINT64 value{};
    HgVsrFrameResponse response{};
    HgVsrShared* shared{};
    std::uint32_t order{};
    bool pending{};
    ~Impl() {
        if (pending && event && fence && fence->GetCompletedValue() < value) WaitForSingleObject(event, 45000);
        if (event) CloseHandle(event);
    }
};

HgVideoReadback::HgVideoReadback() : impl(std::make_unique<Impl>()) {}
HgVideoReadback::~HgVideoReadback() = default;
HANDLE HgVideoReadback::ReadyEvent() const noexcept { return impl->pending ? impl->event : nullptr; }

namespace {
using Microsoft::WRL::ComPtr;
constexpr UINT kPixelBytes = 4;
constexpr std::uint32_t kNgxSuccess = 1;

bool ValidDimension(std::uint32_t input, std::uint32_t output) {
    return input && output <= kHgVsrFrameMaxDimension && output >= input && output <= 4 * input;
}

struct HostRenderer {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> source;
    ComPtr<ID3D11DeviceContext4> context4;
    ComPtr<ID3D11Fence> readback_fence;
    UINT64 readback_value{};
    std::array<ComPtr<ID3D11Texture2D>, 3> targets;
    std::vector<ComPtr<IUnknown>> unretired_inputs;
    HgVideoPlan plan;
    HgNgxVsr vsr;
    HgNgxHdr hdr;
    HgNgxDlss dlss;
    HgNrProcessor nr;
    HgFrameGuidance source_guidance;
    HgXessFg fg;
    HgNvFg nvfg;
    LONG fg_backend{-1};
    HgHdrProxy vsr_hdr_proxy;
    ComPtr<ID3D11Texture2D> vsr_proxy_input, vsr_proxy_output;
    std::uint32_t effects{};
    std::uint32_t pipeline_order{};
    UINT input_width{}, input_height{}, output_width{}, output_height{};

    HRESULT EnsureDevice() {
        if (device) return S_OK;
        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
        if (FAILED(hr)) return hr;
        HRESULT creation_error = DXGI_ERROR_NOT_FOUND;
        for (UINT index = 0;; ++index) {
            ComPtr<IDXGIAdapter1> adapter;
            hr = factory->EnumAdapters1(index, adapter.GetAddressOf());
            if (hr == DXGI_ERROR_NOT_FOUND) return creation_error;
            if (FAILED(hr)) return hr;
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc)) || desc.VendorId != 0x10de ||
                    (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
            ComPtr<ID3D11Device> candidate;
            ComPtr<ID3D11DeviceContext> immediate;
            creation_error = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, candidate.GetAddressOf(), nullptr,
                immediate.GetAddressOf());
            if (SUCCEEDED(creation_error)) {
                ComPtr<ID3D11Device5> device5;
                ComPtr<ID3D11DeviceContext4> immediate4;
                ComPtr<ID3D11Fence> fence;
                creation_error = candidate.As(&device5);
                if (SUCCEEDED(creation_error)) creation_error = immediate.As(&immediate4);
                if (SUCCEEDED(creation_error)) creation_error = device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
                if (FAILED(creation_error)) continue;
                device = std::move(candidate);
                context = std::move(immediate);
                context4 = std::move(immediate4);
                readback_fence = std::move(fence);
                return S_OK;
            }
        }
    }

    HRESULT EnsureTextures(const HgVsrFrameRequest& request) {
        if (source && input_width == request.input_width && input_height == request.input_height &&
                output_width == request.output_width && output_height == request.output_height &&
                effects == request.effects && pipeline_order == request.pipeline_order) return S_OK;
        HgVideoPlan next_plan;
        if (!HgVideoMakePlan(request.effects, request.pipeline_order, request.input_width, request.input_height,
                request.output_width, request.output_height, next_plan)) return E_INVALIDARG;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = request.input_width;
        desc.Height = request.input_height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        ComPtr<ID3D11Texture2D> next_source;
        std::array<ComPtr<ID3D11Texture2D>, 3> next_targets;
        HRESULT hr = HgVideoCreateShareableTexture(device.Get(), desc, next_source);
        if (FAILED(hr)) return hr;
        for (std::uint32_t index = 0; index < next_plan.count; ++index) {
            const auto& stage = next_plan.stages[index];
            desc.Width = stage.width;
            desc.Height = stage.height;
            desc.Format = stage.hdr ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
            hr = HgVideoCreateShareableTexture(device.Get(), desc, next_targets[index]);
            if (FAILED(hr)) return hr;
        }
        source = std::move(next_source);
        targets = std::move(next_targets);
        plan = next_plan;
        input_width = request.input_width;
        input_height = request.input_height;
        output_width = request.output_width;
        output_height = request.output_height;
        effects = request.effects;
        pipeline_order = request.pipeline_order;
        return S_OK;
    }

    std::uint32_t EvaluateVsr(ID3D11Texture2D* input, ID3D11Texture2D* output, HgVsrShared* shared) {
        D3D11_TEXTURE2D_DESC source_desc{}, output_desc{};
        input->GetDesc(&source_desc);
        if (source_desc.Format != DXGI_FORMAT_R10G10B10A2_UNORM)
            return vsr.Evaluate(device.Get(), context.Get(), input, output, shared);
        output->GetDesc(&output_desc);
        const auto ensure_proxy = [&](D3D11_TEXTURE2D_DESC desc, ComPtr<ID3D11Texture2D>& texture) {
            D3D11_TEXTURE2D_DESC existing{};
            if (texture) texture->GetDesc(&existing);
            if (existing.Width == desc.Width && existing.Height == desc.Height) return S_OK;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            return device->CreateTexture2D(&desc, nullptr, &texture);
        };
        HRESULT hr = ensure_proxy(source_desc, vsr_proxy_input);
        if (SUCCEEDED(hr)) hr = ensure_proxy(output_desc, vsr_proxy_output);
        const auto peak = static_cast<float>(HgHdrReadParameters(*shared).peak_nits);
        if (SUCCEEDED(hr)) hr = vsr_hdr_proxy.Encode(context.Get(), input, vsr_proxy_input.Get(), peak);
        if (FAILED(hr)) return static_cast<std::uint32_t>(hr);
        const auto result = vsr.Evaluate(device.Get(), context.Get(), vsr_proxy_input.Get(), vsr_proxy_output.Get(), shared);
        if (result != kNgxSuccess) return result;
        hr = vsr_hdr_proxy.Composite(context.Get(), input, vsr_proxy_input.Get(), vsr_proxy_output.Get(), output, peak);
        return SUCCEEDED(hr) ? kNgxSuccess : static_cast<std::uint32_t>(hr);
    }

    HRESULT Render(const HgVsrFrameRequest& request, const unsigned char* rgba,
            HgVideoReadback::Impl& readback, HgVsrShared* shared, HgVideoFrameFailure* failure, const HgVideoTiming& timing, bool native_ack_only,
            HgGpuVideoSource* gpu_source = nullptr, HRESULT* input_error = nullptr) {
        if (readback.pending) return E_PENDING;
        HRESULT hr = EnsureDevice();
        if (FAILED(hr)) return hr;
        hr = EnsureTextures(request);
        if (FAILED(hr)) return hr;
        if (gpu_source) {
            hr = gpu_source->CopyFrame(device.Get(), context.Get(), source.Get(), timing.timestamp_ms, readback.input_lifetime);
            InterlockedExchange(&shared->gpu_input_result, hr);
            if (FAILED(hr)) {
                if (input_error) *input_error = hr;
                InterlockedIncrement64(&shared->gpu_input_failures);
                return hr;
            }
            InterlockedExchange(&shared->gpu_input_delta_us, gpu_source->TimestampDeltaUs());
            InterlockedExchange(&shared->gpu_input_active, 1);
            InterlockedIncrement64(&shared->gpu_input_frames);
        } else {
            readback.input_lifetime.Reset();
            context->UpdateSubresource(source.Get(), 0, nullptr, rgba, input_width * kPixelBytes, 0);
            InterlockedExchange(&shared->gpu_input_active, 0);
        }
        ID3D11Texture2D* processed = source.Get();
        // Both NR and XeSS consume one shared flow computed at this point in
        // the image chain. NR-first retains the original decoded texture;
        // VSR-first retains the VSR output, before NR or HDR modify the image.
        ID3D11Texture2D* motion_input = source.Get();
        InterlockedExchange(&shared->motion_after_vsr, 0);
        for (std::uint32_t index = 0; index < plan.count; ++index) {
            auto* target = targets[index].Get();
            std::uint32_t result{};
            switch (plan.stages[index].effect) {
            case kHgVsrEffect: result = EvaluateVsr(processed, target, shared); break;
            case kHgHdrEffect: result = hdr.Evaluate(device.Get(), context.Get(), processed, target, shared); break;
            case kHgDlssEffect: result = nr.Evaluate(dlss,device.Get(),context.Get(),processed,target,motion_input,*shared,timing,source_guidance); break;
            default: return E_INVALIDARG;
            }
            if (result != kNgxSuccess) {
                if (failure) *failure = {plan.stages[index].effect, result};
                return E_FAIL;
            }
            if (plan.stages[index].effect == kHgVsrEffect && request.pipeline_order == kHgVideoVsrFirstOrder) {
                motion_input = target;
                InterlockedExchange(&shared->motion_after_vsr, 1);
            }
            processed = target;
        }
        if (request.effects & kHgXessFgEffect) {
            const auto backend=InterlockedCompareExchange(&shared->fg_backend,0,0);
            if (backend!=fg_backend) { fg.Release(shared); nvfg.Suspend(); fg_backend=backend; }
            hr = backend==kHgFgNvidia ? nvfg.Present(device.Get(),context.Get(),processed,*shared,timing) :
                fg.Present(device.Get(), context.Get(), processed, motion_input, *shared, timing, &source_guidance);
            if (FAILED(hr)) {
                if (failure) *failure = {kHgXessFgEffect, static_cast<std::uint32_t>(hr)};
                return hr;
            }
        } else { fg.Suspend(shared); nvfg.Suspend(); }

        const bool native_only=native_ack_only && (effects & kHgXessFgEffect);
        const auto format = native_only ? kHgVsrNativeSurface : (effects & kHgHdrEffect) ? kHgVsrHdrRgb10 : kHgVsrRgba8;
        const HgVsrFrameResponse response{kHgVsrFrameMagic, kHgVsrFrameVersion, output_width, output_height,
            format, effects};
        D3D11_TEXTURE2D_DESC desc{}, previous{};
        processed->GetDesc(&desc);
        if (readback.staging) readback.staging->GetDesc(&previous);
        if (!native_only && (!readback.staging || desc.Width != previous.Width || desc.Height != previous.Height || desc.Format != previous.Format)) {
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = desc.MiscFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            hr = device->CreateTexture2D(&desc, nullptr, &readback.staging);
            if (FAILED(hr)) return hr;
        }
        if (!readback.event) readback.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!readback.event) return HRESULT_FROM_WIN32(GetLastError());
        ResetEvent(readback.event);
        readback.response = response;
        readback.shared = shared;
        readback.order = request.pipeline_order;
        readback.context = context;
        readback.fence = readback_fence;
        readback.value = ++readback_value;
        if (!native_only) context->CopyResource(readback.staging.Get(), processed);
        hr = context4->Signal(readback_fence.Get(), readback.value);
        context->Flush();
        if (SUCCEEDED(hr)) {
            readback.pending = true;
            hr = readback_fence->SetEventOnCompletion(readback.value, readback.event);
            if (FAILED(hr)) readback.pending = false; // No registered event to wait on during cleanup.
        }
        return hr;
    }
};

std::mutex g_renderer_mutex;
// The host proxy lives until process exit. Do not release SDK/D3D resources
// in a static destructor during DLL detach under the Windows loader lock.
HostRenderer* g_renderer{};

bool FrameLayout(const HgVsrFrameRequest& request, HgVsrShared* shared, std::size_t& response_bytes) {
    if (!shared || request.magic != kHgVsrFrameMagic || request.version != kHgVsrFrameVersion ||
            !HgVsrValidEffects(request.effects) || !HgVideoValidOrder(request.pipeline_order) ||
            (!(request.effects & kHgVsrEffect) && (request.input_width != request.output_width ||
                request.input_height != request.output_height)) ||
            !ValidDimension(request.input_width, request.output_width) ||
            !ValidDimension(request.input_height, request.output_height)) return false;
    response_bytes = sizeof(HgVsrFrameResponse) +
        std::size_t{request.output_width} * request.output_height * kPixelBytes;
    return true;
}
bool FrameSize(const HgVsrFrameRequest& request, const unsigned char* rgba, std::size_t bytes,
        HgVsrShared* shared, std::size_t& response_bytes) {
    return rgba && FrameLayout(request, shared, response_bytes) &&
        bytes == std::size_t{request.input_width} * request.input_height * kPixelBytes;
}
} // namespace

HRESULT HgVsrEnqueueFrame(const HgVsrFrameRequest& request, const unsigned char* rgba, std::size_t bytes,
        HgVsrShared* shared, HgVideoReadback& readback, HgVideoFrameFailure* failure, const HgVideoTiming& timing, bool native_ack_only) {
    if (failure) *failure = {};
    std::size_t response_bytes{};
    if (!FrameSize(request, rgba, bytes, shared, response_bytes)) return E_INVALIDARG;
    try {
        std::lock_guard lock(g_renderer_mutex);
        if (!g_renderer) g_renderer = new HostRenderer;
        return g_renderer->Render(request, rgba, *readback.impl, shared, failure, timing, native_ack_only);
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT HgVsrEnqueueGpuFrame(const HgVsrFrameRequest& request, HgGpuVideoSource& source,
        HgVsrShared* shared, HgVideoReadback& readback, HgVideoFrameFailure* failure,
        const HgVideoTiming& timing, bool native_ack_only, HRESULT* input_error) {
    if (failure) *failure = {};
    if (input_error) *input_error = S_OK;
    std::size_t bytes{};
    if (!FrameLayout(request, shared, bytes)) return E_INVALIDARG;
    try {
        std::lock_guard lock(g_renderer_mutex);
        if (!g_renderer) g_renderer = new HostRenderer;
        const HRESULT hr = g_renderer->Render(request, nullptr, *readback.impl, shared, failure,
            timing, native_ack_only, &source, input_error);
        if (FAILED(hr) && readback.impl->input_lifetime) {
            // A failed downstream SDK may still have queued the decoder-surface
            // conversion. Retire it before releasing the sample to its pool.
            const auto value = ++g_renderer->readback_value;
            bool retired = false;
            if (SUCCEEDED(g_renderer->context4->Signal(g_renderer->readback_fence.Get(), value))) {
                HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                g_renderer->context->Flush();
                if (event) {
                    if (SUCCEEDED(g_renderer->readback_fence->SetEventOnCompletion(value, event)))
                        retired = WaitForSingleObject(event, 45000) == WAIT_OBJECT_0;
                    CloseHandle(event);
                }
            }
            if (retired) readback.impl->input_lifetime.Reset();
            else g_renderer->unretired_inputs.push_back(std::move(readback.impl->input_lifetime));
        }
        return hr;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT HgVsrFinishFrame(HgVideoReadback& ticket, unsigned char* output, std::size_t capacity, std::size_t* written) {
    if (!written) return E_POINTER;
    *written = 0;
    auto& readback = *ticket.impl;
    if (!output || !readback.pending) return E_INVALIDARG;
    const auto& response = readback.response;
    const std::size_t row_bytes = std::size_t{response.width} * kPixelBytes;
    const bool native_only=response.pixel_format==kHgVsrNativeSurface;
    const std::size_t size = sizeof(response) + (native_only ? 0 : row_bytes * response.height);
    if (capacity < size) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::lock_guard lock(g_renderer_mutex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    // The worker waits on ReadyEvent (or has already queued the next frame).
    const HRESULT hr = native_only ? S_OK : readback.context->Map(readback.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    readback.pending = false;
    if (FAILED(hr)) return hr;
    if (!native_only && (!mapped.pData || mapped.RowPitch < row_bytes)) {
        readback.context->Unmap(readback.staging.Get(), 0);
        return E_FAIL;
    }
    std::memcpy(output, &response, sizeof(response));
    const auto* rows = static_cast<const unsigned char*>(mapped.pData);
    auto* packed = output + sizeof(response);
    if (!native_only && mapped.RowPitch == row_bytes) std::memcpy(packed, rows, row_bytes * response.height);
    else if (!native_only) for (std::size_t row = 0; row < response.height; ++row)
        std::memcpy(packed + row * row_bytes, rows + row * mapped.RowPitch, row_bytes);
    if (!native_only) readback.context->Unmap(readback.staging.Get(), 0);
    readback.input_lifetime.Reset();
    *written = size;
    auto* shared = readback.shared;
    InterlockedIncrement64(&shared->sdk_frames);
    if (response.effects & kHgHdrEffect) InterlockedIncrement64(&shared->hdr_frames);
    if (response.effects & kHgDlssEffect) InterlockedIncrement64(&shared->dlss_frames);
    InterlockedExchange(&shared->last_pipeline_order, static_cast<LONG>(readback.order));
    InterlockedExchange64(&shared->last_tick, static_cast<LONG64>(GetTickCount64()));
    return S_OK;
}

HRESULT HgVsrCpuFrameToBuffer(const HgVsrFrameRequest& request,
        const unsigned char* rgba, std::size_t bytes, unsigned char* output, std::size_t capacity,
        HgVsrShared* shared, std::size_t* written, HgVideoFrameFailure* failure, const HgVideoTiming& timing) {
    if (failure) *failure = {};
    if (!written) return E_POINTER;
    *written = 0;
    std::size_t response_bytes{};
    if (!output || !FrameSize(request, rgba, bytes, shared, response_bytes)) return E_INVALIDARG;
    if (capacity < response_bytes) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    try {
        HgVideoReadback readback;
        const HRESULT hr = HgVsrEnqueueFrame(request, rgba, bytes, shared, readback, failure, timing);
        return SUCCEEDED(hr) ? HgVsrFinishFrame(readback, output, capacity, written) : hr;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT HgVsrCpuFrame(const HgVsrFrameRequest& request,
        const unsigned char* rgba, std::size_t bytes,
        std::vector<unsigned char>& output, HgVsrShared* shared) {
    output.clear();
    std::size_t response_bytes{};
    if (!FrameSize(request, rgba, bytes, shared, response_bytes)) return E_INVALIDARG;
    try {
        output.resize(response_bytes);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    std::size_t written{};
    const HRESULT hr = HgVsrCpuFrameToBuffer(request, rgba, bytes, output.data(), output.size(), shared, &written);
    if (FAILED(hr)) output.clear();
    return hr;
}
