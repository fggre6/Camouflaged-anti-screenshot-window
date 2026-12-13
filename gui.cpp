// gui.cpp — WebView2 图形前端宿主
// 用官方 WebView2.h（vendor）+ 动态加载 WebView2Loader.dll，避免链接 SDK 的 .lib。
// 只依赖运行时已安装的 Edge WebView2 Runtime。GUI 子系统无控制台窗口。
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#define _UNICODE
#define UNICODE
#include "gui.h"
#include "session.h"
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <string>
#include <vector>
#include <wchar.h>
#include "WebView2.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")

static GuiLogFn g_log = NULL;
static void GuiLog(const wchar_t* level, const wchar_t* msg) {
    if (g_log) g_log(level, msg);
}
void GuiSetLogSink(GuiLogFn fn) { g_log = fn; }

static ICoreWebView2*           g_webview = NULL;
static std::vector<std::wstring> g_pendingMsgs;  // WebView2 就绪前缓存的 JSON

void GuiPostJson(const wchar_t* json) {
    if (!json) return;
    if (g_webview) {
        g_webview->PostWebMessageAsJson(json);
    } else {
        g_pendingMsgs.push_back(json);   // WebView2 就绪前缓存
    }
}

/* ---------------- WebView2 动态加载 ---------------- */
typedef HRESULT (STDAPICALLTYPE *PFN_CreateEnv)(
    PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);

static HMODULE                  g_loader = NULL;
static PFN_CreateEnv            g_createEnv = NULL;
static ICoreWebView2Environment* g_env = NULL;
static ICoreWebView2Controller*  g_controller = NULL;
static HWND                      g_hwnd = NULL;

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
void GuiSetCaptureExcluded(BOOL exclude) {
    if (!g_hwnd || !IsWindow(g_hwnd)) return;
    BOOL ok = SetWindowDisplayAffinity(g_hwnd, exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    if (ok) GuiLog(L"INFO", exclude ? L"前端窗口已防截图" : L"前端窗口防截图已关闭");
}

static bool LoadWebView2Loader() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(NULL, path, MAX_PATH);
    PathRemoveFileSpecW(path);
    PathAppendW(path, L"WebView2Loader.dll");

    g_loader = LoadLibraryW(path);
    if (!g_loader) g_loader = LoadLibraryW(L"WebView2Loader.dll");
    if (!g_loader) {
        GuiLog(L"ERROR", L"无法加载 WebView2Loader.dll");
        return false;
    }
    g_createEnv = (PFN_CreateEnv)GetProcAddress(g_loader, "CreateCoreWebView2EnvironmentWithOptions");
    if (!g_createEnv) {
        GuiLog(L"ERROR", L"WebView2Loader.dll 缺少 CreateCoreWebView2EnvironmentWithOptions");
        return false;
    }
    return true;
}

/* ---------------- 回调类 ---------------- */
class ControllerCreatedHandler;
class EnvCreatedHandler : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
    volatile LONG ref = 1;
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler) {
            *ppv = static_cast<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*>(this);
            AddRef(); return S_OK;
        }
        *ppv = NULL; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref); if (!r) delete this; return r;
    }
    STDMETHODIMP Invoke(HRESULT hr, ICoreWebView2Environment* env) override;
};

class MsgReceivedHandler : public ICoreWebView2WebMessageReceivedEventHandler {
    volatile LONG ref = 1;
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2WebMessageReceivedEventHandler) {
            *ppv = static_cast<ICoreWebView2WebMessageReceivedEventHandler*>(this);
            AddRef(); return S_OK;
        }
        *ppv = NULL; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref); if (!r) delete this; return r;
    }
    STDMETHODIMP Invoke(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        LPWSTR json = NULL;
        if (args && SUCCEEDED(args->TryGetWebMessageAsString(&json)) && json) {
            SessionHandleCommand(json);   // 所有命令交给会话管理器分发
            CoTaskMemFree(json);
        }
        return S_OK;
    }
};

class ControllerCreatedHandler : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
    volatile LONG ref = 1;
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler) {
            *ppv = static_cast<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler*>(this);
            AddRef(); return S_OK;
        }
        *ppv = NULL; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref); if (!r) delete this; return r;
    }
    STDMETHODIMP Invoke(HRESULT hr, ICoreWebView2Controller* ctrl) override {
        if (FAILED(hr) || !ctrl) { GuiLog(L"ERROR", L"创建 WebView2 控制器失败"); return hr; }
        g_controller = ctrl; g_controller->AddRef();
        g_controller->get_CoreWebView2(&g_webview);

        g_webview->AddScriptToExecuteOnDocumentCreated(
            L"window.__app = { post: function(o){ window.chrome.webview.postMessage(JSON.stringify(o)); } };", NULL);
        g_webview->add_WebMessageReceived(new MsgReceivedHandler(), NULL);

        RECT rc; GetClientRect(g_hwnd, &rc);
        g_controller->put_Bounds(rc);

        // 加载本地前端 index.html
        wchar_t dir[MAX_PATH]; GetModuleFileNameW(NULL, dir, MAX_PATH);
        PathRemoveFileSpecW(dir);
        std::wstring url = std::wstring(L"file:///") + dir + L"/ui/index.html";
        for (size_t i = 0; i < url.size(); ++i) if (url[i] == L'\\') url[i] = L'/';
        g_webview->Navigate(url.c_str());

        GuiLog(L"INFO", L"WebView2 已就绪");
        // 推送就绪前缓存的消息
        for (size_t i = 0; i < g_pendingMsgs.size(); ++i)
            g_webview->PostWebMessageAsJson(g_pendingMsgs[i].c_str());
        g_pendingMsgs.clear();
        SessionOnGuiReady();
        g_webview->PostWebMessageAsJson(L"{\"event\":\"ready\"}");
        return S_OK;
    }
};

HRESULT EnvCreatedHandler::Invoke(HRESULT hr, ICoreWebView2Environment* env) {
    if (FAILED(hr) || !env) { GuiLog(L"ERROR", L"创建 WebView2 环境失败"); return hr; }
    g_env = env; env->AddRef();
    env->CreateCoreWebView2Controller(g_hwnd, new ControllerCreatedHandler());
    return S_OK;
}

/* ---------------- Win32 宿主窗口 ---------------- */
static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
        if (g_controller) { RECT rc; GetClientRect(h, &rc); g_controller->put_Bounds(rc); }
        return 0;
    case WM_CLOSE:
        DestroyWindow(h); return 0;
    case WM_DESTROY:
        SessionShutdown();
        if (g_controller) { g_controller->Release(); g_controller = NULL; }
        if (g_env) { g_env->Release(); g_env = NULL; }
        if (g_loader) { FreeLibrary(g_loader); g_loader = NULL; }
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int GuiRun(HINSTANCE hInst, int nCmdShow) {
    CoInitialize(NULL);
    if (!LoadWebView2Loader()) { CoUninitialize(); return 2; }

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"CamoToolGuiHost";
    wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCE(1), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCE(1), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
    RegisterClassExW(&wc);

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"窗口管控中心",
                             WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             1100, 720, NULL, NULL, hInst, NULL);
    if (!g_hwnd) { CoUninitialize(); return 3; }
    ShowWindow(g_hwnd, nCmdShow);
    UpdateWindow(g_hwnd);

    HRESULT hr = g_createEnv(NULL, NULL, NULL, new EnvCreatedHandler());
    if (FAILED(hr)) { GuiLog(L"ERROR", L"启动 WebView2 环境失败"); }

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    CoUninitialize();
    return 0;
}
