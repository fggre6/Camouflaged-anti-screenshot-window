// cmd_tool.c — 主程序
// 默认模式：读 config.ini → 注册快捷键 → 倒计时 5 秒 → 处理当前前台窗口
// 旧交互模式：cmd_tool.exe --list
#define WINVER 0x0601
#define _WIN32_WINNT 0x0601
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>
#include "util.h"
#include "config.h"
#include "camouflage.h"
#include "roam.h"

#ifndef MOD_NOREPEAT
#define MOD_NOREPEAT 0x4000
#endif

#define MAX_WINDOWS 512
#define MAX_TITLE   256
#define HIDDEN_CLASS L"CamoToolHiddenWnd"

/* 与 exclude_dll.c 保持一致的共享状态结构 */
#define DLL_STATUS_MAGIC 0x4553444CUL
typedef struct {
    DWORD magic;
    DWORD success;
    DWORD failed;
    DWORD unsupported;
    DWORD lastError;
    DWORD disabled;
    DWORD tick;
} DllStatus;

enum {
    HK_SCREEN = 1,
    HK_CAMO,
    HK_ROAM,
    HK_REPICK,
    HK_ROAM_UP,
    HK_ROAM_DOWN,
    HK_ROAM_LEFT,
    HK_ROAM_RIGHT
};

typedef struct {
    HWND  hwnd;
    DWORD pid;
    WCHAR title[MAX_TITLE];
} WinInfo;

static Config g_cfg;
static HWND   g_hidden = NULL;
static HWND   g_target = NULL;

static BOOL   g_scrInjected = FALSE;
static BOOL   g_scrDisabled = FALSE;
static DWORD  g_scrPid = 0;

static WinInfo g_windows[MAX_WINDOWS];
static int     g_count = 0;

static void OnHotkey(int id);

/* ============================================================
 * 目标窗口判定
 * ============================================================ */
static BOOL IsOwnProcessWindow(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    return pid == GetCurrentProcessId();
}

static BOOL IsBlockedTarget(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return TRUE;
    if (IsOwnProcessWindow(hwnd)) return TRUE;

    wchar_t cls[128] = {0};
    GetClassNameW(hwnd, cls, 128);
    static const wchar_t* badCls[] = {
        L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
        L"Windows.UI.Core.CoreWindow", L"ApplicationFrameWindow",
        L"Windows.UI.Input.InputSite.WindowClass",
        L"Microsoft.UI.Content.DesktopChildSiteBridge",
        L"XamlExplorerHostIslandWindow", L"MultitaskingViewFrame",
        L"ForegroundStaging", L"TaskListThumbnailWnd"
    };
    for (size_t i = 0; i < sizeof(badCls) / sizeof(badCls[0]); i++) {
        if (_wcsicmp(cls, badCls[i]) == 0) return TRUE;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    wchar_t exe[MAX_NAME_LEN];
    if (ConfigGetExeName(pid, exe, MAX_NAME_LEN) &&
        ConfigProcessIsWhitelisted(&g_cfg, exe)) {
        return TRUE;
    }
    return FALSE;
}

static BOOL TargetIs32Bit(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return FALSE;

    BOOL wow = FALSE;
    if (!IsWow64Process(h, &wow)) wow = FALSE;
    CloseHandle(h);
    return wow ? TRUE : FALSE;
}

/* ============================================================
 * 模块1：DLL 注入与状态控制
 * ============================================================ */
static BOOL WaitDllReady(DWORD pid, DWORD timeoutMs) {
    wchar_t name[64];
    swprintf(name, 64, L"Local\\ExcludeDll_Status_%lu", pid);

    DWORD waited = 0;
    while (waited < timeoutMs) {
        HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
        if (h) {
            DllStatus* st = (DllStatus*)MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(DllStatus));
            BOOL ready = (st && st->magic == DLL_STATUS_MAGIC);
            if (st) UnmapViewOfFile(st);
            CloseHandle(h);
            if (ready) return TRUE;
        }
        Sleep(100);
        waited += 100;
    }
    return FALSE;
}

