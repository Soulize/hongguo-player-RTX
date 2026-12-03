#include "frame_guidance.h"
#include "video_d3d12.h"
#include "video_hdr_proxy.h"
#include "vsr_shared.h"
#include "dlss_shaders.h"
#include <d3dcompiler.h>
#include <ffx_dx12.h>
#include <ffx_opticalflow.h>
#include <algorithm>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
constexpr char kDensify[] = R"hlsl(
Texture2D<int2> Flow : register(t0);
RWTexture2D<float2> Motion : register(u0);
cbuffer Config : register(b0) { uint Width, Height, SparseWidth, SparseHeight; };
int2 Load(int2 p) { return Flow.Load(int3(clamp(p,0,int2(SparseWidth,SparseHeight)-1),0)); }
[numthreads(8,8,1)] void Main(uint3 p : SV_DispatchThreadID) {
    if (p.x>=Width || p.y>=Height) return;
    float2 q=(float2(p.xy)+.5)/8-.5, f=frac(q);
    int2 a=int2(floor(q));
    Motion[p.xy]=lerp(lerp(float2(Load(a)),float2(Load(a+int2(1,0))),f.x),
        lerp(float2(Load(a+int2(0,1))),float2(Load(a+1)),f.x),f.y);
})hlsl";
HRESULT Compile(ID3D11Device* device, const char* source, SIZE_T size, const char* entry,
        ComPtr<ID3D11ComputeShader>& shader) {
    ComPtr<ID3DBlob> code, errors;
    HRESULT hr = D3DCompile(source, size, "hongguo-frame-guidance", nullptr, nullptr, entry,
        "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) { if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer())); return hr; }
    return device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader);
}
HRESULT FfxResult(FfxErrorCode result) { return result == FFX_OK ? S_OK : E_FAIL; }
}

