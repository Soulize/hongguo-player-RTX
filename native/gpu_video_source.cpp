#include "gpu_video_source.h"
#include <d3d10.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <mutex>
#include <new>
#include <utility>
extern "C" {
#pragma warning(push)
#pragma warning(disable: 4244)
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/mathematics.h>
#pragma warning(pop)
}

namespace {
using Microsoft::WRL::ComPtr;
constexpr LONGLONG kTicksPerMs = 10000;
constexpr char kSrgbShader[] = R"hlsl(
Texture2D<float4> GammaInput : register(t0);
RWTexture2D<float4> Output : register(u0);
[numthreads(8,8,1)] void Main(uint3 p : SV_DispatchThreadID) {
    uint w,h; Output.GetDimensions(w,h);
    if(p.x>=w || p.y>=h) return;
    // Match VideoFrame.copyTo(srgb), including the dark sRGB toe. The video
    // processor emits RGB with the G22 transfer specified below.
    float3 light=pow(saturate(GammaInput[p.xy].rgb),2.2);
    float3 srgb=lerp(12.92*light,1.055*pow(light,1.0/2.4)-.055,step(.0031308,light));
    Output[p.xy]=float4(saturate(srgb),1);
}
)hlsl";
#define HG_AV_UTIL(X) X(avutil_version) X(av_buffer_ref) X(av_buffer_unref) X(av_hwdevice_ctx_alloc) X(av_hwdevice_ctx_init) \
    X(av_frame_alloc) X(av_frame_free) X(av_frame_unref) X(av_frame_clone) X(av_rescale_q) X(av_strerror) X(av_dict_set) X(av_dict_free)
#define HG_AV_CODEC(X) X(avcodec_version) X(avcodec_find_decoder) X(avcodec_alloc_context3) X(avcodec_parameters_to_context) \
    X(avcodec_open2) X(avcodec_free_context) X(avcodec_send_packet) X(avcodec_receive_frame) X(avcodec_flush_buffers) \
    X(av_packet_alloc) X(av_packet_free) X(av_packet_unref)
#define HG_AV_FORMAT(X) X(avformat_version) X(avformat_alloc_context) X(avformat_open_input) X(avformat_find_stream_info) \
    X(avformat_close_input) X(av_read_frame) X(av_seek_frame)

struct Api {
#define HG_AV_MEMBER(name) decltype(&::name) name{};
    HG_AV_UTIL(HG_AV_MEMBER)
    HG_AV_CODEC(HG_AV_MEMBER)
    HG_AV_FORMAT(HG_AV_MEMBER)
#undef HG_AV_MEMBER
    HRESULT status{E_UNEXPECTED};
    Api() {
        HMODULE self{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&HgGpuVideoSource::Accepts), &self)) { status = HRESULT_FROM_WIN32(GetLastError()); return; }
        wchar_t path[32768]{};
        const DWORD n = GetModuleFileNameW(self, path, _countof(path));
        if (!n || n >= _countof(path)) { status = E_FAIL; return; }
        std::wstring folder(path, n);
        folder.resize(folder.find_last_of(L"\\/") + 1); folder += L"gpu_decode\\";
        const auto load = [&](const std::wstring& name) {
            return LoadLibraryExW((folder + name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        };
        const auto util = load(L"avutil-" + std::to_wstring(LIBAVUTIL_VERSION_MAJOR) + L".dll");
        const auto codec = load(L"avcodec-" + std::to_wstring(LIBAVCODEC_VERSION_MAJOR) + L".dll");
        const auto format = load(L"avformat-" + std::to_wstring(LIBAVFORMAT_VERSION_MAJOR) + L".dll");
        if (!util || !codec || !format) { status = HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND); return; }
        bool valid = true;
#define HG_LOAD_UTIL(name) name = reinterpret_cast<decltype(name)>(GetProcAddress(util, #name)); valid = valid && name;
#define HG_LOAD_CODEC(name) name = reinterpret_cast<decltype(name)>(GetProcAddress(codec, #name)); valid = valid && name;
#define HG_LOAD_FORMAT(name) name = reinterpret_cast<decltype(name)>(GetProcAddress(format, #name)); valid = valid && name;
        HG_AV_UTIL(HG_LOAD_UTIL)
        HG_AV_CODEC(HG_LOAD_CODEC)
        HG_AV_FORMAT(HG_LOAD_FORMAT)
#undef HG_LOAD_UTIL
#undef HG_LOAD_CODEC
#undef HG_LOAD_FORMAT
        if (!valid) { status = HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND); return; }
        status = (avutil_version() >> 16) == LIBAVUTIL_VERSION_MAJOR && (avcodec_version() >> 16) == LIBAVCODEC_VERSION_MAJOR &&
            (avformat_version() >> 16) == LIBAVFORMAT_VERSION_MAJOR ? S_OK : HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
        // Modules stay loaded with their function pointers and AVFrame owners.
    }
};
Api& DecoderApi() { static auto* value = new Api; return *value; }