static BOOL ReadDllStatus(DWORD pid, DllStatus* out) {
    wchar_t name[64];
    swprintf(name, 64, L"Local\\ExcludeDll_Status_%lu", pid);

    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    if (!h) return FALSE;

    DllStatus* st = (DllStatus*)MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(DllStatus));
    if (!st) { CloseHandle(h); return FALSE; }
    *out = *st;
    UnmapViewOfFile(st);
    CloseHandle(h);
    return out->magic == DLL_STATUS_MAGIC;
}

static BOOL InjectDirect(DWORD pid, const WCHAR* dllPath) {
    HANDLE hProc = OpenProcess(
        PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_CREATE_THREAD,
        FALSE, pid);
    if (!hProc) {
        LogError(L"无法打开进程 PID=%lu，错误码 %lu（请以管理员身份运行）", pid, GetLastError());
        return FALSE;
    }

    size_t pathSize = (wcslen(dllPath) + 1) * sizeof(WCHAR);
    LPVOID pRemote = VirtualAllocEx(hProc, NULL, pathSize,
                                    MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!pRemote) {
        LogError(L"VirtualAllocEx 失败，错误码 %lu", GetLastError());
        CloseHandle(hProc);
        return FALSE;
    }

    if (!WriteProcessMemory(hProc, pRemote, dllPath, pathSize, NULL)) {
        LogError(L"WriteProcessMemory 失败，错误码 %lu", GetLastError());
        VirtualFreeEx(hProc, pRemote, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return FALSE;
    }

    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC pLoadLib = GetProcAddress(hKernel32, "LoadLibraryW");
    if (!pLoadLib) {
        LogError(L"无法获取 LoadLibraryW 地址");
        VirtualFreeEx(hProc, pRemote, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return FALSE;
    }

    HANDLE hThread = CreateRemoteThread(hProc, NULL, 0,
                                        (LPTHREAD_START_ROUTINE)pLoadLib,
                                        pRemote, 0, NULL);
    if (!hThread) {
        LogError(L"CreateRemoteThread 失败，错误码 %lu", GetLastError());
        VirtualFreeEx(hProc, pRemote, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return FALSE;
    }

    WaitForSingleObject(hThread, 8000);
    DWORD exitCode = 0;
    GetExitCodeThread(hThread, &exitCode);

    CloseHandle(hThread);
    VirtualFreeEx(hProc, pRemote, 0, MEM_RELEASE);
    CloseHandle(hProc);

    if (exitCode == 0) {
        LogError(L"目标进程 LoadLibraryW 返回 NULL（可能被程序策略阻止）");
        return FALSE;
    }
    return TRUE;
}

static BOOL InjectViaHelper(DWORD pid, const wchar_t* dllPath) {
    wchar_t helper[MAX_PATH];
    GetExeSibling(L"inject32.exe", helper, MAX_PATH);
    if (GetFileAttributesW(helper) == INVALID_FILE_ATTRIBUTES) {
        LogError(L"找不到 32 位注入助手 inject32.exe");
        return FALSE;
    }

    wchar_t cmd[MAX_PATH * 3];
    swprintf(cmd, MAX_PATH * 3, L"\"%ls\" %lu \"%ls\"", helper, pid, dllPath);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);

    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, NULL, &si, &pi)) {
        LogError(L"启动 32 位注入助手失败，错误码 %lu", GetLastError());
        return FALSE;
    }

    WaitForSingleObject(pi.hProcess, 15000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (code != 0) {
        LogError(L"32 位注入助手返回失败（退出码 %lu）", code);
        return FALSE;
    }
    return TRUE;
}

static BOOL ScreenshotEnsureInjected(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return FALSE;
    if (g_scrInjected && g_scrPid == pid) return TRUE;

    g_scrInjected = FALSE;
    g_scrPid = pid;
    g_scrDisabled = FALSE;

    BOOL is32 = TargetIs32Bit(pid);
    wchar_t dll[MAX_PATH];
    GetExeSibling(is32 ? L"exclude_dll32.dll" : L"exclude_dll64.dll", dll, MAX_PATH);
    if (GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) {
        LogError(L"找不到 %ls，无法处理%ls目标", dll, is32 ? L"32 位" : L"64 位");
        return FALSE;
    }

    LogInfo(L"注入 %ls 到 PID %lu（%ls）", dll, pid, is32 ? L"32 位" : L"64 位");
    BOOL ok = is32 ? InjectViaHelper(pid, dll) : InjectDirect(pid, dll);
    if (!ok) {
        LogError(L"DLL 注入失败：目标程序可能受保护或权限较高");
        return FALSE;
    }

    if (!WaitDllReady(pid, 3000)) {
        LogError(L"DLL 已加载但未就绪（目标程序可能阻止了初始化）");
        return FALSE;
    }

    g_scrInjected = TRUE;
    return TRUE;
}

static BOOL ScreenshotSetDisabled(HWND hwnd, BOOL disable) {
    if (!ScreenshotEnsureInjected(hwnd)) return FALSE;

    if (g_scrDisabled == disable) {
        LogInfo(L"截图限制已经是目标状态，无需切换");
        return TRUE;
    }

    wchar_t name[64];
    swprintf(name, 64, L"Local\\ExcludeDll_%ls_%lu",
             disable ? L"Disable" : L"Enable", g_scrPid);

    HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    if (!h) {
        LogError(L"无法通知 DLL（事件不存在），尝试重新注入");
        g_scrInjected = FALSE;
        if (!ScreenshotEnsureInjected(hwnd)) return FALSE;
        h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        if (!h) {
            LogError(L"仍然无法通知 DLL，错误码 %lu", GetLastError());
            return FALSE;
        }
    }
    SetEvent(h);
    CloseHandle(h);

    Sleep(200);

    DllStatus st;
    if (!ReadDllStatus(g_scrPid, &st)) {
        LogError(L"读取 DLL 状态失败，无法确认是否生效");
        g_scrDisabled = disable;
        return FALSE;
    }

    LogInfo(L"%ls截图：成功 %lu 个窗口，系统不支持降级 %lu 个，失败 %lu 个",
            disable ? L"禁用" : L"恢复", st.success, st.unsupported, st.failed);

    if (disable) {
        if (st.success == 0 && st.unsupported == 0) {
            LogError(L"没有任何窗口成功设置截图限制（系统版本过低或权限不足），本次限制未生效");
            g_scrDisabled = FALSE;
            return FALSE;
        }
        if (st.unsupported > 0) {
            LogInfo(L"有 %lu 个窗口只能使用旧系统的 WDA_MONITOR 限制", st.unsupported);
        }
    }

    g_scrDisabled = disable;
    if (disable && RoamingIsOpen()) {
        LogInfo(L"提示：漫游期间原窗口保持可被抓取（查看窗仍排除截图）");
    }
    /* 漫游查看窗与着色层都属于本进程，跟随同一个开关 */
    RoamingSetCaptureExcluded(disable);
    CamouflageSetCaptureExcluded(disable);
    return TRUE;
}

/* 漫游期间让 DLL 临时放开原窗口的截图限制，否则漫游抓不到画面。
   查看窗由本进程自己排除截图，所以用户看到的内容仍受保护。 */
static void ScreenshotSetRoamMode(BOOL on) {
    if (!g_scrInjected || g_scrPid == 0) return;

    wchar_t name[64];
    swprintf(name, 64, L"Local\\ExcludeDll_Roam_%lu", g_scrPid);
    HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    if (!h) return;
    if (on) SetEvent(h);
    else    ResetEvent(h);
    CloseHandle(h);

    Sleep(200);  /* 等 DLL 切换完再开始/停止抓图 */

    if (on) LogInfo(L"漫游期间临时放开原窗口截图限制（漫游查看窗仍排除截图）");
    else    LogInfo(L"漫游结束，原窗口恢复截图限制");
}

/* ============================================================
 * 模块调度
 * ============================================================ */
/* 迷彩作用的窗口：漫游打开期间是查看窗（原窗口已藏到屏幕外），否则是原窗口 */
static HWND CamoTargetWindow(void) {
    HWND v = RoamingView();
    return v ? v : g_target;
}

static void ApplyModulesToTarget(HWND target) {
    g_target = target;

    wchar_t title[MAX_TITLE] = {0};
    GetWindowTextW(target, title, MAX_TITLE);
    DWORD pid = 0;
    GetWindowThreadProcessId(target, &pid);
    LogInfo(L"目标窗口：%ls（PID %lu）", title, pid);

    if (g_cfg.module_screenshot) {
        if (!ScreenshotSetDisabled(target, TRUE)) LogError(L"截图限制启用失败");
    } else {
        LogInfo(L"截图限制：配置中已关闭");
    }

    /* 先开漫游：原窗口被藏到屏幕外，之后的迷彩作用在查看窗上 */
    if (g_cfg.module_roaming) {
        if (RoamingOpen(target, &g_cfg, g_hidden)) ScreenshotSetRoamMode(TRUE);
        else LogError(L"窗口漫游开启失败");
    } else {
        LogInfo(L"窗口漫游：配置中已关闭");
    }

    if (g_cfg.module_camouflage) {
        HWND ct = CamoTargetWindow();
        if (!ct || !CamouflageEnable(ct, &g_cfg, g_hidden)) LogError(L"光学迷彩启用失败");
    } else {
        LogInfo(L"光学迷彩：配置中已关闭");
    }
}

static void ReleaseModules(void) {
    ScreenshotSetRoamMode(FALSE);
    CamouflageDisable();
    RoamingClose();

    if (g_target && IsWindow(g_target) && g_scrInjected &&
        g_cfg.module_screenshot && g_scrDisabled) {
        ScreenshotSetDisabled(g_target, FALSE);
    }
    g_target = NULL;
}

/* ============================================================
 * 快捷键
 * ============================================================ */
static void RegisterHotkeys(void) {
    struct {
        int id;
        HotkeyDef* hk;
        const wchar_t* name;
        BOOL registered;
    } list[] = {
        { HK_SCREEN,      &g_cfg.hk_screenshot, L"截图限制开关", FALSE },
        { HK_CAMO,        &g_cfg.hk_camouflage, L"光学迷彩开关", FALSE },
        { HK_ROAM,        &g_cfg.hk_roaming,    L"窗口漫游开关", FALSE },
        { HK_REPICK,      &g_cfg.hk_repick,     L"重新抓取目标", FALSE },
        { HK_ROAM_UP,     &g_cfg.hk_roam_up,    L"漫游上移",     FALSE },
        { HK_ROAM_DOWN,   &g_cfg.hk_roam_down,  L"漫游下移",     FALSE },
        { HK_ROAM_LEFT,   &g_cfg.hk_roam_left,  L"漫游左移",     FALSE },
        { HK_ROAM_RIGHT,  &g_cfg.hk_roam_right, L"漫游右移",     FALSE },
    };
    int count = (int)(sizeof(list) / sizeof(list[0]));

    for (int i = 0; i < count; i++) {
        if (!list[i].hk->valid) {
            LogInfo(L"快捷键未设置或无效，跳过：%ls", list[i].name);
            continue;
        }

        BOOL dup = FALSE;
        for (int j = 0; j < i; j++) {
            if (list[j].registered && list[j].hk->valid &&
                list[j].hk->mods == list[i].hk->mods &&
                list[j].hk->vk == list[i].hk->vk) {
                LogError(L"快捷键冲突：%ls 与 %ls 都配置为 %ls，已跳过 %ls",
                         list[j].name, list[i].name, list[i].hk->raw, list[i].name);
                dup = TRUE;
                break;
            }
        }
        if (dup) continue;

        if (!RegisterHotKey(g_hidden, list[i].id,
                            list[i].hk->mods | MOD_NOREPEAT, list[i].hk->vk)) {
            LogError(L"注册快捷键失败：%ls（%ls），错误码 %lu，可能已被其它程序占用",
                     list[i].name, list[i].hk->raw, GetLastError());
            continue;
        }

        list[i].registered = TRUE;
        LogInfo(L"快捷键已注册：%ls = %ls", list[i].name, list[i].hk->raw);
    }
}

static void OnHotkey(int id) {
    switch (id) {
    case HK_SCREEN:
        if (!g_target || !IsWindow(g_target)) {
            LogError(L"截图限制：没有目标窗口");
            return;
        }
        ScreenshotSetDisabled(g_target, !g_scrDisabled);
        break;

    case HK_CAMO:
        if (CamouflageIsActive()) {
            CamouflageDisable();
        } else {
            HWND ct = CamoTargetWindow();
            if (!ct || !IsWindow(ct)) {
                LogError(L"光学迷彩：没有目标窗口");
            } else {
                CamouflageEnable(ct, &g_cfg, g_hidden);
            }
        }
        break;

    case HK_ROAM: {
        /* 切换漫游时，迷彩跟着换到新的可见窗口上 */
        BOOL camo = CamouflageIsActive();
        if (camo) CamouflageDisable();

        if (RoamingIsOpen()) {
            ScreenshotSetRoamMode(FALSE);
            RoamingClose();
            LogInfo(L"窗口漫游已关闭，原窗口已恢复");
        } else if (!g_target || !IsWindow(g_target)) {
            LogError(L"窗口漫游：没有目标窗口");
        } else if (RoamingOpen(g_target, &g_cfg, g_hidden)) {
            ScreenshotSetRoamMode(TRUE);
        }

        if (camo) {
            HWND ct = CamoTargetWindow();
            if (ct) CamouflageEnable(ct, &g_cfg, g_hidden);
        }
        break;
    }

    case HK_REPICK: {
        HWND fg = GetForegroundWindow();
        if (IsBlockedTarget(fg)) {
            LogError(L"重新抓取失败：当前前台窗口不能作为目标（本程序/系统/白名单）");
            return;
        }
        LogInfo(L"重新抓取目标窗口");
        ReleaseModules();
        ApplyModulesToTarget(fg);
        break;
    }

    case HK_ROAM_UP:    RoamingPan(0, -g_cfg.roam_step); break;
    case HK_ROAM_DOWN:  RoamingPan(0,  g_cfg.roam_step); break;
    case HK_ROAM_LEFT:  RoamingPan(-g_cfg.roam_step, 0); break;
    case HK_ROAM_RIGHT: RoamingPan( g_cfg.roam_step, 0); break;

    default:
        break;
    }
}

/* ============================================================
 * 隐藏消息窗口 / 消息循环
 * ============================================================ */
static LRESULT CALLBACK HiddenProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_HOTKEY:
        OnHotkey((int)wParam);
        return 0;

    case WM_ROAM_VIEW_CLOSED:
        /* 用户点查看窗 X 关闭时，也必须让原窗口退出漫游抓图模式 */
        ScreenshotSetRoamMode(FALSE);
        LogInfo(L"漫游查看窗已关闭，窗口漫游已退出");
        return 0;

    case WM_CAMO_TARGET_GONE:
        CamouflageDisable();
        /* 如果只是漫游查看窗被关掉（原窗口还在），迷彩回到原窗口 */
        if (!RoamingIsOpen() && g_target && IsWindow(g_target) && g_cfg.module_camouflage) {
            LogInfo(L"漫游查看窗已关闭，光学迷彩回到原窗口");
            CamouflageEnable(g_target, &g_cfg, g_hidden);
        } else {
            LogInfo(L"迷彩目标窗口已关闭，自动关闭光学迷彩");
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hWnd);
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static BOOL EnsureHiddenWindow(void) {
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HiddenProc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = HIDDEN_CLASS;

    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        LogError(L"注册隐藏窗口类失败，错误码 %lu", GetLastError());
        return FALSE;
    }

    g_hidden = CreateWindowExW(0, HIDDEN_CLASS, L"", 0, 0, 0, 0, 0,
                               HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    if (!g_hidden) {
        LogError(L"创建隐藏窗口失败，错误码 %lu", GetLastError());
        return FALSE;
    }
    return TRUE;
}

static void RunMessageLoop(void) {
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static BOOL WINAPI ConsoleCtrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT ||
        type == CTRL_CLOSE_EVENT || type == CTRL_SHUTDOWN_EVENT) {
        if (g_hidden) PostMessageW(g_hidden, WM_CLOSE, 0, 0);
        else PostQuitMessage(0);
        Sleep(500);
        return TRUE;
    }
    return FALSE;
}

