#pragma once
#include <windows.h>
#include "vsr_shared.h"

// Install only in the supplied player host, before Go initializes WebView2.
DWORD HgInstallWebViewAttach(HgVsrShared* shared) noexcept;
