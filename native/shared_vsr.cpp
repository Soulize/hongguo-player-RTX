#include "shared_vsr.h"

#include <windows.h>
#include <ole2.h>
#include <WebView2.h>
#include <process.h>
#include <wrl.h>

#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <memory>
#include <deque>
#include <mutex>
#include <new>
#include <string_view>
#include <utility>

#include "sdk_host.h"
#include "xess_fg.h"
#include "gpu_video_source.h"

namespace {
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

constexpr wchar_t kHostObject[] = L"hgVsrSdk";
constexpr wchar_t kWindowClass[] = L"Hongguo.RtxVsr.SharedBuffer.Dispatch.v1";
constexpr std::wstring_view kOrigin = L"http://wails.localhost";
constexpr UINT kFrameReady = WM_APP + 1;
constexpr DISPID kConfigure = 1, kSubmit = 2, kReset = 3, kViewport = 4, kRelease = 5, kMetrics = 6;
constexpr DISPID kGpuSource = 7, kSubmitGpu = 8;
constexpr std::size_t kFrameSlots = 2;
constexpr IID kNullIid{};

LONG Read(volatile LONG& field) noexcept { return InterlockedCompareExchange(&field, 0, 0); }

HRESULT Win32Failure() noexcept {
    const DWORD code = GetLastError();
    return code ? HRESULT_FROM_WIN32(code) : E_FAIL;
}

bool TrustedSource(ICoreWebView2& core) noexcept {
    LPWSTR raw{};
    const HRESULT hr = core.get_Source(&raw);
    const std::wstring_view url = raw ? raw : L"";
    const bool trusted = SUCCEEDED(hr) && url.starts_with(kOrigin) &&
        (url.size() == kOrigin.size() || std::wstring_view(L"/?#").find(url[kOrigin.size()]) != std::wstring_view::npos);
    CoTaskMemFree(raw);
    return trusted;
}

bool ValidDimension(std::uint32_t input, std::uint32_t output) noexcept {
    return input && output >= input && output <= kHgVsrFrameMaxDimension && output <= 4 * input;
}

bool Uint32(const VARIANTARG& variant, std::uint32_t& value) noexcept {
    double number{};
    switch (variant.vt) {
    case VT_I1: number = variant.cVal; break;
    case VT_UI1: number = variant.bVal; break;
    case VT_I2: number = variant.iVal; break;
    case VT_UI2: number = variant.uiVal; break;
    case VT_I4: number = variant.lVal; break;
    case VT_UI4: number = variant.ulVal; break;
    case VT_INT: number = variant.intVal; break;
    case VT_UINT: number = variant.uintVal; break;
    case VT_I8: number = static_cast<double>(variant.llVal); break;
    case VT_UI8: number = static_cast<double>(variant.ullVal); break;
    case VT_R4: number = variant.fltVal; break;
    case VT_R8: number = variant.dblVal; break;
    default: return false;
    }
    if (!(number >= 0.0 && number <= 4294967295.0)) return false;
    value = static_cast<std::uint32_t>(number);
    return static_cast<double>(value) == number;
}

struct Buffers {
    const std::uint32_t generation;
    const std::uint32_t slot;
    const HgVsrFrameRequest request;
    const std::size_t pixels;
    const std::size_t output_capacity;
    ComPtr<ICoreWebView2SharedBuffer> input, output;
    BYTE* input_data{};
    BYTE* output_data{};
    HgVideoReadback readback;
    std::shared_ptr<HgGpuVideoSource> gpu_source;

    Buffers(std::uint32_t gen, std::uint32_t index, const HgVsrFrameRequest& frame) noexcept
        : generation(gen), slot(index), request(frame),
        pixels(std::size_t{frame.input_width} * frame.input_height * 4),
        output_capacity(sizeof(HgVsrFrameResponse) + ((frame.effects & kHgXessFgEffect) ? 0 : std::size_t{frame.output_width} * frame.output_height * 4)) {}

    ~Buffers() {
        if (input) input->Close();
        if (output) output->Close();
    }

