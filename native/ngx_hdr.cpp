// RTX Video SDK TrueHDR: SDR RGBA8 -> HDR10 RGB10A2 (PQ/BT.2020).
#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>
#include "nvsdk_ngx.h"
#include "ngx_hdr.h"
#include "ngx_vsr.h"

using Microsoft::WRL::ComPtr;
namespace {
constexpr auto kTrueHdrFeature = static_cast<NVSDK_NGX_Feature>(14);
} // namespace

struct HgNgxHdr::Impl {
    ComPtr<ID3D11DeviceContext1> context1;
    ComPtr<ID3DDeviceContextState> sdk_state;
    NVSDK_NGX_Parameter* parameters{};
    NVSDK_NGX_Handle* feature{};
    HMODULE module{};

    ~Impl() {
        if (feature) NVSDK_NGX_D3D11_ReleaseFeature(feature);
        if (parameters) NVSDK_NGX_D3D11_DestroyParameters(parameters);
    }

    NVSDK_NGX_Result Initialize(ID3D11Device* device, ID3D11DeviceContext* context,
            HgVsrShared* shared) {
        const auto directory = HgNgxDirectory();
        if (directory.empty()) return NVSDK_NGX_Result_FAIL_PlatformError;
        if (!module) {
            module = LoadLibraryExW((directory + L"nvngx_truehdr.dll").c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!module) {
                InterlockedExchange(&shared->last_win32_error, static_cast<LONG>(GetLastError()));
                return NVSDK_NGX_Result_FAIL_FeatureNotFound;
            }
        }
        InterlockedExchange(&shared->hdr_sdk_loaded, 1);
        auto result = static_cast<NVSDK_NGX_Result>(HgNgxInitializeD3D11(device, directory));
        if (NVSDK_NGX_FAILED(result)) return result;
        if (!parameters) {
            result = NVSDK_NGX_D3D11_AllocateParameters(&parameters);
            if (NVSDK_NGX_FAILED(result)) return result;
        }
        result = NVSDK_NGX_D3D11_CreateFeature(context, kTrueHdrFeature, parameters, &feature);
        if (NVSDK_NGX_FAILED(result)) return result;
        InterlockedExchange(&shared->hdr_sdk_initialized, 1);

        ComPtr<ID3D11Device1> device1;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device1))) &&
                SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&context1)))) {
            const auto level = device->GetFeatureLevel();
            device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION,
                __uuidof(ID3D11Device), nullptr, &sdk_state);
        }
        return result;
    }
};

HgNgxHdr::HgNgxHdr() : impl_(std::make_unique<Impl>()) {}
HgNgxHdr::~HgNgxHdr() = default;

std::uint32_t HgNgxHdr::Evaluate(ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* input, ID3D11Texture2D* output, HgVsrShared* shared) {
    InterlockedIncrement64(&shared->hdr_api_calls);
    const auto settings = HgHdrReadParameters(*shared);
    auto result = NVSDK_NGX_Result_Success;
    if (!HgHdrValidParameters(settings)) result = NVSDK_NGX_Result_FAIL_InvalidParameter;
    else if (!impl_->feature) result = impl_->Initialize(device, context, shared);
    if (!NVSDK_NGX_FAILED(result)) {
        D3D11_TEXTURE2D_DESC source{}, target{};
        input->GetDesc(&source);
        output->GetDesc(&target);
        auto* p = impl_->parameters;
        p->Set("Input1", static_cast<ID3D11Resource*>(input));
        p->Set("Output", static_cast<ID3D11Resource*>(output));
        // TrueHDR consumes signed NGX slots for rectangles and numeric controls.
        p->Set("TrueHDR.InLeft", 0); p->Set("TrueHDR.InTop", 0);
        p->Set("TrueHDR.InRight", static_cast<int>(source.Width));
        p->Set("TrueHDR.InBottom", static_cast<int>(source.Height));
        p->Set("TrueHDR.OutLeft", 0); p->Set("TrueHDR.OutTop", 0);
        p->Set("TrueHDR.OutRight", static_cast<int>(target.Width));
        p->Set("TrueHDR.OutBottom", static_cast<int>(target.Height));
        p->Set("TrueHDR.Contrast", static_cast<int>(settings.contrast));
        p->Set("TrueHDR.Saturation", static_cast<int>(settings.saturation));
        p->Set("TrueHDR.MiddleGray", static_cast<int>(settings.middle_gray));
        p->Set("TrueHDR.MaxLuminance", static_cast<int>(settings.peak_nits));
        ComPtr<ID3DDeviceContextState> previous;
        if (impl_->sdk_state && impl_->context1)
            impl_->context1->SwapDeviceContextState(impl_->sdk_state.Get(), &previous);
        result = NVSDK_NGX_D3D11_EvaluateFeature_C(context, impl_->feature, p, nullptr);
        if (previous) impl_->context1->SwapDeviceContextState(previous.Get(), nullptr);
    }
    InterlockedExchange(&shared->hdr_sdk_result, static_cast<LONG>(result));
    InterlockedIncrement64(NVSDK_NGX_FAILED(result) ? &shared->hdr_api_failed : &shared->hdr_api_accepted);
    return static_cast<std::uint32_t>(result);
}
