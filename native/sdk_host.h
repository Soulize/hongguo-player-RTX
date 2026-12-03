#pragma once

#include <windows.h>
#include <cstddef>
#include <vector>
#include <memory>
#include "vsr_frame.h"
#include "vsr_shared.h"
#include "frame_guidance.h"

struct HgVideoFrameFailure {
    std::uint32_t effect{}, code{};
};
class HgGpuVideoSource;

// A reusable staging slot. Enqueue records GPU work; Finish maps only this
// slot, allowing the next frame to run on the GPU during CPU copy/presentation.
struct HgVideoReadback {
    struct Impl;
    std::unique_ptr<Impl> impl;
    HgVideoReadback();
    ~HgVideoReadback();
    HANDLE ReadyEvent() const noexcept;
};

HRESULT HgVsrEnqueueFrame(const HgVsrFrameRequest& request, const unsigned char* rgba,
    std::size_t bytes, HgVsrShared* shared, HgVideoReadback& readback,
    HgVideoFrameFailure* failure = nullptr, const HgVideoTiming& timing = {}, bool native_ack_only = false);
HRESULT HgVsrEnqueueGpuFrame(const HgVsrFrameRequest& request, HgGpuVideoSource& source,
    HgVsrShared* shared, HgVideoReadback& readback, HgVideoFrameFailure* failure,
    const HgVideoTiming& timing, bool native_ack_only, HRESULT* input_error);
HRESULT HgVsrFinishFrame(HgVideoReadback& readback, unsigned char* output, std::size_t capacity,
    std::size_t* written);

// Writes a HgVsrFrameResponse followed by tightly packed RGBA8 or HDR10 RGB10A2.
// written is zero on failure; output must have room for the whole response.
HRESULT HgVsrCpuFrameToBuffer(const HgVsrFrameRequest& request,
    const unsigned char* rgba, std::size_t bytes,
    unsigned char* output, std::size_t capacity, HgVsrShared* shared, std::size_t* written,
    HgVideoFrameFailure* failure = nullptr, const HgVideoTiming& timing = {});

// On success, output contains the same response and pixels as the buffer API.
// On failure, output is empty.
HRESULT HgVsrCpuFrame(const HgVsrFrameRequest& request,
    const unsigned char* rgba, std::size_t bytes,
    std::vector<unsigned char>& output, HgVsrShared* shared);
