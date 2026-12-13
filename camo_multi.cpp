// camo_multi.cpp — 多窗口光学迷彩
// 每个迷彩会话：给目标窗口加 WS_EX_LAYERED 全局透明 + 一个点击穿透的着色层采样背景色。
// 单一工作线程遍历所有会话更新着色层位置和颜色。与 camouflage.c 逻辑一致，但支持多窗口。
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <vector>
#include "camo_multi.h"

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
#define OVERLAY_CLASS L"CamoMultiTintWnd"

static LRESULT CALLBACK TintProc(HWND, UINT, WPARAM, LPARAM);

struct CamoSession {
    HWND target;
    HWND overlay;
    Config cfg;
    LONG_PTR prevExStyle;
    BOOL addedLayered;
    COLORREF tint;
    BOOL captureExcluded;
};
static std::vector<CamoSession> g_sessions;
static HANDLE g_stop = NULL;
static HANDLE g_thread = NULL;
static BOOL g_classRegistered = FALSE;

static BOOL EnsureClass() {
    if (g_classRegistered) return TRUE;
    WNDCLASSEXW wc; ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TintProc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = OVERLAY_CLASS;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return FALSE;
    g_classRegistered = TRUE;
    return TRUE;
}

static LRESULT CALLBACK TintProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    (void)lParam;
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(hWnd, &ps);
        RECT rc; GetClientRect(hWnd, &rc);
        CamoSession* s = NULL;
        for (size_t i = 0; i < g_sessions.size(); ++i)
            if (g_sessions[i].overlay == hWnd) { s = &g_sessions[i]; break; }
        COLORREF c = s ? s->tint : RGB(128, 128, 128);
        HBRUSH br = CreateSolidBrush(c); FillRect(dc, &rc, br); DeleteObject(br);
        EndPaint(hWnd, &ps);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static COLORREF SampleBackground(HWND target, int gap) {
    RECT rc;
    if (!GetWindowRect(target, &rc)) return RGB(128, 128, 128);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    HDC dc = GetDC(NULL);
    if (!dc) return RGB(128, 128, 128);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    long sr = 0, sg = 0, sb = 0; int n = 0;
    for (int i = 0; i < 7; i++) {
        int fx = rc.left + w * i / 6, fy = rc.top + h * i / 6;
        int xs[4] = { rc.left - gap, rc.right + gap, fx, fx };
        int ys[4] = { fy, fy, rc.top - gap, rc.bottom + gap };
        for (int k = 0; k < 4; k++) {
            if (xs[k] < 0 || ys[k] < 0 || xs[k] >= sw || ys[k] >= sh) continue;
            COLORREF c = GetPixel(dc, xs[k], ys[k]);
            if (c == CLR_INVALID) continue;
            sr += GetRValue(c); sg += GetGValue(c); sb += GetBValue(c); n++;
        }
    }
    ReleaseDC(NULL, dc);
    if (!n) return RGB(128, 128, 128);
    return RGB((int)(sr / n), (int)(sg / n), (int)(sb / n));
}

