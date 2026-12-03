#pragma once

struct ICoreWebView2Environment;
struct ICoreWebView2;
struct ICoreWebView2Controller;
struct HgVsrShared;

// Bind on the WebView2 controller's UI thread. The bridge is owned by the host.
void HgVsrBindWebView(ICoreWebView2Environment* environment,
    ICoreWebView2* core, ICoreWebView2Controller* controller, HgVsrShared* shared) noexcept;