    HRESULT Create(ICoreWebView2Environment12& environment) noexcept {
        HRESULT hr = environment.CreateSharedBuffer(sizeof(request) + pixels, input.GetAddressOf());
        if (FAILED(hr)) return hr;
        if (!input) return E_UNEXPECTED;
        hr = input->get_Buffer(&input_data);
        if (FAILED(hr)) return hr;
        if (!input_data) return E_UNEXPECTED;
        hr = environment.CreateSharedBuffer(output_capacity, output.GetAddressOf());
        if (FAILED(hr)) return hr;
        if (!output) return E_UNEXPECTED;
        hr = output->get_Buffer(&output_data);
        if (FAILED(hr)) return hr;
        if (!output_data) return E_UNEXPECTED;
        std::memcpy(input_data, &request, sizeof(request));
        return S_OK;
    }
};

struct FrameJob {
    std::shared_ptr<Buffers> buffers;
    std::uint32_t sequence{};
    UINT_PTR ticket{};
    HRESULT result{E_UNEXPECTED};
    std::uint32_t sdk_result{};
    std::uint32_t hdr_sdk_result{};
    std::uint32_t dlss_sdk_result{};
    HgVideoFrameFailure failure;
    HgVideoTiming timing;
    bool gpu_input{};
    HRESULT input_error{S_OK};
    std::chrono::steady_clock::time_point started;
    unsigned long long processing_us{};
    std::atomic<bool> done{};
    bool published{}; // UI-thread only. Output bytes stay immutable until release().
};

class SharedBridge;

class HostDispatch final : public RuntimeClass<RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IDispatch> {
public:
    explicit HostDispatch(std::weak_ptr<SharedBridge> bridge) noexcept : bridge_(std::move(bridge)) {}

    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo** info) noexcept override {
        if (!info) return E_POINTER;
        *info = nullptr;
        return DISP_E_BADINDEX;
    }

    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID iid, LPOLESTR* names, UINT count, LCID,
            DISPID* ids) noexcept override {
        if (!IsEqualIID(iid, kNullIid)) return DISP_E_UNKNOWNINTERFACE;
        if (!names || !ids || !count) return E_INVALIDARG;
        for (UINT index = 0; index < count; ++index) ids[index] = DISPID_UNKNOWN;
        if (count != 1 || !names[0]) return DISP_E_UNKNOWNNAME;
        if (CompareStringOrdinal(names[0], -1, L"configure", -1, TRUE) == CSTR_EQUAL) ids[0] = kConfigure;
        else if (CompareStringOrdinal(names[0], -1, L"submit", -1, TRUE) == CSTR_EQUAL) ids[0] = kSubmit;
        else if (CompareStringOrdinal(names[0], -1, L"reset", -1, TRUE) == CSTR_EQUAL) ids[0] = kReset;
        else if (CompareStringOrdinal(names[0], -1, L"viewport", -1, TRUE) == CSTR_EQUAL) ids[0] = kViewport;
        else if (CompareStringOrdinal(names[0], -1, L"release", -1, TRUE) == CSTR_EQUAL) ids[0] = kRelease;
        else if (CompareStringOrdinal(names[0], -1, L"metrics", -1, TRUE) == CSTR_EQUAL) ids[0] = kMetrics;
        else if (CompareStringOrdinal(names[0], -1, L"source", -1, TRUE) == CSTR_EQUAL) ids[0] = kGpuSource;
        else if (CompareStringOrdinal(names[0], -1, L"submitGpu", -1, TRUE) == CSTR_EQUAL) ids[0] = kSubmitGpu;
        else return DISP_E_UNKNOWNNAME;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Invoke(DISPID member, REFIID iid, LCID, WORD flags,
        DISPPARAMS* parameters, VARIANT* result, EXCEPINFO*, UINT* bad_argument) noexcept override;

private:
    std::weak_ptr<SharedBridge> bridge_;
};

class SharedBridge final : public std::enable_shared_from_this<SharedBridge> {
public:
    SharedBridge(ICoreWebView2* core, HgVsrShared* shared) noexcept
        : core_(core), shared_(*shared), ui_thread_(GetCurrentThreadId()) {}

    ~SharedBridge() {
        // Only partial setup can reach this destructor; the published bridge lives with the host.
        if (completed_registered_) core_->remove_NavigationCompleted(completed_token_);
        if (starting_registered_) core_->remove_NavigationStarting(starting_token_);
        if (window_) DestroyWindow(window_);
        if (wake_) CloseHandle(wake_);
    }

    HRESULT Initialize(ICoreWebView2Environment& environment, ICoreWebView2Controller& controller) noexcept {
        // Other effects keep working if an old WebView cannot provide alpha UI.
        controller.QueryInterface(IID_PPV_ARGS(controller_.GetAddressOf()));
        HRESULT hr = environment.QueryInterface(IID_PPV_ARGS(environment_.GetAddressOf()));
        if (FAILED(hr)) return hr;
        hr = core_.As(&buffer_core_);
        if (FAILED(hr)) return hr;
        wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!wake_) return Win32Failure();
        hr = CreateDispatcher();
        if (FAILED(hr)) return hr;

