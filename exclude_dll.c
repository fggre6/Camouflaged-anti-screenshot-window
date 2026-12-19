// exclude_dll.c — 注入到目标进程后，对目标进程窗口禁用常规截屏
// 由 build.bat 分别编译为 exclude_dll64.dll / exclude_dll32.dll
#define WINVER 0x0601
#define _WIN32_WINNT 0x0601
#include <windows.h>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

#define DLL_STATUS_MAGIC 0x4553444CUL   /* 'LSDE' */

typedef struct {
    DWORD magic;
    DWORD success;      /* 成功设置限制的窗口数 */
    DWORD failed;       /* 设置失败的窗口数 */
    DWORD unsupported;  /* 系统不支持 EXCLUDEFROMCAPTURE，降级 WDA_MONITOR 的窗口数 */
    DWORD lastError;    /* 第一个失败错误码，便于排查 */
    DWORD disabled;     /* 1=禁用截图中 */
    DWORD tick;         /* 上次处理时间（毫秒） */
} DllStatus;

static HANDLE    g_evDisable = NULL;
static HANDLE    g_evEnable  = NULL;
static HANDLE    g_evState   = NULL;   /* 有信号=禁用中 */
static HANDLE    g_hMap      = NULL;
static DllStatus* g_status   = NULL;
static BOOL      g_disabled  = TRUE;

/* 系统 shell 窗口，避免误伤 */
static BOOL IsShellClass(const wchar_t* cls) {
    static const wchar_t* bad[] = {
        L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
        L"Windows.UI.Core.CoreWindow", L"ApplicationFrameWindow",
        L"Windows.UI.Input.InputSite.WindowClass",
        L"Microsoft.UI.Content.DesktopChildSiteBridge",
        L"XamlExplorerHostIslandWindow", L"MultitaskingViewFrame",
        L"ForegroundStaging", L"TaskListThumbnailWnd"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        if (_wcsicmp(cls, bad[i]) == 0) return TRUE;
    }
    return FALSE;
}

typedef struct {
    DWORD pid;
    DWORD success;
    DWORD failed;
    DWORD unsupported;
    DWORD lastError;
    BOOL  disable;
} ApplyCtx;

/* 设置显示亲和性（防截图）。
   Windows 不支持对“WS_EX_LAYERED + UpdateLayeredWindow”型分层窗口（WPF AllowsTransparency 等）
   直接设置 WDA：SetWindowDisplayAffinity 返回 FALSE（错误码 8）。
   做法：在本进程内子类化该窗口，让窗口线程在一次消息处理内完成
   “去掉 WS_EX_LAYERED → 设置亲和性 → 恢复 WS_EX_LAYERED”。
   WPF 的窗口过程会在 WM_STYLECHANGING 中强行保留 WS_EX_LAYERED，因此钩子在原窗口过程之后改写 styleNew。
   实测亲和性保留，且 UpdateLayeredWindow 仍正常。钩子保留（消息全部转发给原过程），避免与队列里的消息竞态。 */
#define WM_APP_SET_AFFINITY (WM_APP + 0x5A1)
#define AFF_MAX_HOOKS 16
typedef struct {
    HWND      hwnd;
    WNDPROC   orig;
    LONG_PTR  overrideEx;
    volatile LONG overrideActive;
} AffinityHook;
static AffinityHook g_affHooks[AFF_MAX_HOOKS];

static AffinityHook* AffFind(HWND h) {
    for (int i = 0; i < AFF_MAX_HOOKS; ++i)
        if (g_affHooks[i].hwnd == h) return &g_affHooks[i];
    return NULL;
}

