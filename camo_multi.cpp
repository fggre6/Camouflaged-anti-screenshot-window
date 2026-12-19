// camo_multi.cpp — 多窗口光学迷彩
// 每个迷彩会话：给目标窗口加 WS_EX_LAYERED 全局透明 + 一个点击穿透的着色层采样背景色。
// 单一工作线程遍历所有会话更新着色层位置和颜色。与 camouflage.c 逻辑一致，但支持多窗口。
//
// 线程安全：g_sessions 由 UI 线程（命令处理）和工作线程并发访问，用 SRWLOCK 保护；
// 并且绝不在持锁期间调用 SetWindowPos/DestroyWindow 等会向 UI 线程同步发消息的 API，避免死锁。
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <vector>
#include "camo_multi.h"

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
#define OVERLAY_CLASS L"CamoMultiTintWnd"
#define PARK_X (-32000)

static LRESULT CALLBACK TintProc(HWND, UINT, WPARAM, LPARAM);

struct CamoSession {
    HWND target;
    HWND overlay;
    Config cfg;
    LONG_PTR prevExStyle;
    BOOL addedLayered;
    COLORREF tint;
    BOOL captureExcluded;
    ULONGLONG lastSample;
};
static std::vector<CamoSession> g_sessions;
static SRWLOCK g_lock = SRWLOCK_INIT;
static HANDLE g_stop = NULL;
static HANDLE g_thread = NULL;
static BOOL g_classRegistered = FALSE;

struct CamoLock {
    CamoLock()  { AcquireSRWLockExclusive(&g_lock); }
    ~CamoLock() { ReleaseSRWLockExclusive(&g_lock); }
};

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
        COLORREF c = RGB(128, 128, 128);
        {
            CamoLock lk;
            for (size_t i = 0; i < g_sessions.size(); ++i)
                if (g_sessions[i].overlay == hWnd) { c = g_sessions[i].tint; break; }
        }
        HBRUSH br = CreateSolidBrush(c); FillRect(dc, &rc, br); DeleteObject(br);
        EndPaint(hWnd, &ps);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

/* 采样窗口四周外圈的平均颜色作为背景色。
   注意排除两类像素点：
   - 工作区以外（任务栏）：Windows 11 深色任务栏接近纯黑，最大化窗口只能采到它会让迷彩变黑；
   - 带防截图限制（WDA != NONE）的窗口：抓屏接口读这类窗口会得到黑色/空白，
     多个受保护窗口相邻或重叠时会把采样色拉成黑色。
   剩余点不足时返回中性灰而不是黑色。 */
static COLORREF SampleBackground(HWND target, int gap) {
    RECT rc;
    if (!GetWindowRect(target, &rc)) return RGB(128, 128, 128);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    RECT work;
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        work.left = 0; work.top = 0; work.right = sw; work.bottom = sh;
    }
    if (gap < 4) gap = 4;
    HDC dc = GetDC(NULL);
    if (!dc) return RGB(128, 128, 128);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    long sr = 0, sg = 0, sb = 0; int n = 0;
    for (int i = 0; i < 7; i++) {
        int fx = rc.left + w * i / 6, fy = rc.top + h * i / 6;
        int xs[4] = { rc.left - gap, rc.right + gap, fx, fx };
        int ys[4] = { fy, fy, rc.top - gap, rc.bottom + gap };
        for (int k = 0; k < 4; k++) {
            if (xs[k] < work.left || ys[k] < work.top || xs[k] >= work.right || ys[k] >= work.bottom) continue;
            POINT pt; pt.x = xs[k]; pt.y = ys[k];
            HWND hit = WindowFromPoint(pt);
            if (hit) {
                HWND root = GetAncestor(hit, GA_ROOT);
                if (!root) root = hit;
                DWORD aff = 0;
                if (GetWindowDisplayAffinity(root, &aff) && aff != 0) continue;   // 防截图窗口采样不可靠
            }
            COLORREF c = GetPixel(dc, xs[k], ys[k]);
            if (c == CLR_INVALID) continue;
            sr += GetRValue(c); sg += GetGValue(c); sb += GetBValue(c); n++;
        }
    }
    ReleaseDC(NULL, dc);
    if (!n) return RGB(128, 128, 128);
    return RGB((int)(sr / n), (int)(sg / n), (int)(sb / n));
}

struct CamoWork {
    HWND target;
    HWND overlay;
    Config cfg;
    COLORREF tint;
    ULONGLONG lastSample;
};

static std::vector<CamoWork> SnapshotSessions() {
    std::vector<CamoWork> v;
    CamoLock lk;
    v.reserve(g_sessions.size());
    for (size_t i = 0; i < g_sessions.size(); ++i) {
        CamoWork c;
        c.target = g_sessions[i].target;
        c.overlay = g_sessions[i].overlay;
        c.cfg = g_sessions[i].cfg;
        c.tint = g_sessions[i].tint;
        c.lastSample = g_sessions[i].lastSample;
        v.push_back(c);
    }
    return v;
}

static void WriteBackTint(HWND overlay, COLORREF tint, ULONGLONG lastSample) {
    CamoLock lk;
    for (size_t i = 0; i < g_sessions.size(); ++i)
        if (g_sessions[i].overlay == overlay) {
            g_sessions[i].tint = tint;
            g_sessions[i].lastSample = lastSample;
            break;
        }
}