struct HgFrameGuidance::Impl {
    HgVideoDx12 gpu;
    HgHdrProxy proxy;
    ComPtr<ID3D11Texture2D> input, previous, motion, depth, sparse;
    ComPtr<ID3D12Resource> input12, sparse12, scd12;
    ComPtr<ID3D11ShaderResourceView> input_srv, previous_srv, sparse_srv;
    ComPtr<ID3D11UnorderedAccessView> motion_uav, depth_uav;
    ComPtr<ID3D11ComputeShader> quick_shader, densify_shader;
    ComPtr<ID3D11Buffer> constants;
    FfxOpticalflowContext optical_flow{};
    std::vector<std::uint8_t> scratch;
    UINT width{}, height{}, sparse_width{}, sparse_height{};
    LONG epoch{}, source{-1};
    bool history{}, amd_created{}, previous_enabled{};
    std::uint32_t last_timestamp{};
    ComPtr<ID3D11Texture2D> cached_color;
    HgVideoTiming cached_timing{};
    LONG cached_source{}, cached_epoch{};
    bool cached_enabled{}, cached_reset{};
    // A D3D12 dispatch can still refer to an external D3D11 texture after
    // the host has swapped its targets. Hold the last direct input until the
    // AMDOF allocator fence, independently of the per-frame output cache.
    ComPtr<ID3D11Texture2D> pending_color;
    ~Impl() { ReleaseAmd(); }
    void ReleaseAmd() {
        gpu.Wait();
        pending_color.Reset();
        if (amd_created) ffxOpticalflowContextDestroy(&optical_flow);
        amd_created = false; optical_flow = {}; scratch.clear();
        sparse.Reset(); sparse12.Reset(); scd12.Reset(); sparse_srv.Reset();
    }
    HRESULT Ensure(ID3D11Device* device, ID3D11DeviceContext* context, UINT w, UINT h) {
        if (input && previous && motion_uav && depth_uav && width == w && height == h) return S_OK;
        ReleaseAmd(); history = false; cached_color.Reset();
        HRESULT hr = gpu.Initialize(device, context);
        if (FAILED(hr)) return hr;
        width=w; height=h;
        input.Reset(); input12.Reset(); motion.Reset(); previous.Reset(); depth.Reset();
        input_srv.Reset(); previous_srv.Reset(); motion_uav.Reset(); depth_uav.Reset();
        hr = gpu.Texture(w,h,DXGI_FORMAT_R8G8B8A8_UNORM,input,input12);
        D3D11_TEXTURE2D_DESC d{};
        if (SUCCEEDED(hr)) {
            input->GetDesc(&d); d.MiscFlags=0; d.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            hr=device->CreateTexture2D(&d,nullptr,&previous);
        }
        d.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS;
        d.MiscFlags=kHgVideoSharedTextureFlags;
        d.Format=DXGI_FORMAT_R16G16_FLOAT;
        if (SUCCEEDED(hr)) hr=device->CreateTexture2D(&d,nullptr,&motion);
        d.MiscFlags=0; d.Format=DXGI_FORMAT_R32_FLOAT;
        if (SUCCEEDED(hr)) hr=device->CreateTexture2D(&d,nullptr,&depth);
        if (SUCCEEDED(hr)) hr=device->CreateShaderResourceView(input.Get(),nullptr,&input_srv);
        if (SUCCEEDED(hr)) hr=device->CreateShaderResourceView(previous.Get(),nullptr,&previous_srv);
        if (SUCCEEDED(hr)) hr=device->CreateUnorderedAccessView(motion.Get(),nullptr,&motion_uav);
        if (SUCCEEDED(hr)) hr=device->CreateUnorderedAccessView(depth.Get(),nullptr,&depth_uav);
        if (SUCCEEDED(hr) && !quick_shader) hr=Compile(device,kHgDlssShaders,sizeof(kHgDlssShaders)-1,"Guidance",quick_shader);
        if (SUCCEEDED(hr) && !densify_shader) hr=Compile(device,kDensify,sizeof(kDensify)-1,"Main",densify_shader);
        D3D11_BUFFER_DESC cb{}; cb.ByteWidth=16; cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        if (SUCCEEDED(hr) && !constants) hr=device->CreateBuffer(&cb,nullptr,&constants);
        return hr;
    }
    HRESULT EnsureAmd() {
        if (amd_created && sparse12 && scd12 && sparse_srv) return S_OK;
        if (amd_created) ReleaseAmd();
        // FidelityFX uses a seven-level luminance pyramid (minimum 64 pixels).
        if (width<64 || height<64) return E_INVALIDARG;
        const auto size=ffxGetScratchMemorySizeDX12(FFX_OPTICALFLOW_CONTEXT_COUNT);
        scratch.resize(size);
        FfxOpticalflowContextDescription desc{};
        desc.resolution={width,height};
        auto result=ffxGetInterfaceDX12(&desc.backendInterface,ffxGetDeviceDX12(gpu.device12.Get()),
            scratch.data(),size,FFX_OPTICALFLOW_CONTEXT_COUNT);
        if (result!=FFX_OK) return FfxResult(result);
        result=ffxOpticalflowContextCreate(&optical_flow,&desc);
        if (result!=FFX_OK) return FfxResult(result);
        amd_created=true;
        FfxOpticalflowSharedResourceDescriptions resources{};
        result=ffxOpticalflowGetSharedResourceDescriptions(&optical_flow,&resources);
        if (result!=FFX_OK) return FfxResult(result);
        const auto& flow=resources.opticalFlowVector.resourceDescription;
        sparse_width=flow.width; sparse_height=flow.height;
        HRESULT hr=gpu.Texture(flow.width,flow.height,DXGI_FORMAT_R16G16_SINT,sparse,sparse12);
        if (SUCCEEDED(hr)) hr=gpu.device11->CreateShaderResourceView(sparse.Get(),nullptr,&sparse_srv);
        const auto& scd=resources.opticalFlowSCD.resourceDescription;
        D3D12_RESOURCE_DESC d{};
        d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width=scd.width; d.Height=scd.height;
        d.DepthOrArraySize=1; d.MipLevels=static_cast<UINT16>(std::max(scd.mipCount,1u));
        d.Format=ffxGetDX12FormatFromSurfaceFormat(static_cast<FfxApiSurfaceFormat>(scd.format));
        d.SampleDesc.Count=1; d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES heap{}; heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        if (SUCCEEDED(hr)) hr=gpu.device12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,
            D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&scd12));
        return hr;
    }
    void Unbind() {
        ID3D11ShaderResourceView* srvs[2]{}; ID3D11UnorderedAccessView* uavs[3]{};
        gpu.context11->CSSetShaderResources(0,2,srvs);
        gpu.context11->CSSetUnorderedAccessViews(0,3,uavs,nullptr);
        gpu.context11->CSSetShader(nullptr,nullptr,0);
    }
    HRESULT RunAmd(ID3D12Resource* color, ID3D11Texture2D* direct_color, bool reset) {
        HRESULT hr=EnsureAmd();
        if (SUCCEEDED(hr)) hr=gpu.Begin();
        if (FAILED(hr)) return hr;
        pending_color=direct_color;
        FfxOpticalflowDispatchDescription d{};
        d.commandList=ffxGetCommandListDX12(gpu.commands.Get());
        d.color=ffxGetResourceDX12(color,ffxGetResourceDescriptionDX12(color),
            L"Hongguo AMDOF input",FFX_API_RESOURCE_STATE_COMMON);
        d.opticalFlowVector=ffxGetResourceDX12(sparse12.Get(),
            ffxGetResourceDescriptionDX12(sparse12.Get(),FFX_API_RESOURCE_USAGE_UAV),L"Hongguo AMDOF flow",FFX_API_RESOURCE_STATE_COMMON);
        d.opticalFlowSCD=ffxGetResourceDX12(scd12.Get(),
            ffxGetResourceDescriptionDX12(scd12.Get(),FFX_API_RESOURCE_USAGE_UAV),L"Hongguo AMDOF scene cut",FFX_API_RESOURCE_STATE_COMMON);
        d.reset=reset; d.backbufferTransferFunction=FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        d.minMaxLuminance={0,1};
        hr=FfxResult(ffxOpticalflowContextDispatch(&optical_flow,&d));
        if (SUCCEEDED(hr)) hr=gpu.End();
        if (FAILED(hr)) return hr;
        if (reset) { const float zero[4]{}; gpu.context11->ClearUnorderedAccessViewFloat(motion_uav.Get(),zero); return S_OK; }
        const UINT cb[]{width,height,sparse_width,sparse_height};
        gpu.context11->UpdateSubresource(constants.Get(),0,nullptr,cb,0,0);
        auto* srv=sparse_srv.Get(); auto* uav=motion_uav.Get(); auto* buffer=constants.Get();
        gpu.context11->CSSetShaderResources(0,1,&srv);
        gpu.context11->CSSetUnorderedAccessViews(0,1,&uav,nullptr);
        gpu.context11->CSSetConstantBuffers(0,1,&buffer);
        gpu.context11->CSSetShader(densify_shader.Get(),nullptr,0);
        gpu.context11->Dispatch((width+7)/8,(height+7)/8,1);
        Unbind();
        return S_OK;
    }
    HRESULT Render(ID3D11Texture2D* color,HgVsrShared& shared,bool enabled,const HgVideoTiming& timing,
            ID3D11Texture2D** output,bool* reset) {
        const auto mode=InterlockedCompareExchange(&shared.motion_source,0,0);
        const auto current_epoch=InterlockedCompareExchange(&shared.history_epoch,0,0);
        const bool discontinuity=timing.timestamp_ms && last_timestamp &&
            (timing.timestamp_ms<=last_timestamp || timing.timestamp_ms-last_timestamp>500);
        *reset=!history || mode!=source || current_epoch!=epoch || enabled!=previous_enabled || discontinuity;
        source=mode; epoch=current_epoch; previous_enabled=enabled; last_timestamp=timing.timestamp_ms;
        D3D11_TEXTURE2D_DESC desc{}; color->GetDesc(&desc);
        if (desc.Format!=DXGI_FORMAT_R8G8B8A8_UNORM && desc.Format!=DXGI_FORMAT_R10G10B10A2_UNORM)
            return E_INVALIDARG;
        HRESULT hr=S_OK;
        ComPtr<ID3D12Resource> direct;
        if (enabled && mode==kHgMotionAmd && desc.Format==DXGI_FORMAT_R8G8B8A8_UNORM)
            HgVideoOpenSharedTexture(gpu.device12.Get(),color,direct);
        if (enabled && !direct) {
            if (desc.Format==DXGI_FORMAT_R10G10B10A2_UNORM)
                hr=proxy.Encode(gpu.context11.Get(),color,input.Get(),static_cast<float>(HgHdrReadParameters(shared).peak_nits));
            else gpu.context11->CopyResource(input.Get(),color);
        }
        if (FAILED(hr)) { history=false; return hr; }
        if (!enabled) {
            const float zero[4]{}; gpu.context11->ClearUnorderedAccessViewFloat(motion_uav.Get(),zero);
        } else if (mode==kHgMotionAmd) {
            hr=RunAmd(direct ? direct.Get():input12.Get(),direct ? color:nullptr,*reset);
        } else if (mode==kHgMotionQuick) {
            struct { UINT w,h,history; float peak; } cb{width,height,*reset ? 0u:1u,1000};
            gpu.context11->UpdateSubresource(constants.Get(),0,nullptr,&cb,0,0);
            ID3D11ShaderResourceView* srvs[]{input_srv.Get(),previous_srv.Get()};
            ID3D11UnorderedAccessView* uavs[]{nullptr,motion_uav.Get(),depth_uav.Get()};
            auto* buffer=constants.Get();
            gpu.context11->CSSetShaderResources(0,2,srvs);
            gpu.context11->CSSetUnorderedAccessViews(0,3,uavs,nullptr);
            gpu.context11->CSSetConstantBuffers(0,1,&buffer);
            gpu.context11->CSSetShader(quick_shader.Get(),nullptr,0);
            gpu.context11->Dispatch((width+63)/64,(height+63)/64,1);
            Unbind();
            // FidelityFX tracks its own history. Only Quick reads previous,
            // and a switch to Quick starts a new history in the reset above.
            gpu.context11->CopyResource(previous.Get(),input.Get());
        } else return E_INVALIDARG;
        if (FAILED(hr)) { history=false; return hr; }
        history=true; *output=motion.Get();
        if (*reset) InterlockedIncrement(&shared.motion_resets);
        return S_OK;
    }
};

