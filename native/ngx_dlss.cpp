// Same-resolution DLSS Neural Rendering stage. Feature 18 texture and parameter
// conventions follow Resolve-DLSS5 (MIT, Copyright (c) 2026 Jay).
// Resolve the feature DLL directly; its caller-name query is handled by the
// same DLL-local compatibility hook as the original Magpie integration.
#include "ngx_dlss.h"
#include "ngx_vsr.h"
#include "video_hdr_proxy.h"
#include "video_texture_share.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>
#include "nvsdk_ngx.h"

namespace {
using Microsoft::WRL::ComPtr;
using Result = NVSDK_NGX_Result;
constexpr auto kFeature = static_cast<NVSDK_NGX_Feature>(18);
constexpr unsigned long long kSnippetApplicationId = 0x0876232Cull;
using SnippetInit = Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*,
    NVSDK_NGX_Version, const NVSDK_NGX_Parameter*);
using SnippetCreate = Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
    NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using SnippetEvaluate = Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
    const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
using SnippetRelease = Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using SnippetShutdown = Result(NVSDK_CONV*)(ID3D12Device*);
using ModuleName = DWORD(WINAPI*)(HMODULE, LPWSTR, DWORD);
constexpr char kProjectId[] = "90675460-b611-46fa-9b36-758d7f2bd412";
constexpr char kEngineVersion[] = "hongguo-1.2.32";
constexpr const char* kSubrects[][4]{
    {"DLSSNR.ColorSubrectBaseX", "DLSSNR.ColorSubrectBaseY", "DLSSNR.ColorSubrectWidth", "DLSSNR.ColorSubrectHeight"},
    {"DLSSNR.OutputSubrectBaseX", "DLSSNR.OutputSubrectBaseY", "DLSSNR.OutputSubrectWidth", "DLSSNR.OutputSubrectHeight"},
    {"DLSSNR.MVecSubrectBaseX", "DLSSNR.MVecSubrectBaseY", "DLSSNR.MVecSubrectWidth", "DLSSNR.MVecSubrectHeight"},
    {"DLSSNR.DepthSubrectBaseX", "DLSSNR.DepthSubrectBaseY", "DLSSNR.DepthSubrectWidth", "DLSSNR.DepthSubrectHeight"},
};
std::atomic<DWORD> g_fault{};
HMODULE g_caller{};
ModuleName g_original_module_name{};
void* volatile* g_module_name_slot{};
thread_local std::vector<IUnknown*>* g_retired_resources{};

bool Success(Result result) { return result == NVSDK_NGX_Result_Success; }
void Log(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) { OutputDebugStringA(message); }

DWORD WINAPI CallerModuleName(HMODULE module, LPWSTR name, DWORD size) noexcept {
    if (module != g_caller) return g_original_module_name(module, name, size);
    constexpr wchar_t caller[] = L"nvngx.dll";
    if (!name || !size) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return 0; }
    constexpr DWORD length = _countof(caller) - 1;
    const DWORD copied = size > length ? length : size - 1;
    std::memcpy(name, caller, copied * sizeof(wchar_t));
    name[copied] = 0;
    if (size <= length) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return size; }
    return length;
}

bool InstallCallerCompatibility(HMODULE library) {
    if (g_module_name_slot) return *g_module_name_slot == reinterpret_cast<void*>(&CallerModuleName);
    auto* base = reinterpret_cast<BYTE*>(library);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    const auto imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!imports.VirtualAddress || imports.VirtualAddress >= nt->OptionalHeader.SizeOfImage ||
            imports.Size > nt->OptionalHeader.SizeOfImage - imports.VirtualAddress) return false;
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress);
    const auto* end = base + imports.VirtualAddress + imports.Size;
    for (; reinterpret_cast<BYTE*>(descriptor + 1) <= end && descriptor->Name; ++descriptor) {
        if (!descriptor->OriginalFirstThunk || !descriptor->FirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->OriginalFirstThunk);
        auto* addresses = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++addresses) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const auto* symbol = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(symbol->Name), "GetModuleFileNameW")) continue;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<LPCWSTR>(&CallerModuleName), &g_caller)) return false;
            auto* slot = reinterpret_cast<void* volatile*>(&addresses->u1.Function);
            DWORD protection{};
            if (!*slot || !VirtualProtect(const_cast<void**>(slot), sizeof(void*), PAGE_READWRITE, &protection)) return false;
            g_original_module_name = reinterpret_cast<ModuleName>(*slot);
            InterlockedExchangePointer(slot, reinterpret_cast<void*>(&CallerModuleName));
            g_module_name_slot = slot;
            DWORD ignored{};
            VirtualProtect(const_cast<void**>(slot), sizeof(void*), protection, &ignored);
            return true;
        }
    }
    return false;
}

