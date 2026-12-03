// Maxine VFX 1.3 public C API, using SDK-owned opaque NvCVImage descriptors.
// Pair binding follows NVIDIA's MIT VFX-SDK-Samples VideoFrameGenerationEffectApp.
// GPU-resident buffer/fence interop and separate submission/presentation follow
// the architecture described by Likely7/Veyra-NRVideo; this is a local bridge.
#include "nvfg.h"
#include "ngx_vsr.h"
#include "vsr_shared.h"
#include "video_d3d12.h"
#include "video_latency.h"
#include <cuda.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
constexpr std::array<const wchar_t*,5> kLibraries{L"cudart64_12.dll",L"NVCVImage.dll",
    L"nvngxruntime.dll",L"NVVideoEffects.dll",L"nvVFXVideoFrameGeneration.dll"};
std::wstring Directory() { return HgNgxDirectory()+L"nvfg\\"; }
template<class F> int Protected(F&& f) noexcept {
    __try { return static_cast<int>(f()); }
    __except(EXCEPTION_EXECUTE_HANDLER) { return static_cast<int>(E_UNEXPECTED); }
}
// A sparse pair-level luma/histogram test. The result remains entirely on the
// GPU: presentation selects current B rather than an interpolant across a cut.
constexpr char kCutShader[]=R"(
cbuffer C:register(b0){uint width,height,pitch,tenBit;uint forceCut;};
ByteAddressBuffer A:register(t0);ByteAddressBuffer B:register(t1);
RWByteAddressBuffer Cut:register(u0);
groupshared uint sad[256];groupshared uint histA[16];groupshared uint histB[16];
float luma(uint p){float3 c=tenBit?float3(p&1023,(p>>10)&1023,(p>>20)&1023)/1023:
 float3(p&255,(p>>8)&255,(p>>16)&255)/255;return dot(c,float3(.2126,.7152,.0722));}