static LRESULT CALLBACK AffinityHookProc(HWND h, UINT msg, WPARAM wParam, LPARAM lParam) {
    AffinityHook* hk = AffFind(h);
    if (!hk || !hk->orig) return DefWindowProcW(h, msg, wParam, lParam);
    if (msg == WM_STYLECHANGING && lParam && (int)wParam == GWL_EXSTYLE && hk->overrideActive) {
        LRESULT r = CallWindowProcW(hk->orig, h, msg, wParam, lParam);
        ((STYLESTRUCT*)lParam)->styleNew = hk->overrideEx;
        return r;
    }
    if (msg == WM_APP_SET_AFFINITY) {
        DWORD affinity = (DWORD)wParam;
        LONG_PTR curEx = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if (SetWindowDisplayAffinity(h, affinity)) return 1;
        if (!(curEx & WS_EX_LAYERED)) return 0;
        hk->overrideEx = curEx & ~WS_EX_LAYERED;
        hk->overrideActive = 1;
        SetWindowLongPtrW(h, GWL_EXSTYLE, hk->overrideEx);
        BOOL ok = SetWindowDisplayAffinity(h, affinity);
        hk->overrideActive = 0;
        SetWindowLongPtrW(h, GWL_EXSTYLE, curEx);
        return ok ? 1 : 0;
    }
    return CallWindowProcW(hk->orig, h, msg, wParam, lParam);
}

static BOOL SetAffinityCompat(HWND hWnd, DWORD affinity) {
    if (SetWindowDisplayAffinity(hWnd, affinity)) return TRUE;
    DWORD err = GetLastError();
    LONG_PTR ex = GetWindowLongPtrW(hWnd, GWL_EXSTYLE);
    if (!(ex & WS_EX_LAYERED)) { SetLastError(err); return FALSE; }
    AffinityHook* hk = AffFind(hWnd);
    if (!hk) {
        int slot = -1;
        for (int i = 0; i < AFF_MAX_HOOKS; ++i)
            if (!g_affHooks[i].hwnd) { slot = i; break; }
        if (slot < 0) { SetLastError(err); return FALSE; }
        hk = &g_affHooks[slot];
        hk->orig = NULL; hk->overrideEx = 0; hk->overrideActive = 0; hk->hwnd = hWnd;
        SetLastError(0);
        LONG_PTR old = SetWindowLongPtrW(hWnd, GWLP_WNDPROC, (LONG_PTR)AffinityHookProc);
        if (!old) { hk->hwnd = NULL; SetLastError(err); return FALSE; }
        hk->orig = (WNDPROC)old;
    }
    DWORD_PTR res = 0;
    LRESULT sr = SendMessageTimeoutW(hWnd, WM_APP_SET_AFFINITY, (WPARAM)affinity, 0,
                                     SMTO_ABORTIFHUNG | SMTO_BLOCK, 300, &res);
    if (sr && res) return TRUE;
    SetLastError(err);
    return FALSE;
}

static BOOL CALLBACK EnumProc(HWND hWnd, LPARAM lParam) {
    ApplyCtx* ctx = (ApplyCtx*)lParam;

    DWORD pid = 0;
    GetWindowThreadProcessId(hWnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hWnd)) return TRUE;

    RECT rc;
    if (!GetWindowRect(hWnd, &rc)) return TRUE;
    if (rc.right - rc.left <= 0 || rc.bottom - rc.top <= 0) return TRUE;

    wchar_t cls[128] = {0};
    GetClassNameW(hWnd, cls, 128);
    if (IsShellClass(cls)) return TRUE;

    /* 已是目标状态就跳过：重复设置会让窗口非客户区不断重绘（标题栏闪烁） */
    DWORD want = ctx->disable ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE;
    DWORD cur = 0;
    if (GetWindowDisplayAffinity(hWnd, &cur) && cur == want) {
        ctx->success++;
        return TRUE;
    }

    if (!ctx->disable) {
        if (SetAffinityCompat(hWnd, WDA_NONE)) {
            ctx->success++;
        } else {
            ctx->failed++;
            if (!ctx->lastError) ctx->lastError = GetLastError();
        }
        return TRUE;
    }

    if (!SetAffinityCompat(hWnd, WDA_EXCLUDEFROMCAPTURE)) {
        DWORD err = GetLastError();
        /* 旧系统不支持 EXCLUDEFROMCAPTURE，退回 WDA_MONITOR（Win7+ 可用） */
        if (SetAffinityCompat(hWnd, WDA_MONITOR)) {
            ctx->unsupported++;
        } else {
            ctx->failed++;
            if (!ctx->lastError) ctx->lastError = err;
        }
        return TRUE;
    }

    /* 再读回来确认，避免“返回成功但实际没生效” */
    DWORD aff = 0;
    if (GetWindowDisplayAffinity(hWnd, &aff) && aff == WDA_EXCLUDEFROMCAPTURE) {
        ctx->success++;
    } else {
        ctx->failed++;
    }
    return TRUE;
}

