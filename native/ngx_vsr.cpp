// Use NVIDIA's NGX core to dispatch RTX Video feature 16 to nvngx_vsr.dll.
// Directly calling the feature DLL's Init is not supported: its Init_Ext
// authenticates its NGX runtime caller. No video-processor extension is used.
#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>
#include <mutex>
#include <string>
#include <vector>
#include "nvsdk_ngx.h"
#include "ngx_vsr.h"

using Microsoft::WRL::ComPtr;
namespace {
constexpr auto kVsrFeature = static_cast<NVSDK_NGX_Feature>(16);
constexpr char kProjectId[] = "90675460-b611-46fa-9b36-758d7f2bd412";

void Log(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
    OutputDebugStringA(message);
}
} // namespace

std::wstring HgNgxDirectory() {
    HMODULE self{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&HgNgxDirectory), &self)) return {};
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    path.resize(length);
    return path.substr(0, path.find_last_of(L"\\/") + 1);
}
std::uint32_t HgNgxInitializeD3D11(ID3D11Device* incoming, const std::wstring& directory) {
    if (!incoming || directory.empty())
        return static_cast<std::uint32_t>(NVSDK_NGX_Result_FAIL_InvalidParameter);
    struct NgxRuntime {
        std::mutex mutex;
        std::vector<ComPtr<ID3D11Device>> devices;
    };
    // The NGX core keeps registered devices until host exit. Avoid COM release
    // and vendor shutdown from a DLL static destructor under the loader lock.
    static auto* runtime = new NgxRuntime;
    std::lock_guard lock(runtime->mutex);
    for (const auto& initialized : runtime->devices)
        if (initialized.Get() == incoming) return NVSDK_NGX_Result_Success;

    const auto data_path = directory + L"ngx-data";
    const wchar_t* paths[] = {directory.c_str()};
    NVSDK_NGX_FeatureCommonInfo info{};
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    info.LoggingInfo.LoggingCallback = Log;
    info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    info.LoggingInfo.DisableOtherLoggingSinks = true;
    runtime->devices.emplace_back(incoming);
    const auto result = NVSDK_NGX_D3D11_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM,
        "hongguo-1.2.32-vsr-sdk", data_path.c_str(), incoming, &info, NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(result)) runtime->devices.pop_back();
    return static_cast<std::uint32_t>(result);
}

struct HgNgxVsr::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext1> context1;
    ComPtr<ID3DDeviceContextState> sdk_state;
    NVSDK_NGX_Parameter* parameters{};
    NVSDK_NGX_Handle* feature{};
    HMODULE vsr_module{};
    bool initialized{};

    ~Impl() {
        if (feature) NVSDK_NGX_D3D11_ReleaseFeature(feature);
        if (parameters) NVSDK_NGX_D3D11_DestroyParameters(parameters);
        // NGX initializes per device; another size/session may still use that
        // same device. Its runtime and the feature module live until GPU exit.
    }

    NVSDK_NGX_Result Initialize(ID3D11Device* incoming, ID3D11DeviceContext* context,
            HgVsrShared* shared) {
        const auto directory = HgNgxDirectory();
        if (directory.empty()) return NVSDK_NGX_Result_FAIL_PlatformError;
        if (!vsr_module) {
            vsr_module = LoadLibraryExW((directory + L"nvngx_vsr.dll").c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!vsr_module) {
                InterlockedExchange(&shared->last_win32_error, static_cast<LONG>(GetLastError()));
                return NVSDK_NGX_Result_FAIL_FeatureNotFound;
            }
        }
        InterlockedExchange(&shared->sdk_loaded, 1);
        auto result = static_cast<NVSDK_NGX_Result>(HgNgxInitializeD3D11(incoming, directory));
        if (NVSDK_NGX_FAILED(result)) return result;
        device = incoming;
        initialized = true;
        InterlockedExchange(&shared->sdk_initialized, 1);
        result = NVSDK_NGX_D3D11_AllocateParameters(&parameters);
        if (NVSDK_NGX_FAILED(result)) return result;
        // The VSR feature receives per-frame rectangles on evaluation. Its
        // creation helper does not freeze the video dimensions.
        result = NVSDK_NGX_D3D11_CreateFeature(context, kVsrFeature, parameters, &feature);
        if (NVSDK_NGX_FAILED(result)) return result;
        ComPtr<ID3D11Device1> device1;
        if (SUCCEEDED(device.As(&device1)) && SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&context1)))) {
            const auto level = device->GetFeatureLevel();
            device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION,
                __uuidof(ID3D11Device), nullptr, &sdk_state);
        }
        return result;
    }
};

HgNgxVsr::HgNgxVsr() : impl_(std::make_unique<Impl>()) {}
HgNgxVsr::~HgNgxVsr() = default;

std::uint32_t HgNgxVsr::Evaluate(ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* input, ID3D11Texture2D* output, HgVsrShared* shared) {
    InterlockedIncrement64(&shared->api_calls);
    auto result = NVSDK_NGX_Result_Success;
    if (!impl_->feature) result = impl_->Initialize(device, context, shared);
    if (!NVSDK_NGX_FAILED(result)) {
        D3D11_TEXTURE2D_DESC source{}, target{};
        input->GetDesc(&source); output->GetDesc(&target);
        auto* p = impl_->parameters;
        p->Set("Input1", static_cast<ID3D11Resource*>(input));
        p->Set("Output", static_cast<ID3D11Resource*>(output));
        p->Set("Rect.X", 0u); p->Set("Rect.Y", 0u);
        p->Set("Rect.W", source.Width); p->Set("Rect.H", source.Height);
        p->Set("OutRect.X", 0u); p->Set("OutRect.Y", 0u);
        p->Set("OutRect.W", target.Width); p->Set("OutRect.H", target.Height);
        const auto parameters = HgVsrReadParameters(*shared);
        p->Set("VSR.QualityLevel", parameters.quality_level);
        p->Set("VSR.ModelStrength", parameters.model_strength);
        ComPtr<ID3DDeviceContextState> previous;
        if (impl_->sdk_state && impl_->context1)
            impl_->context1->SwapDeviceContextState(impl_->sdk_state.Get(), &previous);
        result = NVSDK_NGX_D3D11_EvaluateFeature_C(context, impl_->feature, p, nullptr);
        if (previous) impl_->context1->SwapDeviceContextState(previous.Get(), nullptr);
    }
    InterlockedExchange(&shared->sdk_result, static_cast<LONG>(result));
    InterlockedIncrement64(NVSDK_NGX_FAILED(result) ? &shared->api_failed : &shared->api_accepted);
    return static_cast<std::uint32_t>(result);
}