void RestoreCallerCompatibility() {
    if (!g_module_name_slot) return;
    DWORD protection{};
    if (!VirtualProtect(const_cast<void**>(g_module_name_slot), sizeof(void*), PAGE_READWRITE, &protection)) return;
    InterlockedCompareExchangePointer(g_module_name_slot, reinterpret_cast<void*>(g_original_module_name),
        reinterpret_cast<void*>(&CallerModuleName));
    DWORD ignored{};
    VirtualProtect(const_cast<void**>(g_module_name_slot), sizeof(void*), protection, &ignored);
    g_module_name_slot = nullptr;
}

void NVSDK_CONV RetireResource(IUnknown* resource) noexcept {
    if (!resource) return;
    if (!g_retired_resources) { resource->Release(); return; }
    try { g_retired_resources->push_back(resource); }
    catch (...) { /* Keep the original reference alive if retirement cannot be queued. */ }
}

struct ResourceRetirement {
    std::vector<IUnknown*>* previous;
    explicit ResourceRetirement(std::vector<IUnknown*>& pending) : previous(g_retired_resources) {
        g_retired_resources = &pending;
    }
    ~ResourceRetirement() { g_retired_resources = previous; }
};

template<class Function> Result Guard(const Function& function) noexcept {
    __try { return function(); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        g_fault.store(GetExceptionCode());
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}
Result NVSDK_CONV ScalingRatio(NVSDK_NGX_Parameter* parameters) noexcept {
    if (!parameters) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    return Guard([&] { parameters->Set("DLSSNR.ScalingRatio", 1.0f); return NVSDK_NGX_Result_Success; });
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}
} // namespace

struct HgNgxDlss::Impl {
    struct CommandBatch {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commands;
        UINT64 pending{};
        std::vector<IUnknown*> retired;
        // Bound D3D12 views and their originating textures must survive until
        // this batch's fence, including across a host resize or order switch.
        std::array<ComPtr<ID3D11Texture2D>, 3> textures11;
        std::array<ComPtr<ID3D12Resource>, 3> textures12;
    };
    std::array<CommandBatch, 2> batches;
    std::size_t batch_index{};
    ComPtr<ID3D11Device5> device11;
    ComPtr<ID3D11DeviceContext4> context11;
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    ComPtr<ID3D11Fence> fence11;
    ComPtr<ID3D12Fence> fence12;
    HANDLE completion{};
    UINT64 fence_value{};
    std::wstring runtime_path;
    HMODULE library{};
    SnippetInit snippet_init{};
    SnippetCreate snippet_create{};
    SnippetEvaluate snippet_evaluate{};
    SnippetRelease snippet_release{};
    SnippetShutdown snippet_shutdown{};
    Result initialize_result{NVSDK_NGX_Result_FAIL_NotInitialized};
    bool attempted_init{}, core_ready{}, snippet_ready{};
    NVSDK_NGX_Parameter* parameters{};
    NVSDK_NGX_Handle* feature{};
    bool history{};
    UINT width{}, height{}, preset{};
    DXGI_FORMAT host_format{};
    LONG history_epoch{};
    std::array<ComPtr<ID3D11Texture2D>, 4> shared11;
    std::array<ComPtr<ID3D12Resource>, 4> shared12;
    HgHdrProxy hdr_proxy;
    HgFrameGuidance guidance;

    ~Impl() {
        // The production renderer owns this object for the host's lifetime.
        // Explicit test destruction is safe after the last submitted fence.
        if (!g_fault.load() && SUCCEEDED(Drain())) {
            ResetFeature();
            if (snippet_ready) Guard([&] { return snippet_shutdown(device12.Get()); });
            RestoreCallerCompatibility();
            if (core_ready) Guard([&] { return NVSDK_NGX_D3D12_Shutdown1(device12.Get()); });
        }
        if (completion) CloseHandle(completion);
    }

