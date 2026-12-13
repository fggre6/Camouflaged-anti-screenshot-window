// camouflage.c — 模块2 光学迷彩
// 做法：给原窗口加 WS_EX_LAYERED + 全局透明度，让画面与背后的内容按比例混合；
//       再从窗口四周外圈采样背景平均色，叠一个点击穿透的着色层，
//       使整体颜色和对比度向背景靠拢，同时保留原有内容和动态。
#define WINVER 0x0601
#define _WIN32_WINNT 0x0601
#include "camouflage.h"
#include "util.h"

#define OVERLAY_CLASS L"CamoTintOverlayWnd"
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

static LRESULT CALLBACK TintProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

static HWND       g_target = NULL;
static HWND       g_overlay = NULL;
static HWND       g_notify = NULL;
static HANDLE     g_thread = NULL;
static HANDLE     g_stop = NULL;
static Config     g_cfg;
static BOOL       g_active = FALSE;
static LONG_PTR   g_prevExStyle = 0;
static BOOL       g_addedLayered = FALSE;
static COLORREF   g_tint = RGB(128, 128, 128);

static BOOL EnsureOverlayClass(void) {
    static BOOL done = FALSE;
    if (done) return TRUE;

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TintProc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = OVERLAY_CLASS;
    wc.hCursor = NULL;
    if (!RegisterClassExW(&wc)) {
        DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS) return FALSE;
    }
    done = TRUE;
    return TRUE;
}