/* ============================================================
 * 默认模式：倒计时后处理当前前台窗口
 * ============================================================ */
static HWND CountdownAndPick(void) {
    int n = g_cfg.countdown;
    ConsolePrintf(L"\n请在这 %d 秒内切换到要处理的窗口...\n", n);
    for (int i = n; i > 0; i--) {
        ConsolePrintf(L"\r倒计时 %d 秒 ...", i);
        Sleep(1000);
    }
    ConsolePrintf(L"\r倒计时结束。            \n");

    HWND fg = GetForegroundWindow();
    if (!IsBlockedTarget(fg)) return fg;

    ConsolePrintf(L"当前前台是本程序/系统窗口，等待切换到目标窗口（最多 10 秒）...\n");
    for (int i = 0; i < 20; i++) {
        Sleep(500);
        fg = GetForegroundWindow();
        if (!IsBlockedTarget(fg)) return fg;
    }
    return NULL;
}

/* ============================================================
 * 旧交互模式：--list
 * ============================================================ */
static int GetWindowState(DWORD pid) {
    wchar_t name[64];
    swprintf(name, 64, L"Local\\ExcludeDll_State_%lu", pid);
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, name);
    if (!h) return 0;
    DWORD r = WaitForSingleObject(h, 0);
    CloseHandle(h);
    return (r == WAIT_OBJECT_0) ? 1 : 2;
}

