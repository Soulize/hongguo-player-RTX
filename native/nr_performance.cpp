// SPDX-License-Identifier: GPL-3.0-only
// NR resolution/residual/reuse design adapted from Likely7/Veyra-NRVideo
// bc59d457ce0b87141f3db2ebafb0f4812b1cea39. See third_party/community-video-NOTICE.txt.
#include "nr_performance.h"
#include "video_texture_share.h"
#include "ngx_dlss.h"
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstring>

namespace {
using Microsoft::WRL::ComPtr;
// Keep the full-resolution current image. Only the NR correction is resampled
// or transported between frames; a reused frame never repeats an old image.
constexpr char kShaders[]=R"hlsl(
Texture2D<float4> Image : register(t0);
Texture2D<float4> Base : register(t1);
Texture2D<float4> Enhanced : register(t2);
Texture2D<float2> Flow : register(t3);
Texture2D<float2> OldFlow : register(t4);
RWTexture2D<float4> ColorOut : register(u0);
RWTexture2D<float2> FlowOut : register(u1);
SamplerState LinearClamp : register(s0);
cbuffer Dims : register(b0) { uint SrcW,SrcH,Width,Height; uint LowW,LowH,Unused0,Unused1; };
float3 Difference(float3 a,float3 b) { return abs(a-b); }
[numthreads(8,8,1)] void Downsample(uint3 p:SV_DispatchThreadID) {
    if(p.x>=Width || p.y>=Height) return;
    float2 a=float2(p.xy)*float2(SrcW,SrcH)/float2(Width,Height);
    float2 b=float2(p.xy+1)*float2(SrcW,SrcH)/float2(Width,Height);
    float4 sum=0; float weights=0;
    for(uint y=(uint)floor(a.y);y<(uint)ceil(b.y);++y)
    for(uint x=(uint)floor(a.x);x<(uint)ceil(b.x);++x) {
        float2 overlap=max(0,min(b,float2(x+1,y+1))-max(a,float2(x,y)));
        float weight=overlap.x*overlap.y;
        sum+=Image.Load(int3(min(uint2(x,y),uint2(SrcW-1,SrcH-1)),0))*weight; weights+=weight;
    }
    ColorOut[p.xy]=sum/max(weights,1e-6);
}
[numthreads(8,8,1)] void ResizeMotion(uint3 p:SV_DispatchThreadID) {
    if(p.x>=Width || p.y>=Height) return;
    float2 f=Flow.SampleLevel(LinearClamp,(float2(p.xy)+.5)/float2(Width,Height),0);
    FlowOut[p.xy]=all(isfinite(f)) ? f*float2(Width,Height)/float2(SrcW,SrcH) : 0;
}
[numthreads(8,8,1)] void ChainMotion(uint3 p:SV_DispatchThreadID) {
    if(p.x>=Width || p.y>=Height) return;
    float2 f=Flow[p.xy]; float2 q=float2(p.xy)+.5+f;
    float2 old=OldFlow.SampleLevel(LinearClamp,q/float2(Width,Height),0);
    FlowOut[p.xy]=(all(q>=0) && all(q<=float2(Width,Height)) && all(isfinite(old))) ? f+old : f;
}
[numthreads(8,8,1)] void Reuse(uint3 p:SV_DispatchThreadID) {
    if(p.x>=Width || p.y>=Height) return;
    float4 current=Image[p.xy]; float2 f=Flow[p.xy]; float2 q=float2(p.xy)+.5+f;
    float2 uv=q/float2(Width,Height);
    float3 old=Base.SampleLevel(LinearClamp,uv,0).rgb;
    float3 change=Enhanced.SampleLevel(LinearClamp,uv,0).rgb-old;
    float mismatch=dot(Difference(current.rgb,old),float3(.2126,.7152,.0722));
    float confidence=saturate(1-mismatch*8);
    if(!all(isfinite(f)) || any(q<0) || any(q>float2(Width,Height))) confidence=0;
    ColorOut[p.xy]=float4(saturate(current.rgb+change*confidence),current.a);
}
[numthreads(8,8,1)] void Composite(uint3 p:SV_DispatchThreadID) {
    if(p.x>=Width || p.y>=Height) return;
    float4 current=Image[p.xy];
    float2 q=(float2(p.xy)+.5)*float2(LowW,LowH)/float2(Width,Height)-.5;
    int2 origin=int2(floor(q)); float2 f=frac(q); float3 delta=0; float weightSum=0;
    [unroll] for(int y=0;y<2;++y) [unroll] for(int x=0;x<2;++x) {
        int2 a=clamp(origin+int2(x,y),int2(0,0),int2(LowW-1,LowH-1));
        float3 low=Base[a].rgb;
        float weight=(x?f.x:1-f.x)*(y?f.y:1-f.y);
        weight/=1+16*dot(Difference(current.rgb,low),float3(.2126,.7152,.0722));
        delta+=(Enhanced[a].rgb-low)*weight; weightSum+=weight;
    }
    ColorOut[p.xy]=float4(saturate(current.rgb+delta/max(weightSum,1e-6)),current.a);
}
)hlsl";
struct Surface {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    HRESULT Create(ID3D11Device* device,UINT w,UINT h,DXGI_FORMAT format,bool share=false) {
        *this={};
        D3D11_TEXTURE2D_DESC d{}; d.Width=w; d.Height=h; d.MipLevels=d.ArraySize=1;
        d.Format=format; d.SampleDesc.Count=1; d.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS;
        auto hr=share ? HgVideoCreateShareableTexture(device,d,texture) : device->CreateTexture2D(&d,nullptr,&texture);
        if(SUCCEEDED(hr)) hr=device->CreateShaderResourceView(texture.Get(),nullptr,&srv);
        if(SUCCEEDED(hr)) hr=device->CreateUnorderedAccessView(texture.Get(),nullptr,&uav);
        return hr;
    }
};
struct ExternalView {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    HRESULT Get(ID3D11Device* device,ID3D11Texture2D* next,bool write=false) {
        if(texture.Get()!=next) { texture=next; srv.Reset(); uav.Reset(); }
        if(write) return uav ? S_OK : device->CreateUnorderedAccessView(next,nullptr,&uav);
        return srv ? S_OK : device->CreateShaderResourceView(next,nullptr,&srv);
    }
};
}

