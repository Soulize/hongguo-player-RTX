#include "xess_fg.h"
#include "vsr_shared.h"
#include <array>
#include <cwctype>

namespace {
constexpr wchar_t kClass[]=L"Hongguo.Video.XeSSFG.v1";
struct WindowState {
    HgVsrShared* shared;
    bool viewport{};
};
void Refresh(HWND window,WindowState& state) {
    const auto parent=GetParent(window);
    const auto tick=static_cast<ULONGLONG>(InterlockedCompareExchange64(&state.shared->xess_fg_last_tick,0,0));
    const bool visible=state.viewport && InterlockedCompareExchange(&state.shared->xess_fg_enabled,0,0) &&
        tick && InterlockedCompareExchange(&state.shared->owner_alive,0,0) && IsWindowVisible(parent) && !IsIconic(parent);
    if (!!IsWindowVisible(window)!=visible) {
        if (visible) SetWindowPos(window,HWND_BOTTOM,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_SHOWWINDOW);
        else ShowWindow(window,SW_HIDE);
    }
}
LRESULT CALLBACK WindowProc(HWND window,UINT message,WPARAM wparam,LPARAM lparam) {
    auto* state=reinterpret_cast<WindowState*>(GetWindowLongPtrW(window,GWLP_USERDATA));
    if (message==WM_NCCREATE) {
        auto* create=reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(window,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    } else if (message==WM_TIMER && state) { Refresh(window,*state); return 0; }
    else if (message==WM_NCHITTEST) return HTTRANSPARENT;
    else if (message==WM_ERASEBKGND) return 1;
    else if (message==WM_NCDESTROY) { delete state; SetWindowLongPtrW(window,GWLP_USERDATA,0); }
    return DefWindowProcW(window,message,wparam,lparam);
}
bool Number(std::wstring_view& text,int& value) {
    if (text.empty()) return false;
    const bool negative=text.front()==L'-'; if (negative) text.remove_prefix(1);
    unsigned result=0,count=0;
    while (!text.empty() && text.front()>=L'0' && text.front()<=L'9') {
        result=result*10+text.front()-L'0'; if (result>65536) return false;
        ++count; text.remove_prefix(1);
    }
    value=negative ? -static_cast<int>(result):static_cast<int>(result);
    return count!=0;
}
template<std::size_t N> bool Tuple(std::wstring_view& text,std::array<int,N>& values) {
    for (std::size_t i=0;i<N;++i) {
        if (i) { if (text.empty() || text.front()!=L',') return false; text.remove_prefix(1); }
        if (!Number(text,values[i])) return false;
    }
    return true;
}
}
HWND HgXessFgCreateWindow(HWND parent,HgVsrShared* shared) {
    if (!shared || !IsWindow(parent)) return nullptr;
    DWORD pid{}; const auto thread=GetWindowThreadProcessId(parent,&pid);
    if (pid!=GetCurrentProcessId() || thread!=GetCurrentThreadId()) return nullptr;
    WNDCLASSW cls{}; cls.hInstance=GetModuleHandleW(nullptr); cls.lpfnWndProc=WindowProc; cls.lpszClassName=kClass;
    if (!RegisterClassW(&cls) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS) return nullptr;
    auto* state=new(std::nothrow) WindowState{shared};
    if (!state) return nullptr;
    const auto window=CreateWindowExW(WS_EX_NOACTIVATE,kClass,L"",WS_CHILD,
        0,0,1,1,parent,nullptr,cls.hInstance,state);
    if (!window) { delete state; return nullptr; }
    SetTimer(window,1,16,nullptr);
    return window;
}
HRESULT HgXessFgViewport(HWND window,std::wstring_view text) {
    if (!IsWindow(window) || GetWindowThreadProcessId(window,nullptr)!=GetCurrentThreadId()) return E_ACCESSDENIED;
    auto* state=reinterpret_cast<WindowState*>(GetWindowLongPtrW(window,GWLP_USERDATA));
    if (!state) return E_UNEXPECTED;
    if (text.empty()) { state->viewport=false; ShowWindow(window,SW_HIDE); return S_OK; }
    std::array<int,8> base{};
    if (text.size()>128 || !Tuple(text,base) || !text.empty() || base[2]<1 || base[3]<1 || base[2]>16384 || base[3]>16384 ||
            base[4]<0 || base[5]<0 || base[6]>base[2] || base[7]>base[3] ||
            base[6]<=base[4] || base[7]<=base[5]) return E_INVALIDARG;
    HRGN region=CreateRectRgn(base[4],base[5],base[6],base[7]);
    if (!region) return E_OUTOFMEMORY;
    // One complete video surface below WebView2's alpha UI. No comment strips
    // or cursor holes exposing a separately timed canvas frame.
    if (!SetWindowPos(window,HWND_BOTTOM,base[0],base[1],base[2],base[3],SWP_NOACTIVATE|SWP_NOOWNERZORDER)) {
        DeleteObject(region); return HRESULT_FROM_WIN32(GetLastError());
    }
    if (!SetWindowRgn(window,region,FALSE)) { DeleteObject(region);return E_FAIL; }
    state->viewport=true; Refresh(window,*state);
    return S_OK;
}
