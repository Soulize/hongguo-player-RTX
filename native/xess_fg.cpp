#include "xess_fg.h"
#include "ngx_vsr.h"
#include "vsr_shared.h"
#include "xess_mfg_compat.h"
#include "video_d3d12.h"
#include "video_latency.h"
#include <xell/xell_d3d12.h>
#include <xess_fg/xefg_swapchain_d3d12.h>
#include <array>
#include <algorithm>

namespace {
using Microsoft::WRL::ComPtr;
struct IntelApi {
    HMODULE fg{},ll{};
    bool retain_modules{};
#define HG_INTEL_FN(name) decltype(&name) name##Ptr{}
    HG_INTEL_FN(xefgSwapChainD3D12CreateContext);
    HG_INTEL_FN(xefgSwapChainD3D12InitFromSwapChainDesc);
    HG_INTEL_FN(xefgSwapChainD3D12GetSwapChainPtr);
    HG_INTEL_FN(xefgSwapChainD3D12TagFrameResource);
    HG_INTEL_FN(xefgSwapChainTagFrameConstants);
    HG_INTEL_FN(xefgSwapChainSetPresentId);
    HG_INTEL_FN(xefgSwapChainGetLastPresentStatus);
    HG_INTEL_FN(xefgSwapChainGetProperties);
    HG_INTEL_FN(xefgSwapChainSetEnabled);
    HG_INTEL_FN(xefgSwapChainSetLatencyReduction);
    HG_INTEL_FN(xefgSwapChainSetNumInterpolatedFrames);
    HG_INTEL_FN(xefgSwapChainDestroy);
    HG_INTEL_FN(xellD3D12CreateContext);
    HG_INTEL_FN(xellSetSleepMode);
    HG_INTEL_FN(xellAddMarkerData);
    HG_INTEL_FN(xellSleep);
    HG_INTEL_FN(xellDestroyContext);
#undef HG_INTEL_FN
    ~IntelApi() {
        if (retain_modules) return;
        if (fg) FreeLibrary(fg);
        if (ll) FreeLibrary(ll);
    }
    HRESULT Load() {
        const auto directory=HgNgxDirectory();
        if (directory.empty()) return E_UNEXPECTED;
        if (!ll) ll=LoadLibraryExW((directory+L"libxell.dll").c_str(),nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!fg) fg=LoadLibraryExW((directory+L"libxess_fg.dll").c_str(),nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!ll || !fg) return HRESULT_FROM_WIN32(GetLastError());
#define HG_LOAD(module,name) name##Ptr=reinterpret_cast<decltype(&name)>(GetProcAddress(module,#name)); if (!name##Ptr) return E_NOINTERFACE
        HG_LOAD(fg,xefgSwapChainD3D12CreateContext);
        HG_LOAD(fg,xefgSwapChainD3D12InitFromSwapChainDesc);
        HG_LOAD(fg,xefgSwapChainD3D12GetSwapChainPtr);
        HG_LOAD(fg,xefgSwapChainD3D12TagFrameResource);
        HG_LOAD(fg,xefgSwapChainTagFrameConstants);
        HG_LOAD(fg,xefgSwapChainSetPresentId);
        HG_LOAD(fg,xefgSwapChainGetLastPresentStatus);
        HG_LOAD(fg,xefgSwapChainGetProperties);
        HG_LOAD(fg,xefgSwapChainSetEnabled);
        HG_LOAD(fg,xefgSwapChainSetLatencyReduction);
        HG_LOAD(fg,xefgSwapChainSetNumInterpolatedFrames);
        HG_LOAD(fg,xefgSwapChainDestroy);
        HG_LOAD(ll,xellD3D12CreateContext);
        HG_LOAD(ll,xellSetSleepMode);
        HG_LOAD(ll,xellAddMarkerData);
        HG_LOAD(ll,xellSleep);
        HG_LOAD(ll,xellDestroyContext);
#undef HG_LOAD
        return S_OK;
    }
};
HRESULT XeResult(xefg_swapchain_result_t result,HgVsrShared& shared) {
    InterlockedExchange(&shared.xess_fg_result,static_cast<LONG>(result));
    return result>=0 ? S_OK:E_FAIL;
}
}