        const auto weak = weak_from_this();
        host_ = Make<HostDispatch>(weak);
        const auto starting = Callback<ICoreWebView2NavigationStartingEventHandler>(
            [weak](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                if (const auto bridge = weak.lock()) bridge->NavigationStarting(args);
                return S_OK;
            });
        const auto completed = Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [weak](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                if (const auto bridge = weak.lock()) bridge->NavigationCompleted(args);
                return S_OK;
            });
        if (!host_ || !starting || !completed) return E_OUTOFMEMORY;
        hr = core_->add_NavigationStarting(starting.Get(), &starting_token_);
        if (FAILED(hr)) return hr;
        starting_registered_ = true;
        hr = core_->add_NavigationCompleted(completed.Get(), &completed_token_);
        if (FAILED(hr)) return hr;
        completed_registered_ = true;
        return S_OK;
    }

    void Activate(const std::shared_ptr<SharedBridge>& host_lifetime) noexcept {
        host_lifetime_ = host_lifetime;
        PublishHostObject();
    }

private:
    friend class HostDispatch;

    HRESULT Invoke(DISPID member, const std::uint32_t* args) {
        Prune();
        switch (member) {
        case kConfigure: return Configure(args);
        case kSubmit: return Submit(args[0], args[1], {args[2], args[3], args[6]}, args[4], false, args[5]);
        case kSubmitGpu: return Submit(args[0], args[1], {args[2], args[3], args[6]}, args[4], true, args[5]);
        case kRelease: return Release(args[0], args[1], args[2]);
        case kMetrics: return Metrics(args);
        case kReset: ClearConfiguration(); return S_OK;
        default: return DISP_E_MEMBERNOTFOUND;
        }
    }

    void ReportError(HRESULT hr) noexcept { InterlockedExchange(&shared_.shared_bridge_error, hr); }

    HRESULT CheckOrigin() noexcept {
        if (GetCurrentThreadId() != ui_thread_) return RPC_E_WRONG_THREAD;
        if (!exposed_ || navigating_ || !Read(shared_.owner_alive)) return E_ACCESSDENIED;
        const auto epoch = config_epoch_;
        return TrustedSource(*core_.Get()) && exposed_ && !navigating_ && epoch == config_epoch_ ? S_OK : E_ACCESSDENIED;
    }

    void PublishHostObject() noexcept {
        if (!host_lifetime_ || exposed_ || navigating_ || !Read(shared_.owner_alive)) return;
        const auto epoch = config_epoch_;
        if (!TrustedSource(*core_.Get()) || exposed_ || navigating_ || epoch != config_epoch_) return;
        VARIANT object{};
        object.vt = VT_DISPATCH;
        object.pdispVal = host_.Get();  // The owning ComPtr survives AddHostObjectToScript.
        const HRESULT hr = core_->AddHostObjectToScript(kHostObject, &object);
        ReportError(hr);
        if (FAILED(hr)) return;
        exposed_ = true;
        InterlockedIncrement(&shared_.shared_webviews);
        if (navigating_ || epoch != config_epoch_ || !TrustedSource(*core_.Get())) UnpublishHostObject();
    }

    void UnpublishHostObject() noexcept {
        if (!exposed_) return;
        exposed_ = false;  // Cached proxies must fail CheckOrigin even if removal fails.
        InterlockedDecrement(&shared_.shared_webviews);
        core_->RemoveHostObjectFromScript(kHostObject);
    }

    void ClearConfiguration() noexcept {
        ++config_epoch_;
        InterlockedIncrement(&shared_.history_epoch);
        for (auto& buffers : configured_) buffers.reset();
        InterlockedExchange(&shared_.presented_fps_x100, 0);
        InterlockedExchange64(&shared_.frame_metrics_tick, 0);
        Prune(); // Running jobs retain their mappings until worker completion on the UI thread.
        if (fg_window_) HgXessFgViewport(fg_window_, {});
        SetTransparent(false);
    }

    HRESULT SetTransparent(bool enabled) noexcept {
        if (transparent_ == enabled) return S_OK;
        if (!controller_) return enabled ? E_NOINTERFACE : S_OK;
        HRESULT hr = S_OK;
        if (enabled) hr = controller_->get_DefaultBackgroundColor(&previous_background_);
        if (SUCCEEDED(hr)) hr = controller_->put_DefaultBackgroundColor(enabled ? COREWEBVIEW2_COLOR{0,0,0,0} : previous_background_);
        if (SUCCEEDED(hr)) transparent_ = enabled;
        return hr;
    }

    HRESULT Viewport(std::wstring_view layout) {
        if (!layout.empty()) {
            const HRESULT hr = SetTransparent(true);
            if (FAILED(hr)) return hr;
        }
        if (!fg_window_ && !layout.empty()) {
            const auto parent = reinterpret_cast<HWND>(static_cast<INT_PTR>(
                InterlockedCompareExchange64(&shared_.webview_parent_window, 0, 0)));
            fg_window_ = HgXessFgCreateWindow(parent, &shared_);
            if (!fg_window_) { SetTransparent(false); return E_FAIL; }
            InterlockedExchange64(&shared_.xess_fg_window, static_cast<LONG64>(reinterpret_cast<INT_PTR>(fg_window_)));
        }
        const HRESULT hr = fg_window_ ? HgXessFgViewport(fg_window_, layout) : S_OK;
        if (layout.empty() || FAILED(hr)) SetTransparent(false);
        return hr;
    }

    void NavigationStarting(ICoreWebView2NavigationStartingEventArgs* args) noexcept {
        navigating_ = true;
        navigation_id_ = 0;
        if (args) args->get_NavigationId(&navigation_id_);
        ClearConfiguration();
        UnpublishHostObject();
    }

    void NavigationCompleted(ICoreWebView2NavigationCompletedEventArgs* args) noexcept {
        if (!args) return;
        UINT64 id{};
        BOOL success{};
        if (FAILED(args->get_NavigationId(&id)) || (navigation_id_ && navigation_id_ != id)) return;
        navigating_ = false;
        navigation_id_ = 0;
        if (FAILED(args->get_IsSuccess(&success))) return;
        if (success) {
            PublishHostObject();
        } else {
            COREWEBVIEW2_WEB_ERROR_STATUS reason{};
            if (SUCCEEDED(args->get_WebErrorStatus(&reason)) && reason == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED)
                PublishHostObject(); // The original trusted page may still be displayed.
        }
    }

    HRESULT Configure(const std::uint32_t* args) {
        if (Busy() || publishing_frame_) return E_PENDING;
        const HgVsrFrameRequest request{kHgVsrFrameMagic, kHgVsrFrameVersion,
            args[1], args[2], args[3], args[4], args[5], args[6]};
        if (!ValidDimension(request.input_width, request.output_width) ||
                !ValidDimension(request.input_height, request.output_height) ||
                !HgVsrValidEffects(request.effects) || !HgVideoValidOrder(request.pipeline_order) ||
                (!(request.effects & kHgVsrEffect) && (request.input_width != request.output_width ||
                    request.input_height != request.output_height))) return E_INVALIDARG;
        const auto epoch = config_epoch_;
        std::array<std::shared_ptr<Buffers>, kFrameSlots> next;
        HRESULT hr = S_OK;
        for (std::uint32_t slot = 0; slot < kFrameSlots; ++slot) {
            next[slot] = std::make_shared<Buffers>(args[0], slot, request);
            hr = next[slot]->Create(*environment_.Get());
            if (FAILED(hr)) { ReportError(hr); return hr; }
        }
        hr = CheckOrigin();
        if (FAILED(hr)) return hr;
        if (Busy() || publishing_frame_ || epoch != config_epoch_) return E_PENDING;
        auto previous = std::exchange(configured_, next);
        ++config_epoch_;
        InterlockedIncrement(&shared_.history_epoch);
        for (const auto& buffers : next) {
            hr = CheckOrigin(); // Posting the first mapping may reenter navigation/reset.
            if (FAILED(hr)) break;
            if (configured_ != next) { hr = E_ABORT; break; }
            wchar_t json[160]{};
            if (swprintf_s(json, _countof(json),
                    L"{\"bridge\":\"hg-vsr-sdk\",\"kind\":\"input\",\"generation\":%u,\"slot\":%u,\"slots\":%zu}",
                    buffers->generation, buffers->slot, kFrameSlots) < 0) { hr = E_UNEXPECTED; break; }
            hr = buffer_core_->PostSharedBufferToScript(buffers->input.Get(), COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_WRITE, json);
            if (FAILED(hr)) break;
        }
        if (FAILED(hr)) {
            if (configured_ == next) configured_ = std::move(previous);
            ReportError(hr);
        }
        return hr;
    }

    HRESULT Source(std::uint32_t generation, std::wstring_view url) {
        if (Busy() || publishing_frame_) return E_PENDING;
        if (!HgGpuVideoSource::Accepts(url)) return S_FALSE;
        for (const auto& frame : configured_) if (!frame || frame->generation != generation) return E_INVALIDARG;
        const auto& request = configured_[0]->request;
        if (!gpu_source_ || gpu_url_ != url || gpu_width_ != request.input_width || gpu_height_ != request.input_height) {
            gpu_source_ = std::make_shared<HgGpuVideoSource>(std::wstring(url));
            gpu_url_ = url; gpu_width_ = request.input_width; gpu_height_ = request.input_height;
        }
        for (auto& frame : configured_) frame->gpu_source = gpu_source_;
        return S_OK;
    }

    HRESULT Submit(std::uint32_t generation, std::uint32_t sequence, const HgVideoTiming& timing, std::uint32_t slot, bool gpu_input,
            std::uint32_t media_ms) {
        if (slot >= kFrameSlots) return E_INVALIDARG;
        if (jobs_[slot]) return E_PENDING;
        const auto buffers = configured_[slot];
        if (!buffers || buffers->generation != generation) return E_INVALIDARG;
        if (gpu_input && !buffers->gpu_source) return E_INVALIDARG;
        if (!HgVideoEnabled(shared_)) return E_ABORT;
        if (!timing.rate_milli || timing.rate_milli > 64000) return E_INVALIDARG;
        HgVideoClockPublish(shared_, media_ms, timing.rate_milli);
        // Never derive any range or dimension from renderer-writable shared memory.
        HgVsrFrameRequest header{};
        std::memcpy(&header, buffers->input_data, sizeof(header));
        const auto& request = buffers->request;
        if (std::memcmp(&header, &request, sizeof(request)) != 0) return E_INVALIDARG;
        const HRESULT hr = StartWorker();
        if (FAILED(hr)) { ReportError(hr); return hr; }

        auto job = std::make_shared<FrameJob>();
        job->buffers = buffers;
        job->sequence = sequence;
        job->timing = timing;
        job->gpu_input = gpu_input;
        if (++next_ticket_ == 0) ++next_ticket_;
        job->ticket = next_ticket_;
        std::lock_guard lock(pending_mutex_);
        pending_.push_back(job.get());
        jobs_[slot] = std::move(job);
        if (!SetEvent(wake_)) {
            const HRESULT error = Win32Failure();
            pending_.pop_back();
            jobs_[slot].reset();
            ReportError(error);
            return error;
        }
        return S_OK;
    }

    bool Busy() const noexcept {
        for (const auto& job : jobs_) if (job) return true;
        return false;
    }

    bool Current(const FrameJob& job) const noexcept {
        return job.buffers == configured_[job.buffers->slot];
    }

    void Prune() noexcept {
        for (auto& job : jobs_) if (job && job->done.load(std::memory_order_acquire) &&
                (!Current(*job) || job->ticket == lost_ticket_.load(std::memory_order_acquire))) job.reset();
    }

    HRESULT Release(std::uint32_t generation, std::uint32_t sequence, std::uint32_t slot) noexcept {
        if (slot >= kFrameSlots) return E_INVALIDARG;
        auto& job = jobs_[slot];
        if (!job || job->buffers->generation != generation || job->sequence != sequence) return S_OK;
        if (!job->done.load(std::memory_order_acquire) || !job->published) return E_PENDING;
        job.reset();
        return S_OK;
    }

    HRESULT Metrics(const std::uint32_t* args) noexcept {
        if (!configured_[0] || configured_[0]->generation != args[0]) return E_ABORT;
        InterlockedExchange64(&shared_.presented_frames, args[1]);
        InterlockedExchange(&shared_.presented_fps_x100, static_cast<LONG>(args[2]));
        InterlockedExchange(&shared_.capture_us, static_cast<LONG>(args[3]));
        InterlockedExchange(&shared_.present_us, static_cast<LONG>(args[4]));
        InterlockedExchange(&shared_.round_trip_us, static_cast<LONG>(args[5]));
        InterlockedExchange(&shared_.native_us, static_cast<LONG>(args[6]));
        InterlockedExchange64(&shared_.frame_metrics_tick, static_cast<LONG64>(GetTickCount64()));
        return S_OK;
    }

    HRESULT StartWorker() noexcept {
        if (worker_started_) return S_OK;
        const auto thread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, WorkerEntry, this, 0, nullptr));
        if (!thread) return E_OUTOFMEMORY;
        CloseHandle(thread);
        worker_started_ = true;
        return S_OK;
    }

    static unsigned __stdcall WorkerEntry(void* context) noexcept {
        auto& bridge = *static_cast<SharedBridge*>(context);
        const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::deque<FrameJob*> submitted;
        for (;;) {
            while (submitted.size() < kFrameSlots) {
                FrameJob* job{};
                {
                    std::lock_guard lock(bridge.pending_mutex_);
                    if (bridge.pending_.empty()) break;
                    job = bridge.pending_.front();
                    bridge.pending_.pop_front();
                }
                bridge.Enqueue(*job);
                if (SUCCEEDED(job->result)) submitted.push_back(job);
                else bridge.Retire(*job);
            }
            if (submitted.empty()) {
                if (WaitForSingleObject(bridge.wake_, INFINITE) != WAIT_OBJECT_0) break;
                continue;
            }
            if (submitted.size() == 1) {
                // A new input can wake the worker before readback completes.
                // Queue that frame first so GPU execution overlaps Map/memcpy.
                HANDLE events[]{bridge.wake_, submitted.front()->buffers->readback.ReadyEvent()};
                const auto wait = WaitForMultipleObjects(2, events, FALSE, INFINITE);
                if (wait == WAIT_OBJECT_0) continue;
                if (wait != WAIT_OBJECT_0 + 1) submitted.front()->result = Win32Failure();
            }
            auto* job = submitted.front();
            submitted.pop_front();
            bridge.Retire(*job);
        }
        if (SUCCEEDED(apartment)) CoUninitialize();
        return 0;
    }

    void Enqueue(FrameJob& job) noexcept {
        auto& frame = *job.buffers; // COM references stay owned/released on the UI thread.
        job.started = std::chrono::steady_clock::now();
        try {
            if (!Read(shared_.owner_alive) || !HgVideoEnabled(shared_)) {
                job.result = E_ABORT;
            } else if (job.gpu_input) {
                job.result = HgVsrEnqueueGpuFrame(frame.request, *frame.gpu_source, &shared_, frame.readback,
                    &job.failure, job.timing, true, &job.input_error);
                if (FAILED(job.input_error)) InterlockedExchange(&shared_.gpu_input_active, 0);
            } else {
                job.result = HgVsrEnqueueFrame(frame.request, frame.input_data + sizeof(frame.request),
                    frame.pixels, &shared_, frame.readback, &job.failure, job.timing, true);
            }
        } catch (const std::bad_alloc&) {
            job.result = E_OUTOFMEMORY;
        } catch (...) {
            job.result = E_UNEXPECTED;
        }
        job.sdk_result = static_cast<std::uint32_t>(Read(shared_.sdk_result));
        job.hdr_sdk_result = static_cast<std::uint32_t>(Read(shared_.hdr_sdk_result));
        job.dlss_sdk_result = static_cast<std::uint32_t>(Read(shared_.dlss_sdk_result));
    }

    void Retire(FrameJob& job) noexcept {
        auto& frame = *job.buffers;
        if (SUCCEEDED(job.result)) {
            std::size_t written{};
            job.result = HgVsrFinishFrame(frame.readback, frame.output_data, frame.output_capacity, &written);
            if (SUCCEEDED(job.result) && written != frame.output_capacity) job.result = E_UNEXPECTED;
        }
        job.processing_us = static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - job.started).count());
        InterlockedExchange(&shared_.last_blit_hr, job.result);
        if (FAILED(job.result)) {
            std::memset(frame.output_data, 0, sizeof(HgVsrFrameResponse));
            if (job.result != E_ABORT && SUCCEEDED(job.input_error)) InterlockedIncrement64(&shared_.fallbacks);
        }
        const auto ticket = job.ticket;
        job.done.store(true, std::memory_order_release);
        // From here the UI may consume and destroy the job at any time.
        if (!PostMessageW(window_, kFrameReady, ticket, 0)) {
            ReportError(Win32Failure());
            lost_ticket_.store(ticket, std::memory_order_release);
        }
    }

    void Complete(UINT_PTR ticket) noexcept {
        for (auto& entry : jobs_) {
            if (!entry || ticket != entry->ticket || !entry->done.load(std::memory_order_acquire)) continue;
            const auto job = entry; // COM calls may reenter release/reset on this UI thread.
            if (!Current(*job)) { entry.reset(); return; }
            job->published = true;
            publishing_frame_ = true;
            const HRESULT hr = PublishFrame(*job);
            publishing_frame_ = false;
            if (FAILED(hr) && entry == job) entry.reset();
            return;
        }
    }

    HRESULT PublishFrame(const FrameJob& job) noexcept {
        if (FAILED(CheckOrigin()) || !Current(job)) return E_ABORT;
        wchar_t json[768]{};
        const bool native_ready=Read(shared_.fg_backend)!=kHgFgNvidia ||
            Read(shared_.nvfg_ready_epoch)==Read(shared_.history_epoch);
        const int length = swprintf_s(json, _countof(json),
            L"{\"bridge\":\"hg-vsr-sdk\",\"kind\":\"frame\",\"generation\":%u,\"sequence\":%u,\"slot\":%u,"
            L"\"result\":%u,\"sdkResult\":%u,\"hdrSdkResult\":%u,\"dlssSdkResult\":%u,"
            L"\"failedEffect\":%u,\"effectResult\":%u,\"processingMs\":%llu.%03llu,\"nativeReady\":%s,\"inputFallback\":%s,"
            L"\"videoDelayUs\":%ld,\"latencyEpoch\":%ld,\"historyEpoch\":%ld,\"latencySource\":%ld,\"latencyAgeMs\":%llu}",
            job.buffers->generation, job.sequence, job.buffers->slot, static_cast<std::uint32_t>(job.result), job.sdk_result,
            job.hdr_sdk_result, job.dlss_sdk_result, job.failure.effect, job.failure.code,
            job.processing_us / 1000, job.processing_us % 1000,native_ready?L"true":L"false",
            FAILED(job.input_error)?L"true":L"false", Read(shared_.video_delay_us), Read(shared_.video_latency_epoch),
            Read(shared_.history_epoch), Read(shared_.video_latency_source),
            GetTickCount64() - static_cast<ULONGLONG>(InterlockedCompareExchange64(&shared_.video_latency_tick,0,0)));
        if (length < 0) { ReportError(E_UNEXPECTED); return E_UNEXPECTED; }
        const HRESULT hr = buffer_core_->PostSharedBufferToScript(job.buffers->output.Get(),
            COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_ONLY, json);
        if (FAILED(hr)) ReportError(hr);
        return hr;
    }

    HRESULT CreateDispatcher() noexcept {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSW window_class{};
        window_class.lpfnWndProc = WindowProc;
        window_class.hInstance = instance;
        window_class.lpszClassName = kWindowClass;
        if (!RegisterClassW(&window_class)) {
            if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return Win32Failure();
            WNDCLASSW registered{};
            if (!GetClassInfoW(instance, kWindowClass, &registered)) return Win32Failure();
            if (registered.lpfnWndProc != WindowProc) return HRESULT_FROM_WIN32(ERROR_CLASS_ALREADY_EXISTS);
        }
        window_ = CreateWindowExW(0, kWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
        return window_ ? S_OK : Win32Failure();
    }

    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        } else if (message == kFrameReady) {
            auto* self = reinterpret_cast<SharedBridge*>(GetWindowLongPtrW(window, GWLP_USERDATA));
            if (self) self->Complete(wparam);
            return 0;
        } else if (message == WM_NCDESTROY) {
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }

    ComPtr<ICoreWebView2> core_;
    ComPtr<ICoreWebView2_17> buffer_core_;
    ComPtr<ICoreWebView2Environment12> environment_;
    ComPtr<ICoreWebView2Controller2> controller_;
    COREWEBVIEW2_COLOR previous_background_{};
    bool transparent_{};
    ComPtr<HostDispatch> host_;
    HgVsrShared& shared_;
    const DWORD ui_thread_;
    std::shared_ptr<SharedBridge> host_lifetime_;
    EventRegistrationToken starting_token_{}, completed_token_{};
    bool starting_registered_{}, completed_registered_{};
    bool navigating_{}, exposed_{};
    UINT64 navigation_id_{}, config_epoch_{};
    HWND window_{};
    HWND fg_window_{};
    HANDLE wake_{};
    bool worker_started_{}, publishing_frame_{};
    UINT_PTR next_ticket_{};
    std::array<std::shared_ptr<Buffers>, kFrameSlots> configured_;
    std::array<std::shared_ptr<FrameJob>, kFrameSlots> jobs_; // COM destruction stays on the UI thread.
    std::mutex pending_mutex_;
    std::deque<FrameJob*> pending_; // Bounded by the two owned slots; worker preserves temporal order.
    std::atomic<UINT_PTR> lost_ticket_{};
    std::shared_ptr<HgGpuVideoSource> gpu_source_;
    std::wstring gpu_url_;
    UINT gpu_width_{}, gpu_height_{};
};