static DWORD WINAPI Worker(LPVOID) {
    for (;;) {
        if (g_stop && WaitForSingleObject(g_stop, 100) != WAIT_TIMEOUT) break;
        if (!g_stop) Sleep(100);
        std::vector<CamoWork> v = SnapshotSessions();
        ULONGLONG now = GetTickCount64();
        for (size_t i = 0; i < v.size(); ++i) {
            HWND target = v[i].target;
            HWND overlay = v[i].overlay;
            if (!IsWindow(target)) continue;

            if (!IsWindowVisible(target) || IsIconic(target)) {
                // 目标不可见/最小化：把着色层挪到屏幕外“停靠”，不用 ShowWindow(SW_HIDE)。
                // 反复 hide/show 会触发 Windows 对 WDA 窗口的已知缺陷：截图里从透明变成黑块。
                if (overlay && IsWindow(overlay)) {
                    RECT orc;
                    if (GetWindowRect(overlay, &orc) && orc.left != PARK_X)
                        SetWindowPos(overlay, NULL, PARK_X, PARK_X, 0, 0,
                                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                }
                continue;
            }

            if (v[i].cfg.tint_enable && v[i].cfg.tint_alpha > 0) {
                int ms = v[i].cfg.camo_refresh_ms < 50 ? 50 : v[i].cfg.camo_refresh_ms;
                if (now - v[i].lastSample > (ULONGLONG)ms) {
                    COLORREF t = SampleBackground(target, v[i].cfg.sample_gap);
                    if (overlay) {
                        WriteBackTint(overlay, t, now);
                        if (t != v[i].tint && IsWindow(overlay))
                            InvalidateRect(overlay, NULL, TRUE);
                    }
                }
            }

            if (overlay && IsWindow(overlay)) {
                RECT rc;
                if (GetWindowRect(target, &rc))
                    SetWindowPos(overlay, target, rc.left, rc.top,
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
    {
        CamoLock lk;
        for (size_t i = 0; i < g_sessions.size(); ++i) {
            if (g_sessions[i].target == target) { g_sessions[i].cfg = *cfg; return TRUE; }
        }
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
        }
    }
    if (!s.addedLayered && !s.overlay) return FALSE;   // 无任何视觉效果

    // 着色层的捕获排除跟随目标窗口当前的防截图状态（由注入 DLL 设置），
    // 不再跟 GUI 的 webview_protect 绑定，否则各窗口开关状态会不一致。
    DWORD aff = 0;
    if (s.overlay && GetWindowDisplayAffinity(target, &aff) && aff != 0) {
        if (SetWindowDisplayAffinity(s.overlay, WDA_EXCLUDEFROMCAPTURE))
            s.captureExcluded = TRUE;
    }

    {
        CamoLock lk;
        g_sessions.push_back(s);
    }
    if (s.overlay) ShowWindow(s.overlay, SW_SHOWNOACTIVATE);   // 入列表后再显示，首帧即可取到 tint
    EnsureThread();
    return TRUE;
}

void CamoMultiDisable(HWND target) {
    CamoSession s; ZeroMemory(&s, sizeof(s));
    bool found = false;
    {
        CamoLock lk;
        for (size_t i = 0; i < g_sessions.size(); ++i) {
            if (g_sessions[i].target != target) continue;
            s = g_sessions[i];
            g_sessions.erase(g_sessions.begin() + i);
            found = true;
            break;
        }
    }
    if (!found) return;
    if (s.overlay) DestroyWindow(s.overlay);
    if (s.addedLayered && IsWindow(target))
        SetWindowLongPtrW(target, GWL_EXSTYLE, s.prevExStyle);
}

BOOL CamoMultiIsActive(HWND target) {
    CamoLock lk;
    for (size_t i = 0; i < g_sessions.size(); ++i)
        if (g_sessions[i].target == target) return TRUE;
    return FALSE;
}

void CamoMultiSetWindowCaptureExcluded(HWND target, BOOL exclude) {
    HWND overlay = NULL;
    {
        CamoLock lk;
        for (size_t i = 0; i < g_sessions.size(); ++i)
            if (g_sessions[i].target == target) {
                overlay = g_sessions[i].overlay;
                g_sessions[i].captureExcluded = exclude;
                break;
            }
    }
    if (overlay && IsWindow(overlay))
        SetWindowDisplayAffinity(overlay, exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
}

void CamoMultiShutdown(void) {
    std::vector<CamoSession> all;
    {
        CamoLock lk;
        all = g_sessions;
        g_sessions.clear();
    }
    for (size_t i = 0; i < all.size(); ++i) {
        CamoSession& s = all[i];
        if (s.overlay) DestroyWindow(s.overlay);
        if (s.addedLayered && IsWindow(s.target))
            SetWindowLongPtrW(s.target, GWL_EXSTYLE, s.prevExStyle);
    }
    if (g_stop) SetEvent(g_stop);
    if (g_thread) { WaitForSingleObject(g_thread, 1500); CloseHandle(g_thread); g_thread = NULL; }
    if (g_stop) { CloseHandle(g_stop); g_stop = NULL; }
}