[numthreads(256,1,1)]void main(uint i:SV_GroupIndex){
 if(i<16){histA[i]=0;histB[i]=0;}sad[i]=0;GroupMemoryBarrierWithGroupSync();
 for(uint n=i;n<4096;n+=256){uint x=min(width-1,(n%64)*width/64),y=min(height-1,(n/64)*height/64);
  uint off=y*pitch+x*4;float a=luma(A.Load(off)),b=luma(B.Load(off));
  sad[i]+=(uint)(abs(a-b)*65535);InterlockedAdd(histA[min(15,(uint)(a*16))],1);
  InterlockedAdd(histB[min(15,(uint)(b*16))],1);}
 GroupMemoryBarrierWithGroupSync();for(uint stride=128;stride;stride>>=1){if(i<stride)sad[i]+=sad[i+stride];GroupMemoryBarrierWithGroupSync();}
 if(i==0){uint d=0;for(uint h=0;h<16;h++)d+=abs((int)histA[h]-(int)histB[h]);
  uint cut=forceCut||((sad[0]/(65535.0*4096)>.20)&&(d/(2.0*4096)>.22));Cut.Store2(0,uint2(cut,0));}}
)";
struct Api {
    std::vector<HMODULE> libraries;
    bool loaded{};
#define CU_FN(name) decltype(&name) name##Fn{}
    CU_FN(cuInit);CU_FN(cuDeviceGetCount);CU_FN(cuDeviceGet);CU_FN(cuDeviceGetLuid);
    CU_FN(cuCtxPushCurrent);CU_FN(cuCtxPopCurrent);CU_FN(cuCtxDestroy);
    CU_FN(cuStreamCreate);CU_FN(cuStreamDestroy);CU_FN(cuStreamSynchronize);CU_FN(cuStreamQuery);
    CU_FN(cuImportExternalMemory);CU_FN(cuExternalMemoryGetMappedBuffer);CU_FN(cuDestroyExternalMemory);CU_FN(cuMemFree);
    CU_FN(cuImportExternalSemaphore);CU_FN(cuDestroyExternalSemaphore);
    CU_FN(cuWaitExternalSemaphoresAsync);CU_FN(cuSignalExternalSemaphoresAsync);
#undef CU_FN
    using CreateContext=CUresult(CUDAAPI*)(CUcontext*,unsigned,CUdevice);
    CreateContext createContext{};
    int(__cdecl* create)(const char*,void**){};
    void(__cdecl* destroy)(void*){};
    int(__cdecl* setU32)(void*,const char*,unsigned){};
    int(__cdecl* setImage)(void*,const char*,void*){};
    int(__cdecl* setStream)(void*,const char*,CUstream){};
    int(__cdecl* load)(void*){};
    int(__cdecl* run)(void*,int){};
    int(__cdecl* imageCreate)(unsigned,unsigned,int,int,unsigned,unsigned,unsigned,void**){};
    void(__cdecl* imageDealloc)(void*){};
    void(__cdecl* imageDestroy)(void*){};
    int(__cdecl* imageInit)(void*,unsigned,unsigned,int,void*,int,int,unsigned,unsigned){};
    int(__cdecl* fromD3D)(DXGI_FORMAT,int*,int*,unsigned char*){};
    ~Api(){for(auto it=libraries.rbegin();it!=libraries.rend();++it)FreeLibrary(*it);}
    template<class T> bool Bind(HMODULE module,const char* name,T& fn){fn=reinterpret_cast<T>(GetProcAddress(module,name));return fn!=nullptr;}
    HRESULT Load(){
        if(loaded)return S_OK;
        if(!libraries.empty())return E_FAIL;
        const auto driver=LoadLibraryExW(L"nvcuda.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(!driver)return HRESULT_FROM_WIN32(GetLastError());
        libraries.push_back(driver);
#define B(name,symbol) if(!Bind(driver,symbol,name##Fn))return E_NOINTERFACE
        B(cuInit,"cuInit");B(cuDeviceGetCount,"cuDeviceGetCount");B(cuDeviceGet,"cuDeviceGet");B(cuDeviceGetLuid,"cuDeviceGetLuid");
        B(cuCtxPushCurrent,"cuCtxPushCurrent_v2");B(cuCtxPopCurrent,"cuCtxPopCurrent_v2");B(cuCtxDestroy,"cuCtxDestroy_v2");
        B(cuStreamCreate,"cuStreamCreate");B(cuStreamDestroy,"cuStreamDestroy_v2");B(cuStreamSynchronize,"cuStreamSynchronize");B(cuStreamQuery,"cuStreamQuery");
        B(cuImportExternalMemory,"cuImportExternalMemory");B(cuExternalMemoryGetMappedBuffer,"cuExternalMemoryGetMappedBuffer");
        B(cuDestroyExternalMemory,"cuDestroyExternalMemory");B(cuMemFree,"cuMemFree_v2");
        B(cuImportExternalSemaphore,"cuImportExternalSemaphore");B(cuDestroyExternalSemaphore,"cuDestroyExternalSemaphore");
        B(cuWaitExternalSemaphoresAsync,"cuWaitExternalSemaphoresAsync");B(cuSignalExternalSemaphoresAsync,"cuSignalExternalSemaphoresAsync");
#undef B
        if(!Bind(driver,"cuCtxCreate_v2",createContext))return E_NOINTERFACE;
        HMODULE core{},image{};
        for(const auto name:kLibraries){
            const auto module=LoadLibraryExW((Directory()+name).c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
            if(!module)return HRESULT_FROM_WIN32(GetLastError());
            libraries.push_back(module);
            if(std::wstring_view(name)==L"NVVideoEffects.dll")core=module;
            if(std::wstring_view(name)==L"NVCVImage.dll")image=module;
        }
#define V(member,symbol) if(!Bind(core,symbol,member))return E_NOINTERFACE
        V(create,"NvVFX_CreateEffect");V(destroy,"NvVFX_DestroyEffect");V(setU32,"NvVFX_SetU32");V(setImage,"NvVFX_SetImage");
        V(setStream,"NvVFX_SetCudaStream");V(load,"NvVFX_Load");V(run,"NvVFX_Run");
#undef V
#define I(member,symbol) if(!Bind(image,symbol,member))return E_NOINTERFACE
        I(imageCreate,"NvCVImage_Create");I(imageDealloc,"NvCVImage_Dealloc");I(imageDestroy,"NvCVImage_Destroy");
        I(imageInit,"NvCVImage_Init");I(fromD3D,"NvCVImage_FromD3DFormat");
#undef I
        loaded=true;return S_OK;
    }
};
}

struct HgNvFg::Impl {
    struct Buffer {ComPtr<ID3D12Resource> resource;CUexternalMemory memory{};CUdeviceptr pointer{};void* image{};};
    struct Input {ComPtr<ID3D11Texture2D> a;ComPtr<ID3D12Resource> b;bool busy{};UINT64 consumed{};};
    struct Packet {
        std::array<Buffer,7> generated;
        Buffer original;
        ComPtr<ID3D12Resource> cut;
        unsigned count{},multiplier{};std::uint32_t timestamp{},interval{33},rate_milli{1000};LONG epoch{};UINT64 revision{};bool reset{},busy{};
        UINT64 produced{},presented{};
    };
    struct CommandBatch {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commands;
        UINT64 pending{};
    };
    struct Job {unsigned input{},multiplier{};HgVideoTiming timing;UINT64 fence{},revision{};LONG epoch{};};
    Api api;HgVsrShared* shared{};
    HgVideoDx12 gpu;
    HgVideoPresentationClock presentation_clock;
    ComPtr<ID3D12CommandQueue> displayQueue;
    ComPtr<ID3D12Fence> producer,completion,displayFence;
    ComPtr<ID3D11Fence> inputRelease;
    CUexternalSemaphore inputSemaphore{},outputSemaphore{};
    CUcontext cuda{};CUstream stream{};void* effect{};
    ComPtr<IDXGIFactory4> factory;ComPtr<IDXGISwapChain4> swap;
    std::array<ComPtr<ID3D12Resource>,3> back;
    std::array<CommandBatch,3> displayBatches;
    std::array<Input,2> inputs;
    std::array<Buffer,2> history;
    std::array<Packet,2> packets;
    ComPtr<ID3D12RootSignature> cutRoot;ComPtr<ID3D12PipelineState> cutPso;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT64 bytes{},signal{},inputSignal{},inputPending{},displaySignal{};
    unsigned width{},height{},multiplier{},quality{};DXGI_FORMAT format{};HWND window{};bool detect{};
    HANDLE readyEvent{},displayEvent{},packetEvent{},inputEvent{};
    std::mutex mutex;std::condition_variable changed;
    std::deque<Job> jobs;std::deque<unsigned> ready;
    std::thread worker,presenter;
    std::atomic<bool> stopping{},failed{};
    std::atomic<UINT64> revision{};
    LONG source_epoch{-1};HgVideoTiming source_timing{};bool source_valid{};
    bool initialized{};
    ~Impl(){Shutdown();}
    bool Cv(int result){InterlockedExchange(&shared->nvfg_result,result);return result==0;}
    bool Cu(CUresult result){if(result==CUDA_SUCCESS)return true;InterlockedExchange(&shared->nvfg_cuda_result,result);return false;}
    struct Current {
        Impl& p;bool active{};
        explicit Current(Impl& value):p(value){active=p.Cu(p.api.cuCtxPushCurrentFn(p.cuda));}
        ~Current(){if(active){CUcontext old{};p.api.cuCtxPopCurrentFn(&old);}}
    };
    void Fail(HRESULT hr){
        if(!failed.exchange(true))InterlockedIncrement64(&shared->nvfg_failures);
        InterlockedExchange(&shared->nvfg_present_result,hr);changed.notify_all();
    }
    HRESULT WaitFence(ID3D12Fence* fence,UINT64 value,HANDLE event,bool onCuda=false){
        if(!value)return S_OK;
        auto completed=fence->GetCompletedValue();
        if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
        if(completed>=value)return S_OK;
        ResetEvent(event);
        const HRESULT hr=fence->SetEventOnCompletion(value,event);
        if(FAILED(hr))return hr;
        const auto deadline=Clock::now()+std::chrono::seconds(10);
        for(;;){
            completed=fence->GetCompletedValue();
            if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
            if(completed>=value)return S_OK;
            const auto now=Clock::now();
            if(now>=deadline)return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            // The event drives normal completion. Check asynchronous CUDA
            // errors on a watchdog tick if the SDK never reaches its fence.
            const auto remaining=std::chrono::ceil<std::chrono::milliseconds>(deadline-now);
            const auto duration=static_cast<DWORD>(std::min(remaining,std::chrono::milliseconds(onCuda?250:10000)).count());
            const auto result=WaitForSingleObject(event,duration);
            if(result==WAIT_FAILED)return HRESULT_FROM_WIN32(GetLastError());
            if(result==WAIT_TIMEOUT&&onCuda){
                const auto status=api.cuStreamQueryFn(stream);
                if(status!=CUDA_ERROR_NOT_READY&&!Cu(status))return E_FAIL;
            }
        }
    }
    HRESULT ImportFence(ID3D12Fence* fence,CUexternalSemaphore& semaphore){
        HANDLE handle{};HRESULT hr=gpu.device12->CreateSharedHandle(fence,nullptr,GENERIC_ALL,nullptr,&handle);
        if(FAILED(hr))return hr;
        CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC desc{};desc.type=CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE;desc.handle.win32.handle=handle;
        const auto result=api.cuImportExternalSemaphoreFn(&semaphore,&desc);CloseHandle(handle);
        return Cu(result)?S_OK:E_FAIL;
    }
    HRESULT MakeBuffer(Buffer& buffer,bool mapped){
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=bytes;desc.Height=1;
        desc.DepthOrArraySize=desc.MipLevels=desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr=gpu.device12->CreateCommittedResource(&heap,mapped?D3D12_HEAP_FLAG_SHARED:D3D12_HEAP_FLAG_NONE,
            &desc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&buffer.resource));
        if(FAILED(hr)||!mapped)return hr;
        HANDLE handle{};hr=gpu.device12->CreateSharedHandle(buffer.resource.Get(),nullptr,GENERIC_ALL,nullptr,&handle);
        if(FAILED(hr))return hr;
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC imported{};imported.type=CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE;
        imported.handle.win32.handle=handle;imported.size=gpu.device12->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
        imported.flags=CUDA_EXTERNAL_MEMORY_DEDICATED;
        const auto result=api.cuImportExternalMemoryFn(&buffer.memory,&imported);CloseHandle(handle);
        if(!Cu(result))return E_FAIL;
        CUDA_EXTERNAL_MEMORY_BUFFER_DESC mapping{};mapping.size=bytes;
        if(!Cu(api.cuExternalMemoryGetMappedBufferFn(&buffer.pointer,buffer.memory,&mapping)))return E_FAIL;
        int pixel{},component{};unsigned char layout{};
        if(format==DXGI_FORMAT_R10G10B10A2_UNORM){pixel=13;component=11;} // NvCV RGB10A2 / packed32, VFX 1.3.
        else if(!Cv(api.fromD3D(format,&pixel,&component,&layout)))return E_FAIL;
        if(!Cv(api.imageCreate(1,1,pixel,component,layout,0,1,&buffer.image)))return E_FAIL;
        api.imageDealloc(buffer.image);
        return Cv(api.imageInit(buffer.image,width,height,static_cast<int>(footprint.Footprint.RowPitch),
            reinterpret_cast<void*>(buffer.pointer),pixel,component,layout,1))?S_OK:E_FAIL;
    }
    void FreeBuffer(Buffer& b){
        if(b.image){api.imageDestroy(b.image);b.image=nullptr;}
        if(b.pointer){api.cuMemFreeFn(b.pointer);b.pointer=0;}
        if(b.memory){api.cuDestroyExternalMemoryFn(b.memory);b.memory=nullptr;}
        b.resource.Reset();
    }
    HRESULT MakeCut(){
        if(!detect)return S_OK;
        ComPtr<ID3DBlob> blob,error;
        HRESULT hr=D3DCompile(kCutShader,sizeof(kCutShader),nullptr,nullptr,nullptr,"main","cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&blob,&error);
        if(FAILED(hr))return hr;
        D3D12_ROOT_PARAMETER params[4]{};
        params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;params[0].Constants.Num32BitValues=5;
        params[1].ParameterType=params[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;params[2].Descriptor.ShaderRegister=1;
        params[3].ParameterType=D3D12_ROOT_PARAMETER_TYPE_UAV;
        D3D12_ROOT_SIGNATURE_DESC root{};root.NumParameters=4;root.pParameters=params;
        ComPtr<ID3DBlob> signature;
        hr=D3D12SerializeRootSignature(&root,D3D_ROOT_SIGNATURE_VERSION_1,&signature,&error);
        if(SUCCEEDED(hr))hr=gpu.device12->CreateRootSignature(0,signature->GetBufferPointer(),signature->GetBufferSize(),IID_PPV_ARGS(&cutRoot));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};pso.pRootSignature=cutRoot.Get();pso.CS={blob->GetBufferPointer(),blob->GetBufferSize()};
        if(SUCCEEDED(hr))hr=gpu.device12->CreateComputePipelineState(&pso,IID_PPV_ARGS(&cutPso));
        for(auto& packet:packets){
            D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=256;desc.Height=1;
            desc.DepthOrArraySize=desc.MipLevels=desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if(SUCCEEDED(hr))hr=gpu.device12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_PREDICATION,nullptr,IID_PPV_ARGS(&packet.cut));
        }
        return hr;
    }
    HRESULT Initialize(ID3D11Device* device,ID3D11DeviceContext* context,ID3D11Texture2D* color,HgVsrShared& state){
        shared=&state;D3D11_TEXTURE2D_DESC desc{};color->GetDesc(&desc);
        const auto target=reinterpret_cast<HWND>(static_cast<INT_PTR>(InterlockedCompareExchange64(&state.xess_fg_window,0,0)));
        const auto m=static_cast<unsigned>(InterlockedCompareExchange(&state.nvfg_multiplier,0,0));
        const auto q=static_cast<unsigned>(InterlockedCompareExchange(&state.nvfg_quality,0,0));
        const bool scene=InterlockedCompareExchange(&state.nvfg_scene_detection,0,0)!=0;
        if(m<2||m>8)return E_INVALIDARG;
        if(initialized&&desc.Width==width&&desc.Height==height&&desc.Format==format&&target==window&&q==quality&&scene==detect)
            return failed.load()?E_FAIL:S_OK;
        Shutdown();shared=&state;failed=false;stopping=false;
        if(!target||!IsWindow(target)||GetWindowThreadProcessId(target,nullptr)==0||!HgNvFgRuntimePresent())return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
        if(m<2||m>8||q>2||(desc.Format!=DXGI_FORMAT_R8G8B8A8_UNORM&&desc.Format!=DXGI_FORMAT_R10G10B10A2_UNORM))return E_INVALIDARG;
        width=desc.Width;height=desc.Height;format=desc.Format;window=target;multiplier=m;quality=q;detect=scene;
        InterlockedExchange(&state.nvfg_initialized,0);InterlockedExchange(&state.nvfg_stage,1);
        HRESULT hr=api.Load();if(FAILED(hr))return hr;
        InterlockedExchange(&state.nvfg_loaded,1);
        hr=gpu.Initialize(device,context);if(FAILED(hr))return hr;
        if(!Cu(api.cuInitFn(0)))return E_FAIL;
        int count{};if(!Cu(api.cuDeviceGetCountFn(&count)))return E_FAIL;
        bool matched=false;CUdevice selected{};const auto luid=gpu.device12->GetAdapterLuid();
        for(int i=0;i<count;++i){CUdevice candidate{};LUID id{};unsigned mask{};
            if(Cu(api.cuDeviceGetFn(&candidate,i))&&Cu(api.cuDeviceGetLuidFn(reinterpret_cast<char*>(&id),&mask,candidate))&&
                id.HighPart==luid.HighPart&&id.LowPart==luid.LowPart){selected=candidate;matched=true;break;}}
        if(!matched)return DXGI_ERROR_NOT_FOUND;
        // Keep provider faults isolated from the CUDA primary context used by
        // other effects. No driver patches or process-wide compatibility hooks.
        if(!Cu(api.createContext(&cuda,CU_CTX_SCHED_AUTO,selected)))return E_FAIL;
        CUcontext old{};if(!Cu(api.cuCtxPopCurrentFn(&old)))return E_FAIL;
        Current current(*this);if(!current.active)return E_FAIL;
        if(!Cu(api.cuStreamCreateFn(&stream,CU_STREAM_NON_BLOCKING)))return E_FAIL;
        D3D12_RESOURCE_DESC texture{};texture.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;texture.Width=width;texture.Height=height;
        texture.DepthOrArraySize=texture.MipLevels=texture.SampleDesc.Count=1;texture.Format=format;
        gpu.device12->GetCopyableFootprints(&texture,0,1,0,&footprint,nullptr,nullptr,&bytes);
        bytes=UINT64(footprint.Footprint.RowPitch)*height;
        for(auto& input:inputs){hr=gpu.Texture(width,height,format,input.a,input.b);if(FAILED(hr))return hr;}
        for(auto& buffer:history){hr=MakeBuffer(buffer,true);if(FAILED(hr))return hr;}
        for(auto& packet:packets){hr=MakeBuffer(packet.original,false);if(FAILED(hr))return hr;
            for(unsigned i=0;i<multiplier-1;++i){hr=MakeBuffer(packet.generated[i],true);if(FAILED(hr))return hr;}}
        hr=gpu.device12->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&producer));
        HANDLE producerHandle{};
        if(SUCCEEDED(hr))hr=gpu.device12->CreateSharedHandle(producer.Get(),nullptr,GENERIC_ALL,nullptr,&producerHandle);
        if(SUCCEEDED(hr))hr=gpu.device11->OpenSharedFence(producerHandle,IID_PPV_ARGS(&inputRelease));
        if(producerHandle)CloseHandle(producerHandle);
        if(SUCCEEDED(hr))hr=gpu.device12->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&completion));
        if(SUCCEEDED(hr))hr=ImportFence(producer.Get(),inputSemaphore);
        if(SUCCEEDED(hr))hr=ImportFence(completion.Get(),outputSemaphore);
        if(SUCCEEDED(hr))hr=MakeCut();if(FAILED(hr))return hr;
        InterlockedExchange(&state.nvfg_stage,2);
        if(!Cv(Protected([&]{return api.create("VideoFrameGeneration",&effect);}))||
            !Cv(api.setStream(effect,"CudaStream",stream))||!Cv(api.setU32(effect,"InputWidth",width))||
            !Cv(api.setU32(effect,"InputHeight",height))||!Cv(api.setU32(effect,"Mode",quality))||
            !Cv(api.setU32(effect,"AutomaticShotChangeDetectionEnabled",0))||
            !Cv(api.setImage(effect,"SrcImage0",history[0].image))||!Cv(api.setImage(effect,"SrcImage1",history[1].image))||
            !Cv(Protected([&]{return api.load(effect);}))||!Cv(api.setU32(effect,"FrameMultiplier",multiplier)))return E_FAIL;
        D3D12_COMMAND_QUEUE_DESC queue{};
        hr=gpu.device12->CreateCommandQueue(&queue,IID_PPV_ARGS(&displayQueue));
        for(auto& batch:displayBatches){
            if(SUCCEEDED(hr))hr=gpu.device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&batch.allocator));
            if(SUCCEEDED(hr))hr=gpu.device12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,batch.allocator.Get(),nullptr,IID_PPV_ARGS(&batch.commands));
            if(SUCCEEDED(hr))hr=batch.commands->Close();
        }
        if(SUCCEEDED(hr))hr=gpu.device12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&displayFence));
        if(SUCCEEDED(hr))hr=CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        DXGI_SWAP_CHAIN_DESC1 sc{};sc.Width=width;sc.Height=height;sc.Format=format;sc.SampleDesc.Count=1;
        sc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;sc.BufferCount=3;sc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sc.Scaling=DXGI_SCALING_STRETCH;sc.AlphaMode=DXGI_ALPHA_MODE_IGNORE;
        ComPtr<IDXGISwapChain1> first;
        if(SUCCEEDED(hr))hr=factory->CreateSwapChainForHwnd(displayQueue.Get(),window,&sc,nullptr,nullptr,&first);
        if(SUCCEEDED(hr))hr=first.As(&swap);
        if(SUCCEEDED(hr))hr=swap->SetColorSpace1(format==DXGI_FORMAT_R10G10B10A2_UNORM?DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        for(unsigned i=0;SUCCEEDED(hr)&&i<3;++i)hr=swap->GetBuffer(i,IID_PPV_ARGS(&back[i]));
        if(FAILED(hr))return hr;
        factory->MakeWindowAssociation(window,DXGI_MWA_NO_ALT_ENTER);
        for(auto* event:{&readyEvent,&displayEvent,&packetEvent,&inputEvent}){
            *event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            if(!*event)return HRESULT_FROM_WIN32(GetLastError());
        }
        initialized=true;
        worker=std::thread([this]{Work();});presenter=std::thread([this]{Display();});
        InterlockedExchange(&state.nvfg_initialized,1);InterlockedExchange(&state.nvfg_stage,3);
        InterlockedIncrement64(&state.nvfg_rebuilds);
        return S_OK;
    }
    void CopyToBuffer(ID3D12GraphicsCommandList* list,ID3D12Resource* texture,ID3D12Resource* buffer){
        D3D12_RESOURCE_BARRIER barriers[]{HgVideoDx12::Barrier(texture,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE),
            HgVideoDx12::Barrier(buffer,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST)};
        list->ResourceBarrier(2,barriers);
        D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=texture;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        b.pResource=buffer;b.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;b.PlacedFootprint=footprint;
        list->CopyTextureRegion(&b,0,0,0,&a,nullptr);
        for(auto& barrier:barriers)std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);list->ResourceBarrier(2,barriers);
    }
    void Cut(Packet& packet,unsigned parity,bool reset){
        if(!detect)return;
        auto* a=history[reset?parity:1-parity].resource.Get();auto* b=history[parity].resource.Get();
        std::vector<D3D12_RESOURCE_BARRIER> barriers{
            HgVideoDx12::Barrier(a,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            HgVideoDx12::Barrier(packet.cut.Get(),D3D12_RESOURCE_STATE_PREDICATION,D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        if(a!=b)barriers.push_back(HgVideoDx12::Barrier(b,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
        gpu.commands->ResourceBarrier(static_cast<UINT>(barriers.size()),barriers.data());
        const unsigned constants[]{width,height,footprint.Footprint.RowPitch,format==DXGI_FORMAT_R10G10B10A2_UNORM?1u:0u,reset?1u:0u};
        gpu.commands->SetComputeRootSignature(cutRoot.Get());gpu.commands->SetPipelineState(cutPso.Get());
        gpu.commands->SetComputeRoot32BitConstants(0,5,constants,0);
        gpu.commands->SetComputeRootShaderResourceView(1,a->GetGPUVirtualAddress());gpu.commands->SetComputeRootShaderResourceView(2,b->GetGPUVirtualAddress());
        gpu.commands->SetComputeRootUnorderedAccessView(3,packet.cut->GetGPUVirtualAddress());gpu.commands->Dispatch(1,1,1);
        for(auto& barrier:barriers)std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
        gpu.commands->ResourceBarrier(static_cast<UINT>(barriers.size()),barriers.data());
    }
    HRESULT Generate(const Job& job,Packet& packet,unsigned parity,bool reset,bool resetSdk){
        // CPU ownership alone does not retire the presenter's queued copies.
        // Wait only when this packet's original/generated/cut slots are reused.
        HRESULT hr=WaitFence(displayFence.Get(),packet.presented,packetEvent);
        if(FAILED(hr))return hr;
        packet.presented=0;
        Current current(*this);if(!current.active)return E_FAIL;
        // A free packet owns its output images. Grow only that packet's pool;
        // changing the frame count never reloads the model or CUDA context.
        for(unsigned i=0;i+1<job.multiplier;++i){
            if(!packet.generated[i].resource)hr=MakeBuffer(packet.generated[i],true);
            if(FAILED(hr))return hr;
        }
        if(multiplier!=job.multiplier){
            if(!Cv(api.setU32(effect,"FrameMultiplier",job.multiplier)))return E_FAIL;
            multiplier=job.multiplier;InterlockedIncrement64(&shared->nvfg_rate_changes);
        }
        // Normally CUDA retirement already covers this list. After an
        // original-only packet, wait here only if this allocator is still in use.
        hr=WaitFence(producer.Get(),signal,packetEvent);
        if(SUCCEEDED(hr))hr=gpu.allocator->Reset();
        if(SUCCEEDED(hr))hr=gpu.commands->Reset(gpu.allocator.Get(),nullptr);
        if(FAILED(hr))return hr;
        CopyToBuffer(gpu.commands.Get(),inputs[job.input].b.Get(),history[parity].resource.Get());
        CopyToBuffer(gpu.commands.Get(),inputs[job.input].b.Get(),packet.original.resource.Get());
        Cut(packet,parity,reset);
        hr=gpu.commands->Close();if(FAILED(hr))return hr;
        hr=gpu.queue->Wait(gpu.fence12.Get(),job.fence);if(FAILED(hr))return hr;
        ID3D12CommandList* lists[]{gpu.commands.Get()};gpu.queue->ExecuteCommandLists(1,lists);
        const auto value=signal+1;
        hr=gpu.queue->Signal(producer.Get(),value);if(FAILED(hr))return hr;
        signal=packet.produced=value;
        packet.count=reset?1:job.multiplier;packet.multiplier=job.multiplier;
        // This copy fence is distinct from the D3D11 input timeline. Keep
        // the last submitted value even if CUDA fails, for safe teardown.
        if(reset)return S_OK;
        CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wait{};wait.params.fence.value=value;
        bool ok=Cu(api.cuWaitExternalSemaphoresAsyncFn(&inputSemaphore,&wait,1,stream));
        // Rebind both inputs once for each NEW pair, never between subframes.
        if(ok)ok=Cv(api.setImage(effect,"SrcImage0",history[1-parity].image))&&
            Cv(api.setImage(effect,"SrcImage1",history[parity].image))&&Cv(api.setU32(effect,"ShotChange",resetSdk?1u:0u));
        for(unsigned sub=1;ok&&sub<job.multiplier;++sub){
            ok=Cv(api.setImage(effect,"DstImage0",packet.generated[sub-1].image))&&Cv(api.setU32(effect,"FrameIndex",sub))&&
                Cv(Protected([&]{return api.run(effect,1);}));
            if(ok)InterlockedIncrement64(&shared->nvfg_generated);
        }
        if(!ok)return E_FAIL;
        CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS done{};done.params.fence.value=value;
        if(!Cu(api.cuSignalExternalSemaphoresAsyncFn(&outputSemaphore,&done,1,stream)))return E_FAIL;
        // This one completion covers both the D3D12 copies/shader and CUDA.
        // Do not put a queue wait behind a value that a fault may never signal.
        return WaitFence(completion.Get(),value,readyEvent,true);
    }
    void Work(){
        unsigned parity=0;UINT64 lastRevision{};std::uint32_t lastTime{};bool historyValid=false,sdkReset=true;
        try{while(!stopping&&!failed){
            Job job{};unsigned packetIndex{};
            {std::unique_lock lock(mutex);changed.wait(lock,[&]{return stopping||failed||(!jobs.empty()&&(!packets[0].busy||!packets[1].busy));});
                if(stopping||failed)break;job=jobs.front();jobs.pop_front();
                if(job.revision!=revision.load()){inputs[job.input].busy=false;continue;}
                packetIndex=packets[0].busy?1u:0u;packets[packetIndex].busy=true;}
            auto& packet=packets[packetIndex];packet.epoch=job.epoch;packet.revision=job.revision;packet.timestamp=job.timing.timestamp_ms;
            packet.rate_milli=job.timing.rate_milli ? job.timing.rate_milli:1000;
            packet.reset=!historyValid||lastRevision!=job.revision||packet.timestamp<=lastTime||packet.timestamp-lastTime>500;
            packet.interval=packet.reset?33u:std::clamp(packet.timestamp-lastTime,4u,500u);
            sdkReset|=packet.reset;
            const auto start=Clock::now();const HRESULT hr=Generate(job,packet,parity,packet.reset,sdkReset);
            const bool ok=SUCCEEDED(hr);
            const auto us=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
            InterlockedExchange(&shared->nvfg_pair_us,static_cast<LONG>(std::min<std::int64_t>(us,0x7fffffff)));
            if(!ok){Fail(hr);break;}
            lastTime=packet.timestamp;lastRevision=job.revision;historyValid=true;parity=1-parity;
            if(!packet.reset)sdkReset=false;
            {std::lock_guard lock(mutex);auto& input=inputs[job.input];
                input.busy=false;input.consumed=packet.reset?packet.produced:0;
                if(CurrentPacket(packet))ready.push_back(packetIndex);
                else packet.busy=false;}
            InterlockedIncrement64(&shared->nvfg_submissions);changed.notify_all();
        }}catch(...){Fail(E_UNEXPECTED);}
    }
    bool CurrentPacket(const Packet& packet)const{
        return !stopping&&!failed&&packet.revision==revision.load()&&
            packet.epoch==InterlockedCompareExchange(&shared->history_epoch,0,0)&&
            InterlockedCompareExchange(&shared->xess_fg_enabled,0,0);
    }
    HRESULT Draw(Packet& packet,unsigned index){
        const auto backIndex=swap->GetCurrentBackBufferIndex();
        auto& batch=displayBatches[backIndex];
        HRESULT hr=WaitFence(displayFence.Get(),batch.pending,displayEvent);
        if(FAILED(hr)||!CurrentPacket(packet))return FAILED(hr)?hr:S_FALSE;
        const auto& displayCommands=batch.commands;
        hr=batch.allocator->Reset();if(SUCCEEDED(hr))hr=displayCommands->Reset(batch.allocator.Get(),nullptr);
        if(FAILED(hr))return hr;
        const bool generated=index+1<packet.count;
        auto* source=generated?packet.generated[index].resource.Get():packet.original.resource.Get();
        auto* target=back[backIndex].Get();
        D3D12_RESOURCE_BARRIER barriers[]{HgVideoDx12::Barrier(source,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE),
            HgVideoDx12::Barrier(target,D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_COPY_DEST)};
        displayCommands->ResourceBarrier(2,barriers);
        D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=source;a.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;a.PlacedFootprint=footprint;
        b.pResource=target;b.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        if(generated&&detect)displayCommands->SetPredication(packet.cut.Get(),0,D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
        displayCommands->CopyTextureRegion(&b,0,0,0,&a,nullptr);
        if(generated&&detect){
            auto barrier=HgVideoDx12::Barrier(packet.original.resource.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
            displayCommands->ResourceBarrier(1,&barrier);
            displayCommands->SetPredication(packet.cut.Get(),0,D3D12_PREDICATION_OP_EQUAL_ZERO);
            a.pResource=packet.original.resource.Get();displayCommands->CopyTextureRegion(&b,0,0,0,&a,nullptr);
            displayCommands->SetPredication(nullptr,0,D3D12_PREDICATION_OP_EQUAL_ZERO);
            std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);displayCommands->ResourceBarrier(1,&barrier);
        }
        for(auto& barrier:barriers)std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
        displayCommands->ResourceBarrier(2,barriers);hr=displayCommands->Close();if(FAILED(hr))return hr;
        ID3D12CommandList* lists[]{displayCommands.Get()};displayQueue->ExecuteCommandLists(1,lists);
        // Record retirement even when Present fails. Submitted commands still
        // hold references to this packet, back buffer and allocator.
        hr=swap->Present(0,0);
        const auto value=displaySignal+1;
        const HRESULT retire=displayQueue->Signal(displayFence.Get(),value);
        if(FAILED(retire))return retire;
        displaySignal=batch.pending=packet.presented=value;
        if(SUCCEEDED(hr)){InterlockedIncrement64(&shared->nvfg_frames);
            if(CurrentPacket(packet)){
                InterlockedExchange(&shared->nvfg_ready_epoch,packet.epoch);
                InterlockedExchange64(&shared->xess_fg_last_tick,static_cast<LONG64>(GetTickCount64()));
                if(!packet.reset){
                    const double pts=packet.timestamp-static_cast<double>(packet.interval)*
                        (packet.count-1-index)/packet.multiplier;
                    presentation_clock.Presented(swap.Get(),*shared,packet.epoch,pts,packet.rate_milli);
                }
            }}
        return hr;
    }
    void Display(){
        try{while(!stopping&&!failed){
            unsigned index{};
            {std::unique_lock lock(mutex);changed.wait(lock,[&]{return stopping||failed||!ready.empty();});
                if(stopping||failed)break;
                while(ready.size()>1){auto& old=packets[ready.front()];ready.pop_front();old.busy=false;
                    InterlockedAdd64(&shared->nvfg_dropped,old.count);InterlockedIncrement64(&shared->nvfg_replaced_packets);}
                index=ready.front();ready.pop_front();}
            auto& packet=packets[index];
            double media{};
            if(HgVideoClockNow(*shared,packet.epoch,media) && (media-packet.timestamp)*1000.0/packet.rate_milli>500){
                {std::lock_guard lock(mutex);packet.busy=false;}
                InterlockedAdd64(&shared->nvfg_dropped,packet.count);changed.notify_all();continue;
            }
            // The first frame of a timeline is only a GPU copy. Record its
            // producer dependency on the display queue instead of waking the
            // submission worker just to acknowledge a completed copy.
            if(packet.reset&&CurrentPacket(packet)){
                const HRESULT hr=displayQueue->Wait(producer.Get(),packet.produced);
                if(FAILED(hr)){Fail(hr);break;}
            }
            // Start the available pair now, with no two-frame preroll or
            // extra source interval after CUDA completion. Media rate applies
            // to wall-clock spacing; generated frames retain their source PTS.
            const auto start=Clock::now();
            const double step_ms=static_cast<double>(packet.interval)*1000.0/(packet.rate_milli*packet.multiplier);
            for(unsigned i=0;i<packet.count&&!stopping&&!failed;++i){
                if(!CurrentPacket(packet))break;
                auto due=start+std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double,std::milli>(i*step_ms));
                const auto now=Clock::now();
                if(i+1<packet.count&&now>due+std::chrono::duration<double,std::milli>(std::max(2.0,step_ms))){InterlockedIncrement64(&shared->nvfg_dropped);continue;}
                {std::unique_lock lock(mutex);changed.wait_until(lock,due,[&]{return !CurrentPacket(packet)||!ready.empty();});
                    if(!ready.empty()){InterlockedAdd64(&shared->nvfg_dropped,packet.count-i);break;}}
                if(!CurrentPacket(packet))break;
                const auto hr=Draw(packet,i);InterlockedExchange(&shared->nvfg_present_result,hr);
                if(FAILED(hr)){Fail(hr);break;}
                if(hr==S_FALSE)break;
            }
            {std::lock_guard lock(mutex);packet.busy=false;}changed.notify_all();
        }}catch(...){Fail(E_UNEXPECTED);}
    }
    HRESULT Submit(ID3D11Device* device,ID3D11DeviceContext* context,ID3D11Texture2D* color,HgVsrShared& state,const HgVideoTiming& timing){
        HRESULT hr=Initialize(device,context,color,state);if(FAILED(hr)){Fail(hr);return hr;}
        std::lock_guard lock(mutex);
        const auto epoch=InterlockedCompareExchange(&state.history_epoch,0,0);
        const bool discontinuity=source_valid&&(timing.timestamp_ms<source_timing.timestamp_ms||
            timing.timestamp_ms-source_timing.timestamp_ms>500||timing.rate_milli!=source_timing.rate_milli||
            (timing.source_frame&&source_timing.source_frame&&timing.source_frame<source_timing.source_frame));
        if(!source_valid||epoch!=source_epoch||discontinuity){
            ++revision;source_epoch=epoch;source_valid=true;
            for(const auto& job:jobs)inputs[job.input].busy=false;
            jobs.clear();for(const auto index:ready)packets[index].busy=false;ready.clear();
            InterlockedExchange(&state.nvfg_ready_epoch,-1);
            InterlockedExchange(&state.video_latency_epoch,-1);
            InterlockedIncrement64(&state.nvfg_timeline_resets);changed.notify_all();
        }
        source_timing=timing;
        // Reuse a not-yet-consumed input slot for the latest source image.
        // Keeping old queued work while dropping new frames increases A/V lag.
        if(!jobs.empty()){
            inputs[jobs.back().input].busy=false;jobs.pop_back();
            InterlockedIncrement64(&state.nvfg_dropped);InterlockedIncrement64(&state.nvfg_replaced_inputs);
        }
        const auto slot=!inputs[0].busy?0u:!inputs[1].busy?1u:2u;
        if(slot==2){InterlockedIncrement64(&state.nvfg_dropped);return S_FALSE;}
        const auto value=++inputSignal;
        // Enqueue allocation before introducing the producer dependency.
        jobs.push_back({slot,static_cast<unsigned>(InterlockedCompareExchange(&state.nvfg_multiplier,0,0)),timing,value,revision.load(),epoch});
        auto& input=inputs[slot];input.busy=true;
        if(input.consumed)hr=gpu.context11->Wait(inputRelease.Get(),input.consumed);
        if(SUCCEEDED(hr)){
            input.consumed=0;
            context->CopyResource(input.a.Get(),color);
            hr=gpu.context11->Signal(gpu.fence11.Get(),value);context->Flush();
            if(SUCCEEDED(hr))inputPending=value;
        }
        if(FAILED(hr)){inputs[slot].busy=false;jobs.pop_back();return hr;}
        changed.notify_all();return S_OK;
    }
    void Shutdown(){
        stopping=true;changed.notify_all();if(worker.joinable())worker.join();if(presenter.joinable())presenter.join();
        initialized=false;jobs.clear();ready.clear();
        // Both threads are stopped, but copies and Presents can still use the
        // input/packet memory and back buffers. Drain each queue before freeing it.
        if(signal)WaitFence(producer.Get(),signal,packetEvent);
        if(displaySignal)WaitFence(displayFence.Get(),displaySignal,displayEvent);
        if(inputPending)WaitFence(gpu.fence12.Get(),inputPending,inputEvent);
        if(cuda){{Current current(*this);if(current.active){
            if(stream)api.cuStreamSynchronizeFn(stream);
            if(effect){Protected([&]{api.destroy(effect);return 0;});effect=nullptr;}
            for(auto& h:history)FreeBuffer(h);
            for(auto& p:packets){for(auto& b:p.generated)FreeBuffer(b);FreeBuffer(p.original);p.cut.Reset();p.busy=false;}
            if(inputSemaphore)api.cuDestroyExternalSemaphoreFn(inputSemaphore);
            if(outputSemaphore)api.cuDestroyExternalSemaphoreFn(outputSemaphore);
            if(stream)api.cuStreamDestroyFn(stream);
        }}
        api.cuCtxDestroyFn(cuda);cuda=nullptr;}
        inputSemaphore=outputSemaphore=nullptr;stream=nullptr;effect=nullptr;
        for(auto& i:inputs)i={};
        for(auto& p:packets)p={};
        presentation_clock.Reset();back={};swap.Reset();factory.Reset();displayBatches={};displayQueue.Reset();
        producer.Reset();inputRelease.Reset();completion.Reset();displayFence.Reset();cutRoot.Reset();cutPso.Reset();
        for(auto* event:{&readyEvent,&displayEvent,&packetEvent,&inputEvent}){
            if(*event)CloseHandle(*event);
            *event=nullptr;
        }
        signal=displaySignal=inputPending=0; // The retained inputSignal stays monotonic across rebuilds.
        source_valid=false;
        if(shared)InterlockedExchange(&shared->nvfg_initialized,0);
        if(shared)InterlockedExchange(&shared->nvfg_ready_epoch,-1);
        if(shared)InterlockedExchange(&shared->video_latency_epoch,-1);
    }
};

bool HgNvFgRuntimePresent(){
    for(const auto name:kLibraries){const auto a=GetFileAttributesW((Directory()+name).c_str());if(a==INVALID_FILE_ATTRIBUTES||(a&FILE_ATTRIBUTE_DIRECTORY))return false;}return true;
}
HgNvFg::HgNvFg():impl_(std::make_unique<Impl>()){}
HgNvFg::~HgNvFg()=default;
void HgNvFg::Suspend(){if(impl_->initialized||impl_->cuda)impl_->Shutdown();}
HRESULT HgNvFg::Present(ID3D11Device* d,ID3D11DeviceContext* c,ID3D11Texture2D* t,HgVsrShared& s,const HgVideoTiming& time){return impl_->Submit(d,c,t,s,time);}
