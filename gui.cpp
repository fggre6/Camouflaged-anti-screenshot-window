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
static DWORD                     g_uiThreadId = 0;
static HWND                      g_hwnd = NULL;
static const UINT                WM_GUI_POST_JSON = WM_APP + 100;  // 跨线程投递到 UI 线程

/* 必须在 UI 线程执行：把 JSON 真正发给前端 */
static void PostJsonOnUiThread(const wchar_t* json) {
    if (!json || !g_webview) return;
    HRESULT hr = g_webview->PostWebMessageAsJson(json);
    if (FAILED(hr)) GuiLog(L"ERROR", L"PostWebMessageAsJson 失败");
}

/* 线程安全：WebView2 的 COM 接口只能在 UI 线程使用。
   后台线程（快捷注入扫描等）调用时，改为 PostMessage 把字符串移交 UI 线程发送。
   json 用 _wcsdup 复制，由 WndProc 释放。 */
void GuiPostJson(const wchar_t* json) {
    if (!json) return;
    if (GetCurrentThreadId() != g_uiThreadId || !g_uiThreadId) {
        if (g_hwnd) {
            wchar_t* copy = _wcsdup(json);
            if (copy && !PostMessageW(g_hwnd, WM_GUI_POST_JSON, 0, (LPARAM)copy)) free(copy);
        }
        return;   // UI 线程未就绪时丢弃（前端会在握手时重新拉全量）
    }
    if (g_webview) {
        PostJsonOnUiThread(json);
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

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
void GuiSetCaptureExcluded(BOOL exclude) {
    if (!g_hwnd || !IsWindow(g_hwnd)) return;
    BOOL ok = SetWindowDisplayAffinity(g_hwnd, exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    if (ok) GuiLog(L"INFO", exclude ? L"前端窗口已防截图" : L"前端窗口防截图已关闭");
}

#ifndef MOD_NOREPEAT
#define MOD_NOREPEAT 0x4000
#endif
static const int HOTKEY_ID_HIDE_ALL = 0x4801;
static BOOL g_hideAllRegistered = FALSE;

BOOL GuiSetHideAllHotkey(UINT mods, UINT vk, BOOL enable) {
    if (!g_hwnd || !IsWindow(g_hwnd)) return FALSE;
    if (g_hideAllRegistered) {
        UnregisterHotKey(g_hwnd, HOTKEY_ID_HIDE_ALL);
        g_hideAllRegistered = FALSE;
    }
    if (!enable) return TRUE;
    if (!RegisterHotKey(g_hwnd, HOTKEY_ID_HIDE_ALL, mods | MOD_NOREPEAT, vk)) {
        GuiLog(L"ERROR", L"注册一键隐藏快捷键失败（可能已被其他程序占用）");
        return FALSE;
    }
    g_hideAllRegistered = TRUE;
    return TRUE;
}

void GuiMinimizeSelf(void) {
    if (g_hwnd && IsWindow(g_hwnd)) ShowWindow(g_hwnd, SW_MINIMIZE);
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
        MessageBoxW(NULL,
            L"缺少 WebView2Loader.dll。\n\n请把 WebView2Loader.dll 放到本程序同一目录下再运行。",
            L"无法启动", MB_ICONERROR | MB_OK);
        return false;
    }
    g_createEnv = (PFN_CreateEnv)GetProcAddress(g_loader, "CreateCoreWebView2EnvironmentWithOptions");
    if (!g_createEnv) {
        GuiLog(L"ERROR", L"WebView2Loader.dll 缺少 CreateCoreWebView2EnvironmentWithOptions");
        MessageBoxW(NULL, L"WebView2Loader.dll 版本不匹配或已损坏。", L"无法启动", MB_ICONERROR | MB_OK);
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

/* 渲染进程崩溃时的事件处理器：记录并请求重载，避免界面一直黑屏 */
class ProcessFailedHandler : public ICoreWebView2ProcessFailedEventHandler {
    volatile LONG ref = 1;
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2ProcessFailedEventHandler) {
            *ppv = static_cast<ICoreWebView2ProcessFailedEventHandler*>(this);
            AddRef(); return S_OK;
        }
        *ppv = NULL; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref); if (!r) delete this; return r;
    }
    STDMETHODIMP Invoke(ICoreWebView2* sender, ICoreWebView2ProcessFailedEventArgs* args) override {
        COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
        if (args) args->get_ProcessFailedKind(&kind);
        wchar_t buf[128];
        swprintf(buf, 128, L"WebView2 进程异常，kind=%d，正在重载界面", (int)kind);
        GuiLog(L"ERROR", buf);
        if (sender) sender->Reload();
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
        g_webview->add_ProcessFailed(new ProcessFailedHandler(), NULL);   // 渲染崩溃自动重载

        RECT rc; GetClientRect(g_hwnd, &rc);
        g_controller->put_Bounds(rc);

        // 加载本地前端 index.html
        wchar_t dir[MAX_PATH]; GetModuleFileNameW(NULL, dir, MAX_PATH);
        PathRemoveFileSpecW(dir);
        std::wstring uiFile = std::wstring(dir) + L"\\ui\\index.html";
        if (GetFileAttributesW(uiFile.c_str()) == INVALID_FILE_ATTRIBUTES) {
            GuiLog(L"ERROR", L"找不到 ui\\index.html");
            MessageBoxW(NULL,
                L"找不到界面文件 ui\\index.html。\n\n"
                L"请确保下载后保持以下目录结构：\n"
                L"  camouflage-gui.exe\n"
                L"  WebView2Loader.dll\n"
                L"  ui\\index.html、style.css、app.js",
                L"缺少界面文件", MB_ICONERROR | MB_OK);
            return hr;
        }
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
    case WM_HOTKEY:
        if ((int)wp == HOTKEY_ID_HIDE_ALL) {
            SessionTriggerHideAll();
            return 0;
        }
        break;
    case WM_GUI_POST_JSON: {
        wchar_t* json = (wchar_t*)lp;
        if (json) { PostJsonOnUiThread(json); free(json); }
        return 0;
    }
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
    g_uiThreadId = GetCurrentThreadId();   // 记录 UI 线程，供跨线程投递判断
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

    // 依屏幕工作区确定初始大小：至少 1000x700，尽量占工作区 85%
    RECT work; SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int ww = work.right - work.left, wh = work.bottom - work.top;
    int cw = ww * 85 / 100, ch = wh * 88 / 100;
    if (cw < 1000) cw = 1000;
    if (ch < 700) ch = 700;
    if (cw > ww) cw = ww;
    if (ch > wh) ch = wh;
    int cx = work.left + (ww - cw) / 2;
    int cy = work.top + (wh - ch) / 2;

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"窗口管控中心",
                             WS_OVERLAPPEDWINDOW, cx, cy, cw, ch, NULL, NULL, hInst, NULL);
    if (!g_hwnd) { CoUninitialize(); return 3; }
    ShowWindow(g_hwnd, nCmdShow == SW_SHOWDEFAULT ? SW_SHOWNORMAL : nCmdShow);
    UpdateWindow(g_hwnd);

    // 关闭 GPU 硬件加速：部分环境下 WebView2 的 GPU 进程会崩溃（ProcessFailed kind=GPU_EXITED），
    // 连带渲染进程退出，表现为界面用着用着突然黑屏。改用软件渲染换取稳定。
    // 通过官方支持的环境变量传递，避免自行构造 ICoreWebView2EnvironmentOptions
    //（旧版 WebView2Loader 不导出工厂函数，自实现对象会导致创建环境失败）。
    SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", L"--disable-gpu --disable-gpu-compositing");
    HRESULT hr = g_createEnv(NULL, NULL, NULL, new EnvCreatedHandler());
    if (FAILED(hr)) {
        GuiLog(L"ERROR", L"启动 WebView2 环境失败");
        MessageBoxW(NULL,
            L"无法启动 WebView2 环境。\n\n"
            L"通常是因为系统缺少 Microsoft Edge WebView2 运行时。\n"
            L"请安装 WebView2 Runtime（微软官网免费下载）后重试。",
            L"缺少 WebView2 运行时", MB_ICONERROR | MB_OK);
    }

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    CoUninitialize();
    return 0;
}