static BOOL CALLBACK EnumProc(HWND hWnd, LPARAM lParam) {
    (void)lParam;

    DWORD pid = 0;
    GetWindowThreadProcessId(hWnd, &pid);
    if (pid == GetCurrentProcessId()) return TRUE;
    if (!IsWindowVisible(hWnd)) return TRUE;
    if (GetWindow(hWnd, GW_OWNER) != NULL) return TRUE;

    LONG exStyle = GetWindowLongW(hWnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return TRUE;

    wchar_t cls[256] = {0};
    GetClassNameW(hWnd, cls, 256);
    static const wchar_t* badCls[] = {
        L"ApplicationFrameWindow", L"Windows.UI.Core.CoreWindow",
        L"Microsoft.UI.Content.DesktopChildSiteBridge",
        L"Windows.UI.Input.InputSite.WindowClass", L"Progman", L"WorkerW",
        L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"XamlExplorerHostIslandWindow"
    };
    for (size_t i = 0; i < sizeof(badCls) / sizeof(badCls[0]); i++) {
        if (_wcsicmp(cls, badCls[i]) == 0) return TRUE;
    }

    int len = GetWindowTextLengthW(hWnd);
    if (len == 0 || len >= MAX_TITLE) return TRUE;

    RECT rc;
    if (!GetWindowRect(hWnd, &rc)) return TRUE;
    if (rc.right - rc.left <= 0 || rc.bottom - rc.top <= 0) return TRUE;

    wchar_t exe[MAX_NAME_LEN];
    if (ConfigGetExeName(pid, exe, MAX_NAME_LEN) &&
        ConfigProcessIsWhitelisted(&g_cfg, exe)) {
        return TRUE;
    }

    if (g_count >= MAX_WINDOWS) return FALSE;

    g_windows[g_count].hwnd = hWnd;
    GetWindowTextW(hWnd, g_windows[g_count].title, MAX_TITLE);
    g_windows[g_count].pid = pid;
    g_count++;
    return TRUE;
}

static void ShowList(void) {
    g_count = 0;
    EnumWindows(EnumProc, 0);

    ConsolePrintf(L"\n=== 窗口列表（共 %d 个）===\n\n", g_count);
    if (g_count == 0) ConsolePrintf(L"  (无)\n");

    for (int i = 0; i < g_count; i++) {
        int st = GetWindowState(g_windows[i].pid);
        const wchar_t* tag = (st == 0) ? L"[未处理]"
                            : (st == 1) ? L"[已禁用]"
                            : L"[已恢复]";
        ConsolePrintf(L"[%2d] PID=%-6lu  %-45ls  %ls\n",
                      i + 1, g_windows[i].pid, g_windows[i].title, tag);
    }
}

static void RunLegacyList(void) {
    char line[128];

    while (1) {
        ShowList();
        ConsolePrintf(L"\n输入编号选择窗口 / q 退出\n> ");

        if (!fgets(line, sizeof(line), stdin)) break;
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == 0) continue;
        if (line[0] == 'q' || line[0] == 'Q') break;

        int choice = atoi(line);
        if (choice <= 0 || choice > g_count) {
            ConsolePrintf(L"无效编号，请重新输入。\n");
            continue;
        }

        WinInfo* win = &g_windows[choice - 1];
        ConsolePrintf(L"\n目标窗口: [%d] %ls (PID=%lu)\n",
                      choice, win->title, win->pid);
        ConsolePrintf(L"  [1] 禁用截图\n");
        ConsolePrintf(L"  [2] 恢复截图\n");
        ConsolePrintf(L"  [0] 返回\n请选择: ");

        if (!fgets(line, sizeof(line), stdin)) break;
        int op = atoi(line);
        if (op == 0) continue;
        if (op != 1 && op != 2) {
            ConsolePrintf(L"无效选择。\n");
            continue;
        }

        BOOL wantDisable = (op == 1);
        int st = GetWindowState(win->pid);
        if (st == 0 && !wantDisable) {
            ConsolePrintf(L"该窗口当前未被处理，无需恢复。\n");
            continue;
        }
        if ((st == 1 && wantDisable) || (st == 2 && !wantDisable)) {
            ConsolePrintf(L"当前已是该状态，无需切换。\n");
            continue;
        }

        if (ScreenshotSetDisabled(win->hwnd, wantDisable)) {
            ConsolePrintf(L"[成功] 已%ls截图（详情见 run.log）。\n",
                          wantDisable ? L"禁用" : L"恢复");
        } else {
            ConsolePrintf(L"[失败] 操作未成功，请查看 run.log 里的原因。\n");
        }
    }
}