HRESULT HostDispatch::Invoke(DISPID member, REFIID iid, LCID, WORD flags, DISPPARAMS* parameters,
        VARIANT* result, EXCEPINFO*, UINT* bad_argument) noexcept {
    if (result) VariantInit(result);
    if (!IsEqualIID(iid, kNullIid)) return DISP_E_UNKNOWNINTERFACE;
    const auto bridge = bridge_.lock();
    if (!bridge) return E_ACCESSDENIED;
    const HRESULT allowed = bridge->CheckOrigin();
    if (FAILED(allowed)) return allowed;
    if (!(flags & DISPATCH_METHOD) || (flags & (DISPATCH_PROPERTYPUT | DISPATCH_PROPERTYPUTREF)))
        return DISP_E_MEMBERNOTFOUND;
    if (member == kGpuSource) {
        if (!parameters || parameters->cArgs != 2 || parameters->cNamedArgs || !parameters->rgvarg ||
                parameters->rgvarg[0].vt != VT_BSTR) return DISP_E_TYPEMISMATCH;
        std::uint32_t generation{};
        if (!Uint32(parameters->rgvarg[1], generation) || !generation) return DISP_E_TYPEMISMATCH;
        const auto value = parameters->rgvarg[0].bstrVal;
        try {
            const auto hr = bridge->Source(generation, value ? std::wstring_view(value, SysStringLen(value)) : std::wstring_view{});
            if (SUCCEEDED(hr) && result) { result->vt = VT_I4; result->lVal = hr == S_OK ? 1 : 0; }
            return hr;
        } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        catch (...) { return E_UNEXPECTED; }
    }
    if (member == kViewport) {
        if (!parameters || parameters->cArgs != 1 || parameters->cNamedArgs || !parameters->rgvarg ||
                parameters->rgvarg[0].vt != VT_BSTR) return DISP_E_TYPEMISMATCH;
        const auto value = parameters->rgvarg[0].bstrVal;
        return bridge->Viewport(value ? std::wstring_view(value, SysStringLen(value)) : std::wstring_view{});
    }
    UINT count{};
    switch (member) {
    case kConfigure: count = 7; break;
    case kSubmit: count = 7; break;
    case kSubmitGpu: count = 7; break;
    case kRelease: count = 3; break;
    case kMetrics: count = 7; break;
    case kReset: break;
    default: return DISP_E_MEMBERNOTFOUND;
    }
    if (parameters && parameters->cNamedArgs) return DISP_E_NONAMEDARGS;
    if ((parameters ? parameters->cArgs : 0) != count || (count && !parameters->rgvarg)) return DISP_E_BADPARAMCOUNT;
    std::uint32_t args[7]{};
    for (UINT index = 0; index < count; ++index) {
        const UINT reversed = count - index - 1;
        if (!Uint32(parameters->rgvarg[reversed], args[index]) ||
                ((member == kConfigure || (member == kMetrics ? index == 0 : index < 2)) && !args[index])) {
            if (bad_argument) *bad_argument = reversed;
            return DISP_E_TYPEMISMATCH;
        }
    }
    try {
        const HRESULT hr = bridge->Invoke(member, args);
        if (SUCCEEDED(hr) && result) {
            result->vt = VT_I4;
            result->lVal = 1;
        }
        return hr;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}
} // namespace

void HgVsrBindWebView(ICoreWebView2Environment* environment, ICoreWebView2* core,
        ICoreWebView2Controller* controller, HgVsrShared* shared) noexcept {
    if (!shared) return;
    HRESULT hr = E_POINTER;
    try {
        if (environment && core && controller) {
            const auto bridge = std::make_shared<SharedBridge>(core, shared);
            hr = bridge->Initialize(*environment, *controller);
            if (SUCCEEDED(hr)) {
                bridge->Activate(bridge);
                return;
            }
        }
    } catch (const std::bad_alloc&) {
        hr = E_OUTOFMEMORY;
    } catch (...) {
        hr = E_UNEXPECTED;
    }
    InterlockedExchange(&shared->shared_bridge_error, hr);
}