HgFrameGuidance::HgFrameGuidance():impl_(std::make_unique<Impl>()) {}
HgFrameGuidance::~HgFrameGuidance()=default;
HRESULT HgFrameGuidance::Evaluate(ID3D11Device* device,ID3D11DeviceContext* context,
        ID3D11Texture2D* color,HgVsrShared& shared,bool enabled,const HgVideoTiming& timing,
        ID3D11Texture2D** motion,bool* reset) {
    if (!device || !context || !color || !motion || !reset) return E_POINTER;
    *motion=nullptr; *reset=true;
    D3D11_TEXTURE2D_DESC d{}; color->GetDesc(&d);
    InterlockedExchange(&shared.motion_width, static_cast<LONG>(d.Width));
    InterlockedExchange(&shared.motion_height, static_cast<LONG>(d.Height));
    HRESULT hr=impl_->Ensure(device,context,d.Width,d.Height);
    const auto mode=InterlockedCompareExchange(&shared.motion_source,0,0);
    const auto epoch=InterlockedCompareExchange(&shared.history_epoch,0,0);
    if (SUCCEEDED(hr) && (timing.source_frame || timing.timestamp_ms) && impl_->cached_color.Get()==color &&
            impl_->cached_timing.source_frame==timing.source_frame && impl_->cached_timing.timestamp_ms==timing.timestamp_ms &&
            impl_->cached_source==mode && impl_->cached_epoch==epoch && impl_->cached_enabled==enabled) {
        *motion=impl_->motion.Get(); *reset=impl_->cached_reset;
        InterlockedIncrement64(&shared.motion_cache_hits);
    } else if (SUCCEEDED(hr)) {
        impl_->cached_color.Reset();
        hr=impl_->Render(color,shared,enabled,timing,motion,reset);
        if (SUCCEEDED(hr)) {
            impl_->cached_color=color; impl_->cached_timing=timing; impl_->cached_source=mode;
            impl_->cached_epoch=epoch; impl_->cached_enabled=enabled; impl_->cached_reset=*reset;
            if (enabled) InterlockedIncrement64(&shared.motion_evaluations);
        }
    }
    InterlockedExchange(&shared.motion_result,hr);
    return hr;
}