    void ResetFeature() {
        // Feature/preset/size changes may arrive while the previous GPU submission is still executing.
        if (FAILED(Drain())) return;
        if (feature) Guard([&] { return snippet_release(feature); });
        feature = nullptr;
        if (parameters) Guard([&] { return NVSDK_NGX_D3D12_DestroyParameters(parameters); });
        parameters = nullptr;
        history = false;
    }

    Result Initialize(ID3D11Device* incoming, ID3D11DeviceContext* context, HgVsrShared& shared) {
        if (!attempted_init) {
            attempted_init = true;
            initialize_result = TryInitialize(incoming, context, shared);
        }
        return initialize_result;
    }

    Result TryInitialize(ID3D11Device* incoming, ID3D11DeviceContext* context, HgVsrShared& shared) {
        InterlockedExchange(&shared.dlss_stage, 1);
        const auto directory = HgNgxDirectory();
        if (directory.empty()) return NVSDK_NGX_Result_FAIL_FeatureNotFound;
        runtime_path = directory + L"nvngx_dlssnr.dll";
        const auto attributes = GetFileAttributesW(runtime_path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || attributes & FILE_ATTRIBUTE_DIRECTORY)
            return NVSDK_NGX_Result_FAIL_FeatureNotFound;
        library = LoadLibraryExW(runtime_path.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library) {
            InterlockedExchange(&shared.last_win32_error, static_cast<LONG>(GetLastError()));
            return NVSDK_NGX_Result_FAIL_FeatureNotFound;
        }
        InterlockedExchange(&shared.dlss_sdk_loaded, 1);
        snippet_init = reinterpret_cast<SnippetInit>(GetProcAddress(library, "NVSDK_NGX_D3D12_Init_Ext"));
        snippet_create = reinterpret_cast<SnippetCreate>(GetProcAddress(library, "NVSDK_NGX_D3D12_CreateFeature"));
        snippet_evaluate = reinterpret_cast<SnippetEvaluate>(GetProcAddress(library, "NVSDK_NGX_D3D12_EvaluateFeature"));
        snippet_release = reinterpret_cast<SnippetRelease>(GetProcAddress(library, "NVSDK_NGX_D3D12_ReleaseFeature"));
        snippet_shutdown = reinterpret_cast<SnippetShutdown>(GetProcAddress(library, "NVSDK_NGX_D3D12_Shutdown1"));
        if (!snippet_init || !snippet_create || !snippet_evaluate || !snippet_release || !snippet_shutdown ||
                !InstallCallerCompatibility(library)) return NVSDK_NGX_Result_FAIL_FeatureNotFound;
        InterlockedExchange(&shared.dlss_stage, 2);
        HRESULT hr = incoming->QueryInterface(IID_PPV_ARGS(&device11));
        if (SUCCEEDED(hr)) hr = context->QueryInterface(IID_PPV_ARGS(&context11));
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(hr)) hr = incoming->QueryInterface(IID_PPV_ARGS(&dxgi));
        if (SUCCEEDED(hr)) hr = dxgi->GetAdapter(&adapter);
        if (FAILED(hr)) return static_cast<Result>(hr);
        const wchar_t* paths[]{directory.c_str()};
        NVSDK_NGX_FeatureCommonInfo info{};
        info.PathListInfo.Path = paths;
        info.PathListInfo.Length = 1;
        info.LoggingInfo.LoggingCallback = Log;
        info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
        info.LoggingInfo.DisableOtherLoggingSinks = true;
        const auto data = directory + L"ngx-data";
        hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12));
        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (SUCCEEDED(hr)) hr = device12->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue));
        for (auto& batch : batches) {
            if (SUCCEEDED(hr)) hr = device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&batch.allocator));
            if (SUCCEEDED(hr)) hr = device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                batch.allocator.Get(), nullptr, IID_PPV_ARGS(&batch.commands));
            if (SUCCEEDED(hr)) hr = batch.commands->Close();
            batch.retired.reserve(64);
        }
        if (SUCCEEDED(hr)) hr = device11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence11));
        HANDLE fence_handle{};
        if (SUCCEEDED(hr)) hr = fence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fence_handle);
        if (SUCCEEDED(hr)) hr = device12->OpenSharedHandle(fence_handle, IID_PPV_ARGS(&fence12));
        if (fence_handle) CloseHandle(fence_handle);
        if (SUCCEEDED(hr)) {
            completion = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!completion) hr = HRESULT_FROM_WIN32(GetLastError());
        }
        if (FAILED(hr)) return static_cast<Result>(hr);
        InterlockedExchange(&shared.dlss_stage, 3);
        auto result = Guard([&] { return NVSDK_NGX_D3D12_Init_with_ProjectID(kProjectId,
            NVSDK_NGX_ENGINE_TYPE_CUSTOM, kEngineVersion, data.c_str(), device12.Get(), &info, NVSDK_NGX_Version_API); });
        core_ready = Success(result);
        if (!core_ready) return result;
        // The core supplies parameter blocks; Feature 18 is initialized and
        // evaluated through the exports of nvngx_dlssnr.dll itself.
        InterlockedExchange(&shared.dlss_stage, 4);
        result = Guard([&] { return snippet_init(kSnippetApplicationId, data.c_str(),
            device12.Get(), NVSDK_NGX_Version_API, nullptr); });
        snippet_ready = Success(result);
        return result;
    }

    HRESULT SharedTexture(UINT w, UINT h, DXGI_FORMAT format, std::size_t slot) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w; desc.Height = h; desc.MipLevels = 1; desc.ArraySize = 1;
        desc.Format = format; desc.SampleDesc.Count = 1; desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        desc.MiscFlags = kHgVideoSharedTextureFlags;
        HRESULT hr = device11->CreateTexture2D(&desc, nullptr, &shared11[slot]);
        return SUCCEEDED(hr) ? HgVideoOpenSharedTexture(device12.Get(), shared11[slot].Get(), shared12[slot]) : hr;
    }

    HRESULT WaitAndRetire(CommandBatch& batch) {
        if (!batch.pending) return S_OK;
        HRESULT hr = S_OK;
        const auto completed = fence12->GetCompletedValue();
        if (completed == UINT64_MAX) hr = DXGI_ERROR_DEVICE_REMOVED;
        else if (completed < batch.pending) {
            hr = fence12->SetEventOnCompletion(batch.pending, completion);
            if (SUCCEEDED(hr) && WaitForSingleObject(completion, 45000) != WAIT_OBJECT_0)
                hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            if (SUCCEEDED(hr) && fence12->GetCompletedValue() == UINT64_MAX) hr = DXGI_ERROR_DEVICE_REMOVED;
        }
        if (FAILED(hr)) { g_fault.store(static_cast<DWORD>(hr)); return hr; }
        for (auto* resource : batch.retired) resource->Release();
        batch.retired.clear();
        batch.textures12 = {};
        batch.textures11 = {};
        batch.pending = 0;
        return S_OK;
    }

    HRESULT Drain() {
        for (auto& batch : batches) {
            const HRESULT hr = WaitAndRetire(batch);
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }

    HRESULT BeginCommands() {
        batch_index = (batch_index + 1) % batches.size();
        auto& batch = batches[batch_index];
        HRESULT hr = WaitAndRetire(batch);
        if (FAILED(hr)) return hr;
        allocator = batch.allocator;
        commands = batch.commands;
        hr = allocator->Reset();
        return SUCCEEDED(hr) ? commands->Reset(allocator.Get(), nullptr) : hr;
    }

    HRESULT SubmitAndRetire(bool wait_cpu) {
        HRESULT hr = commands->Close();
        if (FAILED(hr)) return hr;
        ID3D12CommandList* lists[]{commands.Get()};
        queue->ExecuteCommandLists(1, lists);
        auto& batch = batches[batch_index];
        batch.pending = ++fence_value;
        hr = queue->Signal(fence12.Get(), batch.pending);
        if (SUCCEEDED(hr)) {
            // Queue the dependent VSR/HDR/copy immediately. Do not park the CPU
            // between NR and the following D3D11 stage. Allocator/resources are
            // retired on their fence before the next NR recording or rebuild.
            hr = wait_cpu ? WaitAndRetire(batch) : context11->Wait(fence11.Get(), batch.pending);
        }
        if (FAILED(hr)) g_fault.store(static_cast<DWORD>(hr));
        return hr;
    }

    Result EnsureResources(ID3D11Texture2D* input, HgDlssParameters settings, HgVsrShared& shared) {
        D3D11_TEXTURE2D_DESC desc{};
        input->GetDesc(&desc);
        if (feature && width == desc.Width && height == desc.Height && preset == settings.preset &&
                host_format == desc.Format) return NVSDK_NGX_Result_Success;
        InterlockedExchange(&shared.dlss_stage, 5);
        ResetFeature();
        if (g_fault.load()) return NVSDK_NGX_Result_FAIL_PlatformError;
        for (auto& resource : shared11) resource.Reset();
        for (auto& resource : shared12) resource.Reset();
        width = desc.Width; height = desc.Height; preset = settings.preset; host_format = desc.Format;
        HRESULT hr = SharedTexture(width, height, DXGI_FORMAT_R32_FLOAT, 3);
        ComPtr<ID3D11UnorderedAccessView> depth_uav;
        if (SUCCEEDED(hr)) hr = device11->CreateUnorderedAccessView(shared11[3].Get(), nullptr, &depth_uav);
        if (FAILED(hr)) return static_cast<Result>(hr);
        // Neutral SDR depth is zero; preserve the HDR proxy's one convention.
        const float depth = host_format == DXGI_FORMAT_R10G10B10A2_UNORM ? 1.0f : 0.0f;
        const float flat_depth[4]{depth, depth, depth, depth};
        context11->ClearUnorderedAccessViewFloat(depth_uav.Get(), flat_depth);
        auto result = Guard([&] { return NVSDK_NGX_D3D12_AllocateParameters(&parameters); });
        if (!Success(result)) return result;
        result = Guard([&] {
            for (const char* name : {"DLSSNR.Width", "DLSSNR.InputWidth", "DLSSNR.OutputWidth", "DLSSNR.Output.Width", "Width"})
                parameters->Set(name, width);
            for (const char* name : {"DLSSNR.Height", "DLSSNR.InputHeight", "DLSSNR.OutputHeight", "DLSSNR.Output.Height", "Height"})
                parameters->Set(name, height);
            parameters->Set("DLSSNR.Upscaling", 0u);
            parameters->Set("DLSSNR.Scale", 1.0f);
            parameters->Set("DLSSNR.ScalingRatio", 1.0f);
            parameters->Set("DLSSNRComputeScalingRatioCallback", reinterpret_cast<void*>(&ScalingRatio));
            parameters->Set("DLSSNR.Hint.Render.Preset", static_cast<int>(preset));
            parameters->Set("PerfQualityValue", static_cast<int>(NVSDK_NGX_PerfQuality_Value_Balanced));
            parameters->Set("CreationNodeMask", 1u); parameters->Set("VisibilityNodeMask", 1u);
            parameters->Set(NVSDK_NGX_Parameter_ResourceReleaseCallback, reinterpret_cast<void*>(&RetireResource));
            return NVSDK_NGX_Result_Success;
        });
        if (!Success(result)) return result;
        hr = BeginCommands();
        if (FAILED(hr)) return static_cast<Result>(hr);
        {
            ResourceRetirement retirement(batches[batch_index].retired);
            result = Guard([&] { return snippet_create(commands.Get(), kFeature, parameters, &feature); });
        }
        if (g_fault.load()) return result;
        hr = SubmitAndRetire(true);
        if (FAILED(hr)) return static_cast<Result>(hr);
        if (!Success(result) || !feature) {
            ResetFeature();
            return Success(result) ? NVSDK_NGX_Result_FAIL_FeatureNotFound : result;
        }
        InterlockedExchange(&shared.dlss_sdk_initialized, 1);
        return result;
    }

    HRESULT BindSurface(ID3D11Texture2D* texture, DXGI_FORMAT format, std::size_t slot,
            bool allow_direct, ComPtr<ID3D12Resource>& view, bool& direct) {
        direct = false;
        if (allow_direct) {
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            if (desc.Width == width && desc.Height == height && desc.Format == format &&
                    desc.MipLevels == 1 && desc.ArraySize == 1 && desc.SampleDesc.Count == 1 &&
                    (slot != 1 || (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) &&
                    SUCCEEDED(HgVideoOpenSharedTexture(device12.Get(), texture, view))) {
                direct = slot != 1 || (view->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                if (direct) return S_OK;
            }
        }
        if (!shared12[slot]) {
            const auto hr = SharedTexture(width, height, format, slot);
            if (FAILED(hr)) return hr;
        }
        view = shared12[slot];
        return S_OK;
    }

    Result Render(ID3D11Texture2D* input, ID3D11Texture2D* output, HgVsrShared& shared, const HgVideoTiming& timing,
            const HgVideoMotion* prepared_motion) {
        if (g_fault.load()) return NVSDK_NGX_Result_FAIL_PlatformError;
        const auto settings = HgDlssReadParameters(shared);
        if (!HgDlssValidParameters(settings)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        auto result = EnsureResources(input, settings, shared);
        if (!Success(result)) return result;
        const LONG epoch = InterlockedCompareExchange(&shared.history_epoch, 0, 0);
        if (epoch != history_epoch) { history = false; history_epoch = epoch; }
        const bool hdr = host_format == DXGI_FORMAT_R10G10B10A2_UNORM;
        if (!hdr && host_format != DXGI_FORMAT_R8G8B8A8_UNORM) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        InterlockedExchange(&shared.dlss_stage, 6);
        const auto hdr_settings = HgHdrReadParameters(shared);
        const float peak = static_cast<float>(hdr_settings.peak_nits);
        std::array<ComPtr<ID3D12Resource>, 4> resources;
        bool direct_input{}, direct_output{}, direct_motion{};
        // The pipeline uses distinct input/output textures. Keep copy-in/out
        // semantics for callers that provide an aliased target.
        const bool allow_direct = !hdr && input != output;
        HRESULT hr = BindSurface(input, DXGI_FORMAT_R8G8B8A8_UNORM, 0, allow_direct, resources[0], direct_input);
        if (SUCCEEDED(hr)) hr = BindSurface(output, DXGI_FORMAT_R8G8B8A8_UNORM, 1, allow_direct, resources[1], direct_output);
        if (FAILED(hr)) return static_cast<Result>(hr);
        if (hdr) {
            hr = hdr_proxy.Encode(context11.Get(), input, shared11[0].Get(), peak);
            if (FAILED(hr)) return static_cast<Result>(hr);
        }
        auto* color = hdr ? shared11[0].Get() : input;
        if (!hdr && !direct_input) context11->CopyResource(shared11[0].Get(), input);
        ID3D11Texture2D* motion{};
        bool reset_guidance{};
        HRESULT guidance_result=S_OK;
        if (prepared_motion && prepared_motion->texture) {
            D3D11_TEXTURE2D_DESC d{}; prepared_motion->texture->GetDesc(&d);
            if (d.Width!=width || d.Height!=height || d.Format!=DXGI_FORMAT_R16G16_FLOAT)
                return NVSDK_NGX_Result_FAIL_InvalidParameter;
            motion=prepared_motion->texture; reset_guidance=prepared_motion->reset;
        } else guidance_result = guidance.Evaluate(device11.Get(), context11.Get(), color,
            shared, settings.use_motion != 0, timing, &motion, &reset_guidance);
        if (FAILED(guidance_result)) return static_cast<Result>(guidance_result);
        if (reset_guidance) history = false;
        hr = BindSurface(motion, DXGI_FORMAT_R16G16_FLOAT, 2, true, resources[2], direct_motion);
        if (FAILED(hr)) return static_cast<Result>(hr);
        if (!direct_motion) context11->CopyResource(shared11[2].Get(), motion);
        resources[3] = shared12[3];
        const auto ready = ++fence_value;
        hr = context11->Signal(fence11.Get(), ready);
        context11->Flush();
        if (SUCCEEDED(hr)) hr = queue->Wait(fence12.Get(), ready);
        if (SUCCEEDED(hr)) hr = BeginCommands();
        if (FAILED(hr)) return static_cast<Result>(hr);
        std::array<D3D12_RESOURCE_BARRIER,4> before;
        for (std::size_t i=0;i<before.size();++i) before[i] = Transition(resources[i].Get(),
            D3D12_RESOURCE_STATE_COMMON, i==1 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        commands->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
        result = Guard([&] {
            parameters->Set("DLSSNR.Color", resources[0].Get());
            parameters->Set("DLSSNR.Output", resources[1].Get());
            parameters->Set("DLSSNR.MVec", resources[2].Get());
            parameters->Set("DLSSNR.Depth", resources[3].Get());
            for (const auto& row : kSubrects) {
                parameters->Set(row[0], 0u); parameters->Set(row[1], 0u);
                parameters->Set(row[2], width); parameters->Set(row[3], height);
            }
            parameters->Set("DLSSNR.MVecScaleX", 1.0f); parameters->Set("DLSSNR.MVecScaleY", 1.0f);
            parameters->Set("DLSSNR.DepthInverted", 1);
            parameters->Set("DLSS.Indicator.Invert.X.Axis", 0); parameters->Set("DLSS.Indicator.Invert.Y.Axis", 0);
            parameters->Set("DLSSNR.Enabled", 1); parameters->Set("DLSSNR.Reset", history ? 0 : 1);
            parameters->Set("DLSSNR.Style", static_cast<int>(settings.style));
            parameters->Set("DLSSNR.Intensity", settings.intensity);
            parameters->Set("DLSSNR.LocalToneStrength", settings.local_tone_strength);
            parameters->Set("DLSSNR.LocalStructureStrength", settings.local_structure_strength);
            parameters->Set("DLSSNR.SkinStructureStrength", settings.skin_structure_strength);
            parameters->Set("DLSSNR.UseAutoMask", static_cast<int>(settings.use_auto_mask));
            parameters->Set("DLSSNR.UICorrection", static_cast<int>(settings.ui_correction));
            return NVSDK_NGX_Result_Success;
        });
        if (Success(result)) {
            ResourceRetirement retirement(batches[batch_index].retired);
            result = Guard([&] { return snippet_evaluate(commands.Get(), feature, parameters, nullptr); });
        }
        if (g_fault.load()) return result;
        std::array<D3D12_RESOURCE_BARRIER,4> after;
        for (std::size_t i=0;i<after.size();++i) after[i] = Transition(resources[i].Get(),
            i==1 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        commands->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
        auto& batch = batches[batch_index];
        if (direct_input) { batch.textures11[0] = input; batch.textures12[0] = resources[0]; }
        if (direct_output) { batch.textures11[1] = output; batch.textures12[1] = resources[1]; }
        if (direct_motion) { batch.textures11[2] = motion; batch.textures12[2] = resources[2]; }
        hr = SubmitAndRetire(false);
        if (FAILED(hr)) return static_cast<Result>(hr);
        if (!Success(result)) { history = false; return result; }
        if (hdr) {
            hr = hdr_proxy.Composite(context11.Get(), input, shared11[0].Get(), shared11[1].Get(), output, peak);
            if (FAILED(hr)) return static_cast<Result>(hr);
        } else if (!direct_output) context11->CopyResource(output, shared11[1].Get());
        history = true;
        return result;
    }
};

bool HgDlssRuntimePresent() {
    const auto directory = HgNgxDirectory();
    if (directory.empty()) return false;
    const DWORD attributes = GetFileAttributesW((directory + L"nvngx_dlssnr.dll").c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

HgNgxDlss::HgNgxDlss() : impl_(std::make_unique<Impl>()) {}
HgNgxDlss::~HgNgxDlss() = default;
std::uint32_t HgNgxDlss::Evaluate(ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* input, ID3D11Texture2D* output, HgVsrShared* shared, const HgVideoTiming& timing,
        const HgVideoMotion* prepared_motion) {
    InterlockedIncrement64(&shared->dlss_api_calls);
    auto result = g_fault.load() ? NVSDK_NGX_Result_FAIL_PlatformError : impl_->Initialize(device, context, *shared);
    if (Success(result)) result = impl_->Render(input, output, *shared, timing, prepared_motion);
    InterlockedExchange(&shared->dlss_sdk_result, static_cast<LONG>(result));
    InterlockedIncrement64(Success(result) ? &shared->dlss_api_accepted : &shared->dlss_api_failed);
    return static_cast<std::uint32_t>(result);
}