static void PublishStatus(const ApplyCtx* ctx) {
    if (!g_status) return;
    g_status->success = ctx->success;
    g_status->failed = ctx->failed;
    g_status->unsupported = ctx->unsupported;
    g_status->lastError = ctx->lastError;
    g_status->disabled = ctx->disable ? 1 : 0;
    g_status->tick = GetTickCount();
    g_status->magic = DLL_STATUS_MAGIC;
}

static void ApplyAll(BOOL disable) {
    ApplyCtx ctx;
    ZeroMemory(&ctx, sizeof(ctx));
    ctx.pid = GetCurrentProcessId();

    ctx.disable = disable;

    /* 清理已销毁窗口对应的子类化槽位，避免句柄被复用后匹配到旧钩子 */
    for (int i = 0; i < AFF_MAX_HOOKS; ++i) {
        if (g_affHooks[i].hwnd && !IsWindow(g_affHooks[i].hwnd)) {
            g_affHooks[i].hwnd = NULL;
            g_affHooks[i].orig = NULL;
            g_affHooks[i].overrideActive = 0;
        }
    }

    EnumWindows(EnumProc, (LPARAM)&ctx);
    PublishStatus(&ctx);

    if (g_evState) {
        if (ctx.disable) SetEvent(g_evState);
        else             ResetEvent(g_evState);
    }
    g_disabled = disable;
}

static DWORD WINAPI WorkerThread(LPVOID param) {
    (void)param;
    HANDLE handles[2] = { g_evDisable, g_evEnable };
    for (;;) {
        DWORD r = WaitForMultipleObjects(2, handles, FALSE, 1000);
        if (r == WAIT_OBJECT_0) {
            ApplyAll(TRUE);
        } else if (r == WAIT_OBJECT_0 + 1) {
            ApplyAll(FALSE);
        } else if (r == WAIT_TIMEOUT) {
            /* 每秒重扫一次，覆盖后来新弹出的窗口 */
            if (g_disabled) ApplyAll(TRUE);
        } else {
            break;
        }
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    (void)lpvReserved;

    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);

        DWORD pid = GetCurrentProcessId();
        WCHAR nDis[64], nEna[64], nSta[64], nMap[64];
        wsprintfW(nDis, L"Local\\ExcludeDll_Disable_%lu", pid);
        wsprintfW(nEna, L"Local\\ExcludeDll_Enable_%lu",  pid);
        wsprintfW(nSta, L"Local\\ExcludeDll_State_%lu",   pid);
        wsprintfW(nMap, L"Local\\ExcludeDll_Status_%lu",  pid);

        g_evDisable = CreateEventW(NULL, FALSE, FALSE, nDis);
        g_evEnable  = CreateEventW(NULL, FALSE, FALSE, nEna);
        g_evState   = CreateEventW(NULL, TRUE,  FALSE, nSta);

        g_hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                    0, sizeof(DllStatus), nMap);
        if (g_hMap) {
            g_status = (DllStatus*)MapViewOfFile(g_hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(DllStatus));
            if (g_status) ZeroMemory(g_status, sizeof(DllStatus));
        }

        if (g_evDisable && g_evEnable && g_evState) {
            /* 不在 DllMain 里做耗时操作，全部交给工作线程 */
            HANDLE th = CreateThread(NULL, 0, WorkerThread, NULL, 0, NULL);
            if (th) CloseHandle(th);
        }
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (g_evDisable) { CloseHandle(g_evDisable); g_evDisable = NULL; }
        if (g_evEnable)  { CloseHandle(g_evEnable);  g_evEnable  = NULL; }
        if (g_evState)   { CloseHandle(g_evState);   g_evState   = NULL; }
        if (g_status)    { UnmapViewOfFile(g_status); g_status = NULL; }
        if (g_hMap)      { CloseHandle(g_hMap);      g_hMap = NULL; }
    }
    return TRUE;
}