/* ============================================================
 * 帮助
 * ============================================================ */
static void PrintHotkeyTable(void) {
    ConsolePrintf(L"\n快捷键（可在 config.ini 的 [hotkeys] 中修改）：\n");
    ConsolePrintf(L"  截图限制开关 : %ls\n", g_cfg.hk_screenshot.valid ? g_cfg.hk_screenshot.raw : L"(未设置)");
    ConsolePrintf(L"  光学迷彩开关 : %ls\n", g_cfg.hk_camouflage.valid ? g_cfg.hk_camouflage.raw : L"(未设置)");
    ConsolePrintf(L"  窗口漫游开关 : %ls\n", g_cfg.hk_roaming.valid ? g_cfg.hk_roaming.raw : L"(未设置)");
    ConsolePrintf(L"  重新抓取目标 : %ls\n", g_cfg.hk_repick.valid ? g_cfg.hk_repick.raw : L"(未设置)");
    ConsolePrintf(L"  漫游平移     : %ls / %ls / %ls / %ls\n",
                  g_cfg.hk_roam_up.valid ? g_cfg.hk_roam_up.raw : L"-",
                  g_cfg.hk_roam_down.valid ? g_cfg.hk_roam_down.raw : L"-",
                  g_cfg.hk_roam_left.valid ? g_cfg.hk_roam_left.raw : L"-",
                  g_cfg.hk_roam_right.valid ? g_cfg.hk_roam_right.raw : L"-");
}