static LRESULT CALLBACK TintProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    (void)lParam;
    if (msg == WM_ERASEBKGND || msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = (msg == WM_PAINT) ? BeginPaint(hWnd, &ps) : (HDC)wParam;
        RECT rc;
        GetClientRect(hWnd, &rc);
        HBRUSH br = CreateSolidBrush(g_tint);
        FillRect(dc, &rc, br);
        DeleteObject(br);
        if (msg == WM_PAINT) EndPaint(hWnd, &ps);
        return 1;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

/* 采样窗口四周外圈的平均颜色作为背景色 */
static COLORREF SampleBackground(HWND target) {
    RECT rc;
    if (!GetWindowRect(target, &rc)) return RGB(128, 128, 128);

    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    int gap = g_cfg.sample_gap;

    HDC dc = GetDC(NULL);
    if (!dc) return RGB(128, 128, 128);

    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    long sr = 0, sg = 0, sb = 0;
    int n = 0;

    for (int i = 0; i < 7; i++) {
        int fx = rc.left + w * i / 6;
        int fy = rc.top + h * i / 6;
        int xs[4] = { rc.left - gap, rc.right + gap, fx, fx };
        int ys[4] = { fy, fy, rc.top - gap, rc.bottom + gap };

        for (int k = 0; k < 4; k++) {
            if (xs[k] < 0 || ys[k] < 0 || xs[k] >= sw || ys[k] >= sh) continue;
            COLORREF c = GetPixel(dc, xs[k], ys[k]);
            if (c == CLR_INVALID) continue;
            sr += GetRValue(c);
            sg += GetGValue(c);
            sb += GetBValue(c);
            n++;
        }
    }
    ReleaseDC(NULL, dc);

    if (n == 0) {
        LogInfo(L"取色失败（窗口四周没有可用像素，可能已铺满屏幕），使用灰色");
        return RGB(128, 128, 128);
    }
    return RGB((int)(sr / n), (int)(sg / n), (int)(sb / n));
}

static void UpdateTint(void) {
    if (!g_target || !IsWindow(g_target)) return;
    g_tint = SampleBackground(g_target);
    if (g_overlay) InvalidateRect(g_overlay, NULL, TRUE);
}

static DWORD WINAPI CamoThread(LPVOID param) {
    (void)param;
    ULONGLONG lastSample = 0;

    for (;;) {
        DWORD waitMs = (DWORD)(g_cfg.camo_refresh_ms < 50 ? 50 : g_cfg.camo_refresh_ms);
        if (WaitForSingleObject(g_stop, waitMs) != WAIT_TIMEOUT) break;

        if (!IsWindow(g_target)) {
            if (g_notify) PostMessageW(g_notify, WM_CAMO_TARGET_GONE, 0, 0);
            break;
        }

        if (!IsWindowVisible(g_target) || IsIconic(g_target)) {
            if (g_overlay) ShowWindow(g_overlay, SW_HIDE);
            continue;
        }

        ULONGLONG now = GetTickCount64();
        if (g_cfg.tint_enable && now - lastSample > 2000) {
            UpdateTint();
            lastSample = now;
        }

        if (g_overlay) {
            RECT rc;
            if (GetWindowRect(g_target, &rc)) {
                SetWindowPos(g_overlay, g_target,
                             rc.left, rc.top,
                             rc.right - rc.left, rc.bottom - rc.top,
                             SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    }
    return 0;
}

static BOOL CreateOverlay(void) {
    if (!EnsureOverlayClass()) {
        LogError(L"注册着色层窗口类失败，错误码 %lu", GetLastError());
        return FALSE;
    }

    RECT rc;
    if (!GetWindowRect(g_target, &rc)) return FALSE;

    g_overlay = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        OVERLAY_CLASS, L"", WS_POPUP,
        rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
        NULL, NULL, GetModuleHandleW(NULL), NULL);

    if (!g_overlay) {
        LogError(L"创建着色层失败，错误码 %lu", GetLastError());
        return FALSE;
    }

    SetLayeredWindowAttributes(g_overlay, 0, (BYTE)g_cfg.tint_alpha, LWA_ALPHA);
    /* 着色层也是画面的一部分，截图限制开启时同样排除 */
    if (g_cfg.module_screenshot) {
        SetWindowDisplayAffinity(g_overlay, WDA_EXCLUDEFROMCAPTURE);
    }
    ShowWindow(g_overlay, SW_SHOWNOACTIVATE);
    return TRUE;
}

void CamouflageSetCaptureExcluded(BOOL exclude) {
    if (g_overlay && IsWindow(g_overlay)) {
        SetWindowDisplayAffinity(g_overlay, exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    }
}

BOOL CamouflageEnable(HWND target, const Config* cfg, HWND notify) {
    if (!target || !IsWindow(target)) {
        LogError(L"光学迷彩：目标窗口无效");
        return FALSE;
    }
    if (g_active) CamouflageDisable();

    g_cfg = *cfg;
    g_target = target;
    g_notify = notify;
    g_overlay = NULL;
    g_addedLayered = FALSE;

    LONG_PTR ex = GetWindowLongPtrW(target, GWL_EXSTYLE);
    g_prevExStyle = ex;

    if (ex & WS_EX_LAYERED) {
        /* 目标自己用了分层窗口，改它的 alpha 可能破坏原有透明/色键，跳过 */
        LogInfo(L"光学迷彩：目标窗口已是分层窗口，跳过整体透明度，只使用着色层");
    } else {
        SetLastError(0);
        LONG_PTR prev = SetWindowLongPtrW(target, GWL_EXSTYLE, ex | WS_EX_LAYERED);
        if (prev == 0 && GetLastError() != 0) {
            LogError(L"光学迷彩：设置 WS_EX_LAYERED 失败，错误码 %lu（请以管理员身份运行）", GetLastError());
        } else if (!SetLayeredWindowAttributes(target, 0, (BYTE)g_cfg.base_alpha, LWA_ALPHA)) {
            LogError(L"光学迷彩：设置透明度失败，错误码 %lu", GetLastError());
            SetWindowLongPtrW(target, GWL_EXSTYLE, g_prevExStyle);
        } else {
            g_addedLayered = TRUE;
        }
    }

    g_tint = SampleBackground(target);

    if (g_cfg.tint_enable && g_cfg.tint_alpha > 0) {
        CreateOverlay();
    }

    g_active = TRUE;

    /* 透明度和着色层都没生效，说明没有任何视觉效果，按失败处理 */
    if (!g_addedLayered && !g_overlay) {
        LogError(L"光学迷彩失败：整体透明度与着色层都未能生效（目标窗口可能受保护）");
        CamouflageDisable();
        return FALSE;
    }

    g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_stop) {
        LogError(L"光学迷彩：创建控制事件失败");
        CamouflageDisable();
        return FALSE;
    }

    g_thread = CreateThread(NULL, 0, CamoThread, NULL, 0, NULL);
    if (!g_thread) {
        LogError(L"光学迷彩：创建刷新线程失败");
        CamouflageDisable();
        return FALSE;
    }

    LogInfo(L"光学迷彩已启用：整体透明度=%d，着色层=%d，背景色=RGB(%d,%d,%d)",
            g_addedLayered ? g_cfg.base_alpha : 0,
            (g_overlay ? g_cfg.tint_alpha : 0),
            GetRValue(g_tint), GetGValue(g_tint), GetBValue(g_tint));
    return TRUE;
}

void CamouflageDisable(void) {
    if (!g_active) return;

    if (g_stop) SetEvent(g_stop);
    if (g_thread) {
        WaitForSingleObject(g_thread, 3000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    if (g_stop) {
        CloseHandle(g_stop);
        g_stop = NULL;
    }
    if (g_overlay) {
        DestroyWindow(g_overlay);
        g_overlay = NULL;
    }
    if (g_addedLayered && g_target && IsWindow(g_target)) {
        SetWindowLongPtrW(g_target, GWL_EXSTYLE, g_prevExStyle);
    }

    g_active = FALSE;
    g_target = NULL;
    g_notify = NULL;
    g_addedLayered = FALSE;
    LogInfo(L"光学迷彩已关闭");
}

BOOL CamouflageIsActive(void) {
    return g_active;
}

HWND CamouflageTarget(void) {
    return g_target;
}
