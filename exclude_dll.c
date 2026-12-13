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
static HANDLE    g_evRoam    = NULL;   /* 有信号=漫游中，临时放开原窗口 */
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
        if (SetWindowDisplayAffinity(hWnd, WDA_NONE)) {
            ctx->success++;
        } else {
            ctx->failed++;
            if (!ctx->lastError) ctx->lastError = GetLastError();
        }
        return TRUE;
    }

    if (!SetWindowDisplayAffinity(hWnd, WDA_EXCLUDEFROMCAPTURE)) {
        DWORD err = GetLastError();
        /* 旧系统不支持 EXCLUDEFROMCAPTURE，退回 WDA_MONITOR（Win7+ 可用） */
        if (SetWindowDisplayAffinity(hWnd, WDA_MONITOR)) {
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

    /* 漫游查看窗需要抓原窗口画面，漫游期间临时放开本进程窗口的截图限制。
       查看窗由主程序自己设置排除截图，所以屏幕上看到的内容仍然受保护。 */
    BOOL roaming = (g_evRoam && WaitForSingleObject(g_evRoam, 0) == WAIT_OBJECT_0);
    ctx.disable = (disable && !roaming);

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
    HANDLE handles[3] = { g_evDisable, g_evEnable, g_evRoam };
    for (;;) {
        DWORD r = WaitForMultipleObjects(3, handles, FALSE, 1000);
        if (r == WAIT_OBJECT_0) {
            ApplyAll(TRUE);
        } else if (r == WAIT_OBJECT_0 + 1) {
            ApplyAll(FALSE);
        } else if (r == WAIT_OBJECT_0 + 2) {
            ApplyAll(g_disabled);   /* 漫游开关变化，按当前状态重算 */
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
        WCHAR nDis[64], nEna[64], nSta[64], nMap[64], nRoam[64];
        wsprintfW(nDis,  L"Local\\ExcludeDll_Disable_%lu", pid);
        wsprintfW(nEna,  L"Local\\ExcludeDll_Enable_%lu",  pid);
        wsprintfW(nSta,  L"Local\\ExcludeDll_State_%lu",   pid);
        wsprintfW(nMap,  L"Local\\ExcludeDll_Status_%lu",  pid);
        wsprintfW(nRoam, L"Local\\ExcludeDll_Roam_%lu",    pid);

        g_evDisable = CreateEventW(NULL, FALSE, FALSE, nDis);
        g_evEnable  = CreateEventW(NULL, FALSE, FALSE, nEna);
        g_evState   = CreateEventW(NULL, TRUE,  FALSE, nSta);
        g_evRoam    = CreateEventW(NULL, TRUE,  FALSE, nRoam);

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
        if (g_evRoam)    { CloseHandle(g_evRoam);    g_evRoam    = NULL; }
        if (g_status)    { UnmapViewOfFile(g_status); g_status = NULL; }
        if (g_hMap)      { CloseHandle(g_hMap);      g_hMap = NULL; }
    }
    return TRUE;
}