static void PrintHelp(void) {
    ConsolePrintf(L"\n截图限制 / 光学迷彩 / 窗口漫游\n");
    ConsolePrintf(L"----------------------------------------\n");
    ConsolePrintf(L"  cmd_tool.exe           默认：倒计时后处理当前前台窗口\n");
    ConsolePrintf(L"  cmd_tool.exe --list    旧的交互式窗口列表\n");
    ConsolePrintf(L"  cmd_tool.exe --help    显示本帮助\n\n");
    ConsolePrintf(L"配置文件：exe 同目录 config.ini（中文注释 + 快捷键对照表）\n");
    ConsolePrintf(L"日志文件：exe 同目录 run.log\n");
    PrintHotkeyTable();
    ConsolePrintf(L"\n三个功能默认全开，可在 config.ini 的 [modules] 中分别关闭。\n");
    ConsolePrintf(L"请以管理员身份运行，否则无法处理高权限程序。\n\n");
}

/* ============================================================
 * main
 * ============================================================ */
typedef BOOL (WINAPI* PFN_SetProcessDPIAware)(void);

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
        PFN_SetProcessDPIAware pDpi =
            (PFN_SetProcessDPIAware)GetProcAddress(hUser32, "SetProcessDPIAware");
        if (pDpi) pDpi();
    }

    if (!LogInit()) {
        ConsolePrintf(L"[警告] 无法创建 run.log，日志将只输出到控制台。\n");
    }

    wchar_t cfgPath[MAX_PATH];
    GetExeSibling(L"config.ini", cfgPath, MAX_PATH);
    ConfigSetDefaults(&g_cfg);
    if (ConfigLoad(cfgPath, &g_cfg)) {
        LogInfo(L"已加载配置：%ls", cfgPath);
    }
    if (g_cfg.log_enable == 0) LogClose();

    BOOL legacy = FALSE;
    BOOL help = FALSE;
    for (int i = 1; i < argc; i++) {
        if (_stricmp(argv[i], "--list") == 0) legacy = TRUE;
        else if (_stricmp(argv[i], "--help") == 0 || _stricmp(argv[i], "-h") == 0) help = TRUE;
    }

    if (help) {
        PrintHelp();
        LogClose();
        return 0;
    }

    LogInfo(L"==== 启动 ====");

    if (legacy) {
        RunLegacyList();
        LogInfo(L"==== 退出（列表模式）====");
        LogClose();
        if (g_cfg.pause_exit) { ConsolePrintf(L"按回车键退出..."); getchar(); }
        return 0;
    }

    ConsolePrintf(L"\n截图限制 / 光学迷彩 / 窗口漫游\n");
    ConsolePrintf(L"配置：%ls\n", cfgPath);
    PrintHotkeyTable();
    ConsolePrintf(L"\n提示：运行时按 Ctrl+C 退出并恢复原窗口状态。\n");

    if (!EnsureHiddenWindow()) {
        LogError(L"初始化失败，程序退出");
        LogClose();
        if (g_cfg.pause_exit) { ConsolePrintf(L"按回车键退出..."); getchar(); }
        return 1;
    }

    RegisterHotkeys();
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    HWND target = CountdownAndPick();
    if (!target) {
        LogError(L"未获取到目标窗口，程序退出");
    } else {
        ApplyModulesToTarget(target);
        ConsolePrintf(L"\n运行中。快捷键见上方，Ctrl+C 退出。\n");
        RunMessageLoop();
    }

    ReleaseModules();
    LogInfo(L"==== 退出 ====");
    LogClose();

    if (g_cfg.pause_exit) {
        ConsolePrintf(L"按回车键退出...");
        getchar();
    }
    return 0;
}