HRESULT DecoderError(Api& api, int error) {
    char text[256]{};
    api.av_strerror(error, text, sizeof(text));
    OutputDebugStringA("Hongguo D3D11VA input: "); OutputDebugStringA(text); OutputDebugStringA("\n");
    return HRESULT_FROM_WIN32(error == AVERROR(ENOMEM) ? ERROR_NOT_ENOUGH_MEMORY : ERROR_BAD_FORMAT);
}

// AVFrame's references, not just the ID3D11Texture2D, keep its decoder-pool
// slice reserved until the enhancement graph's input fence has retired.
class FrameLifetime final : public IUnknown {
    std::atomic<ULONG> refs_{1};
    AVFrame* frame_;
public:
    explicit FrameLifetime(AVFrame* frame) : frame_(frame) {}
    ~FrameLifetime() { DecoderApi().av_frame_free(&frame_); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *object = static_cast<IUnknown*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { const auto n = --refs_; if (!n) delete this; return n; }
};
}

struct HgGpuVideoSource::Impl {
    explicit Impl(std::wstring value) : url(std::move(value)) {}
    ~Impl() {
        if (!api || FAILED(api->status)) return;
        api->av_frame_free(&current); api->av_frame_free(&next); api->av_packet_free(&packet);
        api->avcodec_free_context(&decoder); api->avformat_close_input(&format); api->av_buffer_unref(&hardware);
    }
    std::wstring url;
    Api* api{};
    AVFormatContext* format{};
    AVCodecContext* decoder{};
    AVBufferRef* hardware{};
    AVPacket* packet{};
    AVFrame* current{};
    AVFrame* next{};
    int stream{-1};
    AVRational time_base{};
    int64_t origin{}, current_time{}, next_time{}, duration{333333}, last_requested{-1};
    ULONGLONG deadline{};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11VideoDevice> video_device;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11VideoProcessorOutputView> output_view;
    ComPtr<ID3D11Texture2D> gamma_texture, output_texture;
    ComPtr<ID3D11ShaderResourceView> gamma_srv;
    ComPtr<ID3D11UnorderedAccessView> output_uav;
    ComPtr<ID3D11ComputeShader> srgb_shader;
    UINT width{}, height{}, processor_width{}, processor_height{};
    HRESULT failure{S_OK};
    long delta_us{};
    bool eof{}, draining{}, have_current{}, have_next{};