static DWORD WINAPI Worker(LPVOID) {
    ULONGLONG lastSample = 0;
    for (;;) {
        if (g_stop && WaitForSingleObject(g_stop, 100) != WAIT_TIMEOUT) break;
        if (!g_stop) Sleep(100);
        ULONGLONG now = GetTickCount64();
        for (size_t i = 0; i < g_sessions.size(); ++i) {
            CamoSession& s = g_sessions[i];
            if (!IsWindow(s.target)) continue;
            if (!IsWindowVisible(s.target) || IsIconic(s.target)) {
                if (s.overlay) ShowWindow(s.overlay, SW_HIDE);
                continue;
            }
            int ms = s.cfg.camo_refresh_ms < 50 ? 50 : s.cfg.camo_refresh_ms;
            if (s.cfg.tint_enable && now - lastSample > (ULONGLONG)ms) {
                COLORREF t = SampleBackground(s.target, s.cfg.sample_gap);
                if (t != s.tint) { s.tint = t; if (s.overlay) InvalidateRect(s.overlay, NULL, TRUE); }
                lastSample = now;
            }
            if (s.overlay) {
                RECT rc;
                if (GetWindowRect(s.target, &rc))
                    SetWindowPos(s.overlay, s.target, rc.left, rc.top,
                                 rc.right - rc.left, rc.bottom - rc.top,
                                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    }
    return 0;
}

static void EnsureThread() {
    if (g_thread) return;
    g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_thread = CreateThread(NULL, 0, Worker, NULL, 0, NULL);
}

BOOL CamoMultiEnable(HWND target, const Config* cfg) {
    if (!target || !IsWindow(target) || !cfg) return FALSE;
    for (size_t i = 0; i < g_sessions.size(); ++i) {
        if (g_sessions[i].target == target) { g_sessions[i].cfg = *cfg; return TRUE; }
    }
    if (!EnsureClass()) return FALSE;

    CamoSession s; ZeroMemory(&s, sizeof(s));
    s.target = target; s.cfg = *cfg;
    LONG_PTR ex = GetWindowLongPtrW(target, GWL_EXSTYLE);
    s.prevExStyle = ex;
    if (!(ex & WS_EX_LAYERED)) {
        SetLastError(0);
        SetWindowLongPtrW(target, GWL_EXSTYLE, ex | WS_EX_LAYERED);
        if (SetLayeredWindowAttributes(target, 0, (BYTE)cfg->base_alpha, LWA_ALPHA))
            s.addedLayered = TRUE;
        else
            SetWindowLongPtrW(target, GWL_EXSTYLE, ex);
    }
    s.tint = SampleBackground(target, cfg->sample_gap);

    if (cfg->tint_enable && cfg->tint_alpha > 0) {
        RECT rc; GetWindowRect(target, &rc);
        s.overlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            OVERLAY_CLASS, L"", WS_POPUP, rc.left, rc.top,
            rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, GetModuleHandleW(NULL), NULL);
        if (s.overlay) {
            SetLayeredWindowAttributes(s.overlay, 0, (BYTE)cfg->tint_alpha, LWA_ALPHA);
            ShowWindow(s.overlay, SW_SHOWNOACTIVATE);
        }
    }
    if (!s.addedLayered && !s.overlay) return FALSE;   // 无任何视觉效果
    g_sessions.push_back(s);
    EnsureThread();
    return TRUE;
}

void CamoMultiDisable(HWND target) {
    for (size_t i = 0; i < g_sessions.size(); ++i) {
        if (g_sessions[i].target != target) continue;
        CamoSession& s = g_sessions[i];
        if (s.overlay) DestroyWindow(s.overlay);
        if (s.addedLayered && IsWindow(target)) SetWindowLongPtrW(target, GWL_EXSTYLE, s.prevExStyle);
        g_sessions.erase(g_sessions.begin() + i);
        return;
    }
}

BOOL CamoMultiIsActive(HWND target) {
    for (size_t i = 0; i < g_sessions.size(); ++i)
        if (g_sessions[i].target == target) return TRUE;
    return FALSE;
}

void CamoMultiSetCaptureExcluded(BOOL exclude) {
    for (size_t i = 0; i < g_sessions.size(); ++i) {
        if (g_sessions[i].overlay && IsWindow(g_sessions[i].overlay))
            SetWindowDisplayAffinity(g_sessions[i].overlay, exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    }
}

void CamoMultiShutdown(void) {
    for (size_t i = 0; i < g_sessions.size(); ++i) {
        CamoSession& s = g_sessions[i];
        if (s.overlay) DestroyWindow(s.overlay);
        if (s.addedLayered && IsWindow(s.target))
            SetWindowLongPtrW(s.target, GWL_EXSTYLE, s.prevExStyle);
    }
    g_sessions.clear();
    if (g_stop) SetEvent(g_stop);
    if (g_thread) { WaitForSingleObject(g_thread, 1500); CloseHandle(g_thread); g_thread = NULL; }
    if (g_stop) { CloseHandle(g_stop); g_stop = NULL; }
}
