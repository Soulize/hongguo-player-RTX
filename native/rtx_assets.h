#pragma once
#include <windows.h>

// Replace only the selected embed.FS data descriptors in the mapped image.
// The on-disk executable is never opened for writing.
DWORD HgRtxPatchAssets(HMODULE image, HMODULE resources) noexcept;