    HRESULT Open(ID3D11Device* target, UINT w, UINT h) {
        if (FAILED(failure)) return failure;
        if (decoder) return device.Get() == target && width == w && height == h ? S_OK : E_INVALIDARG;
        api = &DecoderApi();
        if (FAILED(api->status)) return api->status;
        ComPtr<ID3D10Multithread> multithread;
        HRESULT hr = target->QueryInterface(IID_PPV_ARGS(&multithread));
        if (FAILED(hr)) return hr;
        multithread->SetMultithreadProtected(TRUE);
        format = api->avformat_alloc_context();
        if (!format) return E_OUTOFMEMORY;
        format->interrupt_callback = {[](void* opaque) -> int {
            const auto& self = *static_cast<Impl*>(opaque);
            return self.deadline && GetTickCount64() > self.deadline;
        }, this};
        const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, url.data(), static_cast<int>(url.size()), nullptr, 0, nullptr, nullptr);
        if (!bytes) return E_INVALIDARG;
        std::string address(bytes, '\0');
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, url.data(), static_cast<int>(url.size()), address.data(), bytes, nullptr, nullptr);
        AVDictionary* options{};
        api->av_dict_set(&options, "rw_timeout", "5000000", 0);
        api->av_dict_set(&options, "analyzeduration", "250000", 0);
        deadline = GetTickCount64() + 10000;
        int result = api->avformat_open_input(&format, address.c_str(), nullptr, &options);
        api->av_dict_free(&options);
        if (result < 0) return DecoderError(*api, result);
        result = api->avformat_find_stream_info(format, nullptr);
        if (result < 0) return DecoderError(*api, result);
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            if (format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { stream = static_cast<int>(i); break; }
        }
        if (stream < 0) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        auto* video = format->streams[stream];
        for (unsigned i = 0; i < format->nb_streams; ++i) if (i != static_cast<unsigned>(stream)) format->streams[i]->discard = AVDISCARD_ALL;
        if (video->codecpar->width != static_cast<int>(w) || video->codecpar->height != static_cast<int>(h)) return E_INVALIDARG;
        if (video->codecpar->sample_aspect_ratio.num && video->codecpar->sample_aspect_ratio.num != video->codecpar->sample_aspect_ratio.den)
            return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        const auto* codec = api->avcodec_find_decoder(video->codecpar->codec_id);
        if (!codec) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        decoder = api->avcodec_alloc_context3(codec);
        if (!decoder) return E_OUTOFMEMORY;
        result = api->avcodec_parameters_to_context(decoder, video->codecpar);
        if (result < 0) return DecoderError(*api, result);
        hardware = api->av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (!hardware) return E_OUTOFMEMORY;
        auto* hw = static_cast<AVD3D11VADeviceContext*>(reinterpret_cast<AVHWDeviceContext*>(hardware->data)->hwctx);
        hw->device = target; target->AddRef();
        result = api->av_hwdevice_ctx_init(hardware);
        if (result < 0) return DecoderError(*api, result);
        decoder->hw_device_ctx = api->av_buffer_ref(hardware);
        if (!decoder->hw_device_ctx) return E_OUTOFMEMORY;
        decoder->get_format = [](AVCodecContext*, const AVPixelFormat* formats) {
            for (auto* f = formats; *f != AV_PIX_FMT_NONE; ++f) if (*f == AV_PIX_FMT_D3D11) return *f;
            return AV_PIX_FMT_NONE;
        };
        decoder->thread_count = 1;
        result = api->avcodec_open2(decoder, codec, nullptr);
        if (result < 0) return DecoderError(*api, result);
        packet = api->av_packet_alloc(); current = api->av_frame_alloc(); next = api->av_frame_alloc();
        if (!packet || !current || !next) return E_OUTOFMEMORY;
        time_base = video->time_base;
        origin = video->start_time == AV_NOPTS_VALUE ? 0 : video->start_time;
        const auto rate = video->avg_frame_rate.num ? video->avg_frame_rate : video->r_frame_rate;
        if (rate.num > 0 && rate.den > 0) duration = std::max<int64_t>(1, 10000000LL * rate.den / rate.num);
        device = target; width = w; height = h;
        return S_OK;
    }

    HRESULT Read(AVFrame* frame, LONGLONG& timestamp) {
        api->av_frame_unref(frame);
        deadline = GetTickCount64() + 5000;
        for (unsigned tries = 0; tries != 1024; ++tries) {
            int result = api->avcodec_receive_frame(decoder, frame);
            if (result >= 0) {
                if (frame->format != AV_PIX_FMT_D3D11 || !frame->data[0] || frame->best_effort_timestamp == AV_NOPTS_VALUE)
                    return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
                timestamp = api->av_rescale_q(frame->best_effort_timestamp - origin, time_base, AVRational{1, 10000000});
                return S_OK;
            }
            if (result == AVERROR_EOF) { eof = true; return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF); }
            if (result != AVERROR(EAGAIN) || draining) return DecoderError(*api, result);
            do {
                api->av_packet_unref(packet);
                result = api->av_read_frame(format, packet);
                if (result < 0) break;
            } while (packet->stream_index != stream);
            if (result < 0 && result != AVERROR_EOF) return DecoderError(*api, result);
            draining = result == AVERROR_EOF;
            result = api->avcodec_send_packet(decoder, draining ? nullptr : packet);
            api->av_packet_unref(packet);
            if (result < 0) return DecoderError(*api, result);
        }
        return HRESULT_FROM_WIN32(ERROR_BAD_FORMAT);
    }

    HRESULT Select(LONGLONG target) {
        const bool seek = last_requested < 0 ? target > 2000 * kTicksPerMs :
            target + duration / 2 < last_requested || target - last_requested > 2000 * kTicksPerMs;
        if (seek) {
            const auto pts = api->av_rescale_q(target, AVRational{1, 10000000}, time_base) + origin;
            deadline = GetTickCount64() + 5000;
            const auto result = api->av_seek_frame(format, stream, pts, AVSEEK_FLAG_BACKWARD);
            if (result < 0) return DecoderError(*api, result);
            api->avcodec_flush_buffers(decoder);
            api->av_frame_unref(current); api->av_frame_unref(next);
            have_current = have_next = eof = draining = false;
        }
        last_requested = target;
        if (!have_current) { const auto hr = Read(current, current_time); if (FAILED(hr)) return hr; have_current = true; }
        // Skip only decoded surfaces that are older than the browser's actual
        // displayed mediaTime. The browser remains the audio/video master clock.
        for (unsigned count = 0; count != 600; ++count) {
            if (current_time >= target - duration / 2 || eof) break;
            if (!have_next) {
                const auto hr = Read(next, next_time);
                if (FAILED(hr) && !eof) return hr;
                if (eof) break;
                have_next = true;
            }
            if (std::llabs(next_time - target) >= std::llabs(current_time - target)) break;
            std::swap(current, next); current_time = next_time; have_next = false;
        }
        delta_us = static_cast<long>(std::clamp<LONGLONG>((current_time - target) / 10, LONG_MIN, LONG_MAX));
        return std::llabs(current_time - target) <= std::max<LONGLONG>(duration, 50 * kTicksPerMs) ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_TIME);
    }

    HRESULT Convert(ID3D11DeviceContext* context, ID3D11Texture2D* output, ComPtr<IUnknown>& lifetime) {
        if (current->width != static_cast<int>(width) || current->height != static_cast<int>(height) ||
                (current->color_trc != AVCOL_TRC_UNSPECIFIED && current->color_trc != AVCOL_TRC_BT709 &&
                    current->color_trc != AVCOL_TRC_GAMMA22 && current->color_trc != AVCOL_TRC_SMPTE170M) ||
                current->color_primaries == AVCOL_PRI_BT2020 || current->crop_left || current->crop_top)
            return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        const bool full = current->color_range == AVCOL_RANGE_JPEG;
        const auto matrix = current->colorspace == AVCOL_SPC_UNSPECIFIED ?
            (width > 720 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M) : current->colorspace;
        if (matrix != AVCOL_SPC_BT709 && matrix != AVCOL_SPC_SMPTE170M && matrix != AVCOL_SPC_BT470BG)
            return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        const auto input_space = matrix != AVCOL_SPC_BT709 ?
            (full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601) :
            (full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        auto* texture = reinterpret_cast<ID3D11Texture2D*>(current->data[0]);
        const auto slice = static_cast<UINT>(reinterpret_cast<UINT_PTR>(current->data[1]));
        D3D11_TEXTURE2D_DESC desc{}; texture->GetDesc(&desc);
        if ((desc.Format != DXGI_FORMAT_NV12 && desc.Format != DXGI_FORMAT_P010) || desc.Width < width || desc.Height < height)
            return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        ComPtr<ID3D11VideoContext1> video;
        HRESULT hr = context->QueryInterface(IID_PPV_ARGS(&video));
        if (!processor || processor_width != desc.Width || processor_height != desc.Height) {
            if (SUCCEEDED(hr)) hr = device.As(&video_device);
            D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
            content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            content.InputWidth = desc.Width; content.InputHeight = desc.Height;
            content.OutputWidth = width; content.OutputHeight = height;
            content.InputFrameRate = content.OutputFrameRate = {30, 1};
            content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
            processor.Reset(); enumerator.Reset(); output_view.Reset(); gamma_texture.Reset(); gamma_srv.Reset();
            if (SUCCEEDED(hr)) hr = video_device->CreateVideoProcessorEnumerator(&content, &enumerator);
            if (SUCCEEDED(hr)) hr = video_device->CreateVideoProcessor(enumerator.Get(), 0, &processor);
            D3D11_TEXTURE2D_DESC rgba{};
            rgba.Width = width; rgba.Height = height; rgba.MipLevels = rgba.ArraySize = rgba.SampleDesc.Count = 1;
            rgba.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rgba.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            if (SUCCEEDED(hr)) hr = device->CreateTexture2D(&rgba, nullptr, &gamma_texture);
            if (SUCCEEDED(hr)) hr = device->CreateShaderResourceView(gamma_texture.Get(), nullptr, &gamma_srv);
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
            view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            if (SUCCEEDED(hr)) hr = video_device->CreateVideoProcessorOutputView(gamma_texture.Get(), enumerator.Get(), &view, &output_view);
            if (FAILED(hr)) return hr;
            processor_width = desc.Width; processor_height = desc.Height;
        }
        if (output_texture.Get() != output) {
            output_uav.Reset(); output_texture.Reset();
            hr = device->CreateUnorderedAccessView(output, nullptr, &output_uav);
            if (FAILED(hr)) return hr;
            output_texture = output;
        }
        if (!srgb_shader) {
            ComPtr<ID3DBlob> code, errors;
            hr = D3DCompile(kSrgbShader, sizeof(kSrgbShader) - 1, "hongguo-gpu-input-srgb", nullptr, nullptr,
                "Main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
            if (FAILED(hr) && errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
            if (FAILED(hr)) return hr;
            hr = device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &srgb_shader);
            if (FAILED(hr)) return hr;
        }
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
        view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D; view.Texture2D.ArraySlice = slice;
        ComPtr<ID3D11VideoProcessorInputView> input;
        hr = video_device->CreateVideoProcessorInputView(texture, enumerator.Get(), &view, &input);
        if (FAILED(hr)) return hr;
        const RECT rect{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        video->VideoProcessorSetStreamFrameFormat(processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        video->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &rect);
        video->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &rect);
        video->VideoProcessorSetOutputTargetRect(processor.Get(), TRUE, &rect);
        video->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        video->VideoProcessorSetStreamColorSpace1(processor.Get(), 0, input_space);
        video->VideoProcessorSetOutputColorSpace1(processor.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        D3D11_VIDEO_PROCESSOR_STREAM input_stream{};
        input_stream.Enable = TRUE; input_stream.pInputSurface = input.Get();
        // Reserve the pool slice before queuing any work that reads it. Even
        // an allocation or downstream SDK failure must retain a fenceable owner.
        auto* ref = api->av_frame_clone(current);
        if (!ref) return E_OUTOFMEMORY;
        auto* owner = new(std::nothrow) FrameLifetime(ref);
        if (!owner) { api->av_frame_free(&ref); return E_OUTOFMEMORY; }
        lifetime.Attach(owner);
        hr = video->VideoProcessorBlt(processor.Get(), output_view.Get(), 0, 1, &input_stream);
        if (SUCCEEDED(hr)) {
            auto* srv = gamma_srv.Get(); auto* uav = output_uav.Get();
            context->CSSetShaderResources(0, 1, &srv); context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            context->CSSetShader(srgb_shader.Get(), nullptr, 0);
            context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
            srv = nullptr; uav = nullptr;
            context->CSSetShaderResources(0, 1, &srv); context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            context->CSSetShader(nullptr, nullptr, 0);
        }
        return hr;
    }
};

HgGpuVideoSource::HgGpuVideoSource(std::wstring url) : impl_(std::make_unique<Impl>(std::move(url))) {}
HgGpuVideoSource::~HgGpuVideoSource() = default;

bool HgGpuVideoSource::Accepts(std::wstring_view url) noexcept {
    // Only the existing player's loopback media proxy, never arbitrary native
    // URL/file access or browser credential forwarding.
    constexpr std::wstring_view prefix = L"http://127.0.0.1:";
    if (!url.starts_with(prefix) || url.size() > 2048) return false;
    auto rest = url.substr(prefix.size());
    const auto slash = rest.find(L'/');
    if (slash == std::wstring_view::npos || slash == 0 || slash > 5) return false;
    unsigned port{};
    for (auto c : rest.substr(0, slash)) { if (c < L'0' || c > L'9') return false; port = port * 10 + c - L'0'; }
    if (!port || port > 65535) return false;
    rest.remove_prefix(slash);
    if (!rest.starts_with(L"/media/")) return false;
    rest.remove_prefix(7);
    const auto separator = rest.find(L'/');
    if (separator == std::wstring_view::npos || !separator) return false;
    for (auto c : rest.substr(0, separator)) if (c < L'0' || c > L'9') return false;
    rest.remove_prefix(separator + 1);
    if (rest.empty()) return false;
    for (auto c : rest) if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c == L'-' || c == L'_')) return false;
    return true;
}

HRESULT HgGpuVideoSource::CopyFrame(ID3D11Device* device, ID3D11DeviceContext* context,
        ID3D11Texture2D* output, unsigned timestamp_ms, ComPtr<IUnknown>& lifetime) {
    lifetime.Reset();
    if (!device || !context || !output || !Accepts(impl_->url)) return E_INVALIDARG;
    D3D11_TEXTURE2D_DESC desc{}; output->GetDesc(&desc);
    HRESULT hr = impl_->Open(device, desc.Width, desc.Height);
    if (SUCCEEDED(hr)) hr = impl_->Select(LONGLONG{timestamp_ms} * kTicksPerMs);
    if (SUCCEEDED(hr)) hr = impl_->Convert(context, output, lifetime);
    if (FAILED(hr)) impl_->failure = hr;
    return hr;
}

long HgGpuVideoSource::TimestampDeltaUs() const noexcept { return impl_->delta_us; }