struct HgNrProcessor::Impl {
    Surface low,enhanced,key_base,key_enhanced,motion,previous_motion,chained,zero;
    ExternalView input_view,output_view,motion_view;
    std::array<ComPtr<ID3D11ComputeShader>,5> shaders;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11SamplerState> sampler;
    UINT width{},height{};
    LONG epoch{-1},level{-1};
    unsigned inferred_since_reuse{};
    bool key_valid{},last_reused{},allocated_reuse{};

    HRESULT Ensure(ID3D11Device* device,UINT w,UINT h,bool reuse) {
        if(width==w && height==h && low.texture && (!reuse || allocated_reuse)) return S_OK;
        width=w; height=h; key_valid=last_reused=false; inferred_since_reuse=0;
        HRESULT hr=S_OK;
        const char* entries[]{"Downsample","ResizeMotion","ChainMotion","Reuse","Composite"};
        for(unsigned i=0;i<shaders.size() && SUCCEEDED(hr);++i) if(!shaders[i]) {
            ComPtr<ID3DBlob> code,errors;
            hr=D3DCompile(kShaders,sizeof(kShaders)-1,"hongguo-nr-performance",nullptr,nullptr,
                entries[i],"cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&errors);
            if(FAILED(hr) && errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
            if(SUCCEEDED(hr)) hr=device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shaders[i]);
        }
        D3D11_BUFFER_DESC cb{}; cb.ByteWidth=32; cb.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        if(SUCCEEDED(hr) && !constants) hr=device->CreateBuffer(&cb,nullptr,&constants);
        D3D11_SAMPLER_DESC sd{}; sd.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD=D3D11_FLOAT32_MAX;
        if(SUCCEEDED(hr) && !sampler) hr=device->CreateSamplerState(&sd,&sampler);
        if(SUCCEEDED(hr)) hr=low.Create(device,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,true);
        if(SUCCEEDED(hr)) hr=enhanced.Create(device,w,h,DXGI_FORMAT_R8G8B8A8_UNORM,true);
        if(SUCCEEDED(hr)) hr=motion.Create(device,w,h,DXGI_FORMAT_R16G16_FLOAT,true);
        if(SUCCEEDED(hr)) hr=zero.Create(device,w,h,DXGI_FORMAT_R16G16_FLOAT,true);
        allocated_reuse=false;
        if(reuse) {
            if(SUCCEEDED(hr)) hr=key_base.Create(device,w,h,DXGI_FORMAT_R8G8B8A8_UNORM);
            if(SUCCEEDED(hr)) hr=key_enhanced.Create(device,w,h,DXGI_FORMAT_R8G8B8A8_UNORM);
            if(SUCCEEDED(hr)) hr=previous_motion.Create(device,w,h,DXGI_FORMAT_R16G16_FLOAT);
            if(SUCCEEDED(hr)) hr=chained.Create(device,w,h,DXGI_FORMAT_R16G16_FLOAT,true);
            allocated_reuse=SUCCEEDED(hr);
        } else { key_base={}; key_enhanced={}; previous_motion={}; chained={}; }
        if(FAILED(hr)) low={};
        return hr;
    }
    void Dispatch(ID3D11DeviceContext* context,unsigned shader,UINT srcW,UINT srcH,UINT w,UINT h,
            ID3D11ShaderResourceView* image,ID3D11ShaderResourceView* base,ID3D11ShaderResourceView* result,
            ID3D11ShaderResourceView* flow,ID3D11ShaderResourceView* oldFlow,ID3D11UnorderedAccessView* color,
            ID3D11UnorderedAccessView* vectors) {
        const UINT cb[]{srcW,srcH,w,h,width,height,0,0};
        context->UpdateSubresource(constants.Get(),0,nullptr,cb,0,0);
        ID3D11ShaderResourceView* srvs[]{image,base,result,flow,oldFlow};
        ID3D11UnorderedAccessView* uavs[]{color,vectors};
        auto* buffer=constants.Get(); auto* sample=sampler.Get();
        context->CSSetShaderResources(0,5,srvs); context->CSSetUnorderedAccessViews(0,2,uavs,nullptr);
        context->CSSetConstantBuffers(0,1,&buffer); context->CSSetSamplers(0,1,&sample);
        context->CSSetShader(shaders[shader].Get(),nullptr,0); context->Dispatch((w+7)/8,(h+7)/8,1);
        ID3D11ShaderResourceView* emptySrvs[5]{}; ID3D11UnorderedAccessView* emptyUavs[2]{};
        context->CSSetShaderResources(0,5,emptySrvs); context->CSSetUnorderedAccessViews(0,2,emptyUavs,nullptr);
        context->CSSetShader(nullptr,nullptr,0);
    }
};

HgNrProcessor::HgNrProcessor():impl_(std::make_unique<Impl>()) {}
HgNrProcessor::~HgNrProcessor()=default;
std::uint32_t HgNrProcessor::Evaluate(HgNgxDlss& dlss,ID3D11Device* device,ID3D11DeviceContext* context,
        ID3D11Texture2D* input,ID3D11Texture2D* output,ID3D11Texture2D* motion_input,HgVsrShared& shared,
        const HgVideoTiming& timing,HgFrameGuidance& source_guidance) {
    auto& p=*impl_;
    D3D11_TEXTURE2D_DESC desc{},raw{}; input->GetDesc(&desc); motion_input->GetDesc(&raw);
    auto w=desc.Width,h=desc.Height;
    const auto cap=InterlockedCompareExchange(&shared.nr_max_height,0,0);
    const auto reuse=InterlockedCompareExchange(&shared.nr_reuse_level,0,0);
    // HDR uses its existing precision/transfer-function path unchanged.
    if(desc.Format!=DXGI_FORMAT_R8G8B8A8_UNORM) {
        p.key_valid=p.last_reused=false; p.inferred_since_reuse=0;
        InterlockedExchange(&shared.nr_width,w); InterlockedExchange(&shared.nr_height,h);
        const auto result=dlss.Evaluate(device,context,input,output,&shared,timing);
        if(result==1) InterlockedIncrement64(&shared.nr_inferred);
        return result;
    }
    if(cap>0 && h>static_cast<UINT>(cap)) {
        w=std::max(2u,static_cast<UINT>(std::uint64_t(w)*cap/h)&~1u); h=cap;
    }
    InterlockedExchange(&shared.nr_width,w); InterlockedExchange(&shared.nr_height,h);
    const bool downsample=w!=desc.Width || h!=desc.Height;
    const auto settings=HgDlssReadParameters(shared);
    const auto epoch=InterlockedCompareExchange(&shared.history_epoch,0,0);
    bool reset=p.epoch!=epoch || p.level!=reuse;
    p.epoch=epoch; p.level=reuse;
    ID3D11Texture2D* source_motion{}; bool flow_reset=true;
    HRESULT hr=S_OK;
    if(settings.use_motion || reuse) hr=source_guidance.Evaluate(device,context,motion_input,shared,true,timing,&source_motion,&flow_reset);
    if(FAILED(hr)) return static_cast<std::uint32_t>(hr);
    reset|=flow_reset;
    const bool scaled_motion=source_motion && (raw.Width!=w || raw.Height!=h);
    const bool buffers=downsample || reuse || scaled_motion;
    if(buffers) {
        if(p.width!=w || p.height!=h || !p.low.texture || (reuse && !p.allocated_reuse)) reset=true;
        hr=p.Ensure(device,w,h,reuse!=0);
        if(FAILED(hr)) return static_cast<std::uint32_t>(hr);
    }
    if(reset) { p.key_valid=p.last_reused=false; p.inferred_since_reuse=0; }
    ID3D11Texture2D* low_input=input; ID3D11Texture2D* low_output=output;
    if(downsample || reuse) {
        hr=p.input_view.Get(device,input);
        if(FAILED(hr)) return static_cast<std::uint32_t>(hr);
        if(downsample) p.Dispatch(context,0,desc.Width,desc.Height,w,h,p.input_view.srv.Get(),nullptr,nullptr,
            nullptr,nullptr,p.low.uav.Get(),nullptr);
        else context->CopyResource(p.low.texture.Get(),input);
        low_input=p.low.texture.Get(); low_output=p.enhanced.texture.Get();
    }
    ID3D11Texture2D* step=source_motion;
    ID3D11ShaderResourceView* step_srv{};
    if(source_motion && buffers) {
        hr=p.motion_view.Get(device,source_motion);
        if(FAILED(hr)) return static_cast<std::uint32_t>(hr);
        if(scaled_motion) {
            p.Dispatch(context,1,raw.Width,raw.Height,w,h,nullptr,nullptr,nullptr,p.motion_view.srv.Get(),nullptr,nullptr,p.motion.uav.Get());
            step=p.motion.texture.Get(); step_srv=p.motion.srv.Get();
        } else step_srv=p.motion_view.srv.Get();
    }
    const unsigned inferred_per_reuse=reuse==1 ? 3u : reuse==2 ? 2u : reuse==3 ? 1u : 0u;
    const bool reuse_now=reuse && p.key_valid && !p.last_reused && p.inferred_since_reuse>=inferred_per_reuse && !reset;
    if(reuse_now) {
        p.Dispatch(context,3,w,h,w,h,p.low.srv.Get(),p.key_base.srv.Get(),p.key_enhanced.srv.Get(),step_srv,nullptr,
            p.enhanced.uav.Get(),nullptr);
        context->CopyResource(p.previous_motion.texture.Get(),step);
        p.last_reused=true; p.inferred_since_reuse=0;
        InterlockedIncrement64(&shared.nr_reused);
    } else {
        HgVideoMotion prepared{settings.use_motion ? step : nullptr,reset};
        if(p.last_reused) {
            if(settings.use_motion) {
                p.Dispatch(context,2,w,h,w,h,nullptr,nullptr,nullptr,step_srv,p.previous_motion.srv.Get(),nullptr,p.chained.uav.Get());
                prepared.texture=p.chained.texture.Get();
            } else {
                const float clear[4]{}; context->ClearUnorderedAccessViewFloat(p.zero.uav.Get(),clear);
                prepared={p.zero.texture.Get(),true};
            }
        }
        const auto result=dlss.Evaluate(device,context,low_input,low_output,&shared,timing,
            prepared.texture ? &prepared : nullptr);
        if(result!=1) { p.key_valid=false; return result; }
        InterlockedIncrement64(&shared.nr_inferred);
        p.last_reused=false; ++p.inferred_since_reuse;
        if(reuse && p.inferred_since_reuse>=inferred_per_reuse) {
            context->CopyResource(p.key_base.texture.Get(),low_input);
            context->CopyResource(p.key_enhanced.texture.Get(),low_output); p.key_valid=true;
        } else p.key_valid=false;
    }
    if(downsample) {
        hr=p.output_view.Get(device,output,true);
        if(FAILED(hr)) return static_cast<std::uint32_t>(hr);
        p.Dispatch(context,4,desc.Width,desc.Height,desc.Width,desc.Height,p.input_view.srv.Get(),p.low.srv.Get(),
            p.enhanced.srv.Get(),nullptr,nullptr,p.output_view.uav.Get(),nullptr);
    } else if(reuse) context->CopyResource(output,low_output);
    return 1;
}