struct HgXessFg::Impl {
    IntelApi api;
    HgXessMfgCompat mfg;
    HgVideoDx12 gpu;
    HgFrameGuidance guidance;
    HgVideoPresentationClock presentation_clock;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGISwapChain4> swap_chain;
    std::array<ComPtr<ID3D12Resource>,3> back_buffers;
    ComPtr<ID3D11Texture2D> color11,depth11;
    ComPtr<ID3D12Resource> color12,depth12,motion12;
    ComPtr<ID3D11Texture2D> motion11;
    xefg_swapchain_handle_t fg{};
    xell_context_handle_t ll{};
    UINT width{},height{},guide_width{},guide_height{};
    DXGI_FORMAT format{};
    HWND window{};
    std::uint32_t frame_id{};
    bool initialized{},enabled{},reset{true};
    std::uint32_t last_timestamp{};
    ULONGLONG last_present{};
    LONG requested_multiplier{2};
    ~Impl() { Shutdown(); }

    bool DestroyFg() {
        if (!fg) return true;
        if (api.xefgSwapChainDestroyPtr(fg) < 0) return false;
        fg=nullptr;
        return true;
    }
    static void PublishStopped(HgVsrShared& shared, bool restored) {
        InterlockedExchange(&shared.xess_fg_initialized,0);
        InterlockedExchange(&shared.xess_fg_last_count,0);
        InterlockedExchange64(&shared.xess_fg_last_tick,0);
        InterlockedExchange(&shared.xess_fg_effective_multiplier,2);
        InterlockedExchange(&shared.xess_fg_max_multiplier,2);
        InterlockedExchange(&shared.xess_mfg_compat,restored ? HgXessMfgCompat::inactive : HgXessMfgCompat::failed_restore);
    }
    bool Shutdown(HgVsrShared* shared=nullptr) {
        gpu.Wait();
        if (fg && enabled) api.xefgSwapChainSetEnabledPtr(fg,0);
        back_buffers={}; swap_chain.Reset();
        const bool stopped=DestroyFg();
        if (stopped && ll) { api.xellDestroyContextPtr(ll); ll=nullptr; }
        const bool restored=stopped && mfg.Restore();
        // A failed destroy may still leave SDK code in use. Keep its modules
        // referenced and decline a new session until teardown succeeds.
        api.retain_modules=!stopped;
        initialized=enabled=false; reset=true; last_timestamp=0; last_present=0;
        presentation_clock.Reset();
        color11.Reset();color12.Reset();depth11.Reset();depth12.Reset();motion11.Reset();motion12.Reset();
        if (shared) PublishStopped(*shared,restored);
        return restored;
    }
    HRESULT CreateFg(HgVsrShared& shared, UINT& max_multiplier) {
        HRESULT hr=XeResult(api.xefgSwapChainD3D12CreateContextPtr(gpu.device12.Get(),&fg),shared);
        xefg_swapchain_properties_t props{};
        if (SUCCEEDED(hr)) hr=XeResult(api.xefgSwapChainGetPropertiesPtr(fg,&props),shared);
        if (FAILED(hr)) return hr;
        max_multiplier=std::min(props.maxSupportedInterpolations,static_cast<UINT>(kHgXessFgMaxMultiplier-1))+1;
        return max_multiplier>=2 ? S_OK : E_NOTIMPL;
    }
    HRESULT Ensure(ID3D11Device* device,ID3D11DeviceContext* context,ID3D11Texture2D* input,
            ID3D11Texture2D* source,HgVsrShared& shared) {
        D3D11_TEXTURE2D_DESC desc{},guide{};input->GetDesc(&desc);source->GetDesc(&guide);
        const auto target=reinterpret_cast<HWND>(static_cast<INT_PTR>(
            InterlockedCompareExchange64(&shared.xess_fg_window,0,0)));
        DWORD pid{};
        if (!target || !GetWindowThreadProcessId(target,&pid) || pid!=GetCurrentProcessId()) return E_ACCESSDENIED;
        const auto requested=std::clamp(InterlockedCompareExchange(&shared.xess_fg_multiplier,0,0),
            2L,kHgXessFgMaxMultiplier);
        if (initialized && width==desc.Width && height==desc.Height && format==desc.Format && window==target &&
                guide_width==guide.Width && guide_height==guide.Height && requested_multiplier==requested) return S_OK;
        if (!Shutdown(&shared)) return E_FAIL;
        InterlockedExchange(&shared.xess_fg_stage,1);
        HRESULT hr=api.Load();
        if (FAILED(hr)) return hr;
        InterlockedExchange(&shared.xess_fg_loaded,1);
        hr=gpu.Initialize(device,context);
        if (SUCCEEDED(hr) && !factory) hr=CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) return hr;
        width=desc.Width;height=desc.Height;format=desc.Format;window=target;
        guide_width=guide.Width;guide_height=guide.Height;
        requested_multiplier=requested;
        hr=InitializeSession(device,context,shared,static_cast<UINT>(requested));
        if (SUCCEEDED(hr)) return hr;
        if (!Shutdown(&shared)) return E_FAIL;
        if (requested==2) return hr;
        hr=InitializeSession(device,context,shared,2);
        if (SUCCEEDED(hr)) InterlockedExchange(&shared.xess_mfg_compat,HgXessMfgCompat::unavailable);
        else Shutdown(&shared);
        return hr;
    }
    HRESULT InitializeSession(ID3D11Device* device,ID3D11DeviceContext* context,HgVsrShared& shared,UINT rate) {
        InterlockedExchange(&shared.xess_fg_stage,2);
        UINT max_multiplier{};
        HRESULT hr=CreateFg(shared,max_multiplier);
        if (FAILED(hr)) return hr;
        if (rate>max_multiplier) {
            // Probe the vendor path first; change the mapped provider only
            // after the context that queried the stock ceiling is gone.
            if (!DestroyFg()) return E_FAIL;
            const auto status=mfg.Install(api.fg,HgNgxDirectory()+L"libxess_fg.dll",rate-1);
            if (status!=HgXessMfgCompat::active) return E_NOTIMPL;
            hr=CreateFg(shared,max_multiplier);
            if (FAILED(hr)) return hr;
            if (rate>max_multiplier) return E_NOTIMPL;
        }
        auto low_latency=api.xellD3D12CreateContextPtr(gpu.device12.Get(),&ll);
        if (low_latency<0) { InterlockedExchange(&shared.xess_fg_result,low_latency); return E_FAIL; }
        xell_sleep_params_t sleep{};sleep.bLowLatencyMode=1;
        low_latency=api.xellSetSleepModePtr(ll,&sleep);
        if (low_latency<0) { InterlockedExchange(&shared.xess_fg_result,low_latency);return E_FAIL; }
        hr=XeResult(api.xefgSwapChainSetLatencyReductionPtr(fg,ll),shared);
        if (FAILED(hr)) return hr;
        InterlockedExchange(&shared.xess_fg_stage,3);
        DXGI_SWAP_CHAIN_DESC1 sc{};
        sc.Width=width;sc.Height=height;sc.Format=format;sc.SampleDesc.Count=1;
        sc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;sc.BufferCount=3;
        sc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;sc.Scaling=DXGI_SCALING_STRETCH;
        sc.AlphaMode=DXGI_ALPHA_MODE_IGNORE;
        xefg_swapchain_d3d12_init_params_t init{};
        init.maxInterpolatedFrames=rate-1;init.uiMode=XEFG_SWAPCHAIN_UI_MODE_NONE;
        // Current-to-previous vectors in the selected guidance pixel units:
        // post-VSR for VSR-first, decoded resolution for NR-first.
        hr=XeResult(api.xefgSwapChainD3D12InitFromSwapChainDescPtr(fg,window,&sc,nullptr,
            gpu.queue.Get(),factory.Get(),&init),shared);
        if (SUCCEEDED(hr)) hr=XeResult(api.xefgSwapChainD3D12GetSwapChainPtrPtr(fg,
            IID_PPV_ARGS(&swap_chain)),shared);
        if (FAILED(hr)) return hr;
        factory->MakeWindowAssociation(window,DXGI_MWA_NO_ALT_ENTER);
        if (format==DXGI_FORMAT_R10G10B10A2_UNORM)
            hr=swap_chain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        else hr=swap_chain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        if (SUCCEEDED(hr)) hr=gpu.Texture(width,height,format,color11,color12);
        if (SUCCEEDED(hr)) hr=gpu.Texture(guide_width,guide_height,DXGI_FORMAT_R32_FLOAT,depth11,depth12);
        ComPtr<ID3D11UnorderedAccessView> depth_uav;
        if (SUCCEEDED(hr)) hr=device->CreateUnorderedAccessView(depth11.Get(),nullptr,&depth_uav);
        const float flat[]{1,1,1,1};
        if (SUCCEEDED(hr)) context->ClearUnorderedAccessViewFloat(depth_uav.Get(),flat);
        for (UINT i=0;SUCCEEDED(hr) && i<back_buffers.size();++i)
            hr=swap_chain->GetBuffer(i,IID_PPV_ARGS(&back_buffers[i]));
        if (SUCCEEDED(hr)) hr=XeResult(api.xefgSwapChainSetNumInterpolatedFramesPtr(fg,rate-1),shared);
        if (FAILED(hr)) return hr;
        InterlockedExchange(&shared.xess_fg_max_multiplier,static_cast<LONG>(max_multiplier));
        InterlockedExchange(&shared.xess_fg_effective_multiplier,static_cast<LONG>(rate));
        InterlockedExchange(&shared.xess_mfg_compat,mfg.Active() ? HgXessMfgCompat::active : HgXessMfgCompat::inactive);
        InterlockedExchange(&shared.xess_fg_initialized,1);
        initialized=true;
        return S_OK;
    }
    void Suspend(HgVsrShared* shared) {
        if (mfg.Active()) { Shutdown(shared); return; }
        if (fg && enabled) api.xefgSwapChainSetEnabledPtr(fg,0);
        enabled=false;reset=true;
        if (shared) {
            InterlockedExchange64(&shared->xess_fg_last_tick,0);
            InterlockedExchange(&shared->xess_fg_last_count,0);
            InterlockedExchange(&shared->video_latency_epoch,-1);
        }
    }
    HRESULT Render(ID3D11Device* device,ID3D11DeviceContext* context,ID3D11Texture2D* input,
            ID3D11Texture2D* source,HgVsrShared& shared,const HgVideoTiming& timing,HgFrameGuidance* common_guidance) {
        HRESULT hr=Ensure(device,context,input,source,shared);
        if (FAILED(hr)) return hr;
        InterlockedExchange(&shared.xess_fg_stage,4);
        ID3D11Texture2D* motion{};bool guidance_reset{};
        hr=(common_guidance ? *common_guidance : guidance).Evaluate(
            device,context,source,shared,true,timing,&motion,&guidance_reset);
        if (FAILED(hr)) return hr;
        if (motion11.Get()!=motion) {
            motion11=motion;motion12.Reset();hr=gpu.Share(motion,motion12);
            if (FAILED(hr)) return hr;
        }
        if (!enabled) {
            hr=XeResult(api.xefgSwapChainSetEnabledPtr(fg,1),shared);
            if (FAILED(hr)) return hr;
            enabled=true;reset=true;
        }
        ++frame_id;
        api.xellSleepPtr(ll,frame_id);
        api.xellAddMarkerDataPtr(ll,frame_id,XELL_SIMULATION_START);
        api.xellAddMarkerDataPtr(ll,frame_id,XELL_SIMULATION_END);
        api.xellAddMarkerDataPtr(ll,frame_id,XELL_RENDERSUBMIT_START);
        context->CopyResource(color11.Get(),input);
        hr=gpu.Begin();
        if (FAILED(hr)) return hr;
        const auto index=swap_chain->GetCurrentBackBufferIndex();
        if (index>=back_buffers.size()) return E_UNEXPECTED;
        D3D12_RESOURCE_BARRIER barriers[]{
            HgVideoDx12::Barrier(color12.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE),
            HgVideoDx12::Barrier(back_buffers[index].Get(),D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_COPY_DEST)};
        gpu.commands->ResourceBarrier(2,barriers);
        gpu.commands->CopyResource(back_buffers[index].Get(),color12.Get());
        for (auto& b:barriers) std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
        gpu.commands->ResourceBarrier(2,barriers);
        hr=gpu.End();
        if (FAILED(hr)) return hr;
        xefg_swapchain_d3d12_resource_data_t resource{};
        resource.type=XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
        resource.validity=XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        resource.resourceSize={guide_width,guide_height};
        resource.pResource=motion12.Get();resource.incomingState=D3D12_RESOURCE_STATE_COMMON;
        hr=XeResult(api.xefgSwapChainD3D12TagFrameResourcePtr(fg,nullptr,frame_id,&resource),shared);
        resource.type=XEFG_SWAPCHAIN_RES_DEPTH;resource.pResource=depth12.Get();
        if (SUCCEEDED(hr)) hr=XeResult(api.xefgSwapChainD3D12TagFrameResourcePtr(fg,nullptr,frame_id,&resource),shared);
        const auto now=GetTickCount64();
        xefg_swapchain_frame_constant_data_t constants{};
        for (unsigned i=0;i<16;i+=5) constants.viewMatrix[i]=constants.projectionMatrix[i]=1;
        constants.motionVectorScaleX=constants.motionVectorScaleY=1;
        constants.resetHistory=reset || guidance_reset;
        if (timing.timestamp_ms && last_timestamp && timing.timestamp_ms>last_timestamp)
            constants.frameRenderTime=static_cast<float>((timing.timestamp_ms-last_timestamp)*1000.0/
                (timing.rate_milli ? timing.rate_milli : 1000));
        else constants.frameRenderTime=last_present ? static_cast<float>(now-last_present):33.333f;
        constants.frameRenderTime=std::clamp(constants.frameRenderTime,1.0f,500.0f);
        if (SUCCEEDED(hr)) hr=XeResult(api.xefgSwapChainTagFrameConstantsPtr(fg,frame_id,&constants),shared);
        if (SUCCEEDED(hr)) hr=XeResult(api.xefgSwapChainSetPresentIdPtr(fg,frame_id),shared);
        api.xellAddMarkerDataPtr(ll,frame_id,XELL_RENDERSUBMIT_END);
        if (FAILED(hr)) return hr;
        InterlockedExchange(&shared.xess_fg_stage,5);
        api.xellAddMarkerDataPtr(ll,frame_id,XELL_PRESENT_START);
        hr=swap_chain->Present(0,0);
        api.xellAddMarkerDataPtr(ll,frame_id,XELL_PRESENT_END);
        InterlockedExchange(&shared.xess_fg_present_result,hr);
        if (FAILED(hr)) { reset=true;return hr; }
        // Retire the SDK's copies as well as our own copy command list before
        // D3D11 can overwrite the next frame's color or guidance textures.
        hr=gpu.Retire();
        if (FAILED(hr)) return hr;
        xefg_swapchain_present_status_t status{};
        const auto result=api.xefgSwapChainGetLastPresentStatusPtr(fg,&status);
        if (result==XEFG_SWAPCHAIN_RESULT_SUCCESS) {
            InterlockedExchange(&shared.xess_fg_result,status.frameGenResult);
            InterlockedExchange(&shared.xess_fg_last_count,status.framesPresented);
            InterlockedAdd64(&shared.xess_fg_frames,status.framesPresented);
            if (status.frameGenResult<0) { reset=true;return E_FAIL; }
        }
        if (!constants.resetHistory) {
            const auto epoch=InterlockedCompareExchange(&shared.history_epoch,0,0);
            const UINT count=result==XEFG_SWAPCHAIN_RESULT_SUCCESS ? status.framesPresented : 1;
            const double interval=last_timestamp && timing.timestamp_ms>last_timestamp ?
                timing.timestamp_ms-last_timestamp : constants.frameRenderTime;
            presentation_clock.Presented(swap_chain.Get(),shared,epoch,timing.timestamp_ms,
                timing.rate_milli,count,count ? interval/count : 0);
        }
        InterlockedIncrement64(&shared.xess_fg_submissions);
        InterlockedExchange64(&shared.xess_fg_last_tick,static_cast<LONG64>(GetTickCount64()));
        last_timestamp=timing.timestamp_ms;last_present=now;reset=false;
        return S_OK;
    }
};

bool HgXessFgRuntimePresent() {
    for (const wchar_t* name:{L"libxess_fg.dll",L"libxell.dll"}) {
        const auto attrs=GetFileAttributesW((HgNgxDirectory()+name).c_str());
        if (attrs==INVALID_FILE_ATTRIBUTES || attrs&FILE_ATTRIBUTE_DIRECTORY) return false;
    }
    return true;
}
HgXessFg::HgXessFg():impl_(std::make_unique<Impl>()) {}
HgXessFg::~HgXessFg()=default;
void HgXessFg::Suspend(HgVsrShared* shared) { impl_->Suspend(shared); }
void HgXessFg::Release(HgVsrShared* shared) { impl_->Shutdown(shared); }
HRESULT HgXessFg::Present(ID3D11Device* device,ID3D11DeviceContext* context,
        ID3D11Texture2D* color,ID3D11Texture2D* source,HgVsrShared& shared,const HgVideoTiming& timing,
        HgFrameGuidance* common_guidance) {
    const auto hr=impl_->Render(device,context,color,source,shared,timing,common_guidance);
    if (FAILED(hr)) { InterlockedIncrement64(&shared.xess_fg_failures);impl_->Suspend(&shared); }
    return hr;
}
