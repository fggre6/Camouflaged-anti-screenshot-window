// roam.c — 模块3 窗口漫游
// 查看窗口只显示原窗口的一块区域，可任意改大小；方向快捷键平移显示区域。
// 交互：鼠标点击/拖动/滚轮和键盘输入都会按坐标转发给原窗口。
#define WINVER 0x0601
#define _WIN32_WINNT 0x0601
#include "roam.h"
#include "util.h"

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

#define ROAM_CLASS L"RoamViewerWnd"
#define ROAM_TIMER 1
#define FOCUS_GUARD_MS 1000
/* 原窗口隐藏位置：屏幕外但保持可见，DWM 继续合成，PrintWindow 不会黑屏 */
#define OFFSCREEN_X (-32000)
#define OFFSCREEN_Y (-32000)

static Config   g_cfg;
static HWND     g_target = NULL;
static HWND     g_view = NULL;
static HWND     g_notify = NULL;
static BOOL     g_notifyClose = FALSE;
static DWORD    g_focusGuardUntil = 0;
static int      g_panX = 0;
static int      g_panY = 0;
static RECT     g_origRect = {0, 0, 0, 0};
static BOOL     g_offscreen = FALSE;
/* 原窗口被最小化过：还原后 DWM 表面可能丢失，改用窗口自绘方式抓图 */
static BOOL     g_selfDraw = FALSE;
static int      g_blankStreak = 0;

static HDC      g_memDC = NULL;
static HBITMAP  g_bmp = NULL;
static HBITMAP  g_oldBmp = NULL;
static void*    g_bits = NULL;
static int      g_bw = 0;
static int      g_bh = 0;

static int LoWord(LPARAM v) { return (int)(short)LOWORD(v); }
static int HiWord(LPARAM v) { return (int)(short)HIWORD(v); }

/* 把原窗口移到屏幕外：屏幕上不可见，但仍处于可见状态，画面可以正常抓取 */
static void MoveTargetOffscreen(void) {
    if (!g_target || !IsWindow(g_target)) return;
    SetWindowPos(g_target, NULL, OFFSCREEN_X, OFFSCREEN_Y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    g_offscreen = TRUE;
}

static void RestoreTargetPlacement(void) {
    if (!g_offscreen) return;
    if (g_target && IsWindow(g_target)) {
        if (IsIconic(g_target)) ShowWindow(g_target, SW_RESTORE);
        SetWindowPos(g_target, NULL, g_origRect.left, g_origRect.top, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    g_offscreen = FALSE;
}

static void ReleaseDib(void) {
    if (g_memDC && g_oldBmp) SelectObject(g_memDC, g_oldBmp);
    if (g_bmp) { DeleteObject(g_bmp); g_bmp = NULL; }
    g_oldBmp = NULL;
    if (g_memDC) { DeleteDC(g_memDC); g_memDC = NULL; }
    g_bits = NULL;
    g_bw = g_bh = 0;
}

static BOOL EnsureDib(int w, int h) {
    if (g_memDC && w == g_bw && h == g_bh) return TRUE;
    ReleaseDib();

    HDC screen = GetDC(NULL);
    if (!screen) return FALSE;

    g_memDC = CreateCompatibleDC(screen);
    if (!g_memDC) { ReleaseDC(NULL, screen); return FALSE; }

    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;      /* 负数 = 自上而下 */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = NULL;
    g_bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, screen);
    g_bits = bits;

    if (!g_bmp) {
        DeleteDC(g_memDC);
        g_memDC = NULL;
        return FALSE;
    }

    g_oldBmp = (HBITMAP)SelectObject(g_memDC, g_bmp);
    g_bw = w;
    g_bh = h;
    return TRUE;
}

/* 抽样判断抓到的画面是否全黑（黑屏多半是抓图方式失效，而不是内容真黑） */
static BOOL LooksBlank(void) {
    if (!g_bits || g_bw <= 0 || g_bh <= 0) return FALSE;
    const DWORD* px = (const DWORD*)g_bits;
    for (int iy = 1; iy <= 3; iy++) {
        for (int ix = 1; ix <= 3; ix++) {
            int x = g_bw * ix / 4;
            int y = g_bh * iy / 4;
            if (px[y * g_bw + x] & 0x00FFFFFF) return FALSE;
        }
    }
    return TRUE;
}

static void CaptureTarget(void) {
    if (!g_target || !IsWindow(g_target)) return;

    /* 只抓客户区：不碰标题栏，避免 PrintWindow 触发非客户区自绘导致闪烁 */
    RECT rc;
    if (!GetClientRect(g_target, &rc)) return;
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;
    if (!EnsureDib(w, h)) return;

    UINT flags = PW_CLIENTONLY | (g_selfDraw ? 0 : PW_RENDERFULLCONTENT);
    if (PrintWindow(g_target, g_memDC, flags) && !LooksBlank()) {
        g_blankStreak = 0;
        return;
    }

    /* 连续几帧都抓不到内容才换方式，避免反复重绘目标窗口 */
    if (++g_blankStreak < 5) return;
    g_blankStreak = 0;

    UINT alt = PW_CLIENTONLY | (g_selfDraw ? PW_RENDERFULLCONTENT : 0);
    if (PrintWindow(g_target, g_memDC, alt) && !LooksBlank()) {
        g_selfDraw = !g_selfDraw;
        return;
    }

    /* 最后手段：原窗口留在屏幕上时，直接抓客户区对应的屏幕区域。
       此时若原窗口被别的窗口（含查看窗）遮住，抓到的就是遮挡物。 */
    if (!g_offscreen) {
        POINT pt = { 0, 0 };
        ClientToScreen(g_target, &pt);
        HDC screen = GetDC(NULL);
        if (screen) {
            BitBlt(g_memDC, 0, 0, w, h, screen, pt.x, pt.y, SRCCOPY);
            ReleaseDC(NULL, screen);
        }
    }
}

static void ClampPan(void) {
    if (!g_view || !IsWindow(g_view) || !g_target || !IsWindow(g_target)) return;

    RECT rc;
    RECT cr;
    if (!GetClientRect(g_target, &rc)) return;
    GetClientRect(g_view, &cr);

    int maxX = (rc.right - rc.left) - cr.right;
    int maxY = (rc.bottom - rc.top) - cr.bottom;
    if (maxX < 0) maxX = 0;
    if (maxY < 0) maxY = 0;

    if (g_panX < 0) g_panX = 0;
    if (g_panX > maxX) g_panX = maxX;
    if (g_panY < 0) g_panY = 0;
    if (g_panY > maxY) g_panY = maxY;
}

static WPARAM MouseKeys(void) {
    WPARAM k = 0;
    if (GetKeyState(VK_LBUTTON) & 0x8000) k |= MK_LBUTTON;
    if (GetKeyState(VK_RBUTTON) & 0x8000) k |= MK_RBUTTON;
    if (GetKeyState(VK_MBUTTON) & 0x8000) k |= MK_MBUTTON;
    if (GetKeyState(VK_SHIFT) & 0x8000) k |= MK_SHIFT;
    if (GetKeyState(VK_CONTROL) & 0x8000) k |= MK_CONTROL;
    return k;
}

/* 某些程序收到转发的点击后会自行 SetForegroundWindow，把原窗口顶到查看窗前面。
   只在转发输入后的短时间内纠正，避免影响用户之后正常切换窗口。 */
static void KeepViewForInput(void) {
    if (!g_view || !IsWindow(g_view) || !g_target || !IsWindow(g_target)) return;
    if ((LONG)(GetTickCount() - g_focusGuardUntil) >= 0) return;

    SetWindowPos(g_view, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (GetForegroundWindow() == g_target) SetForegroundWindow(g_view);
}

/* 把查看窗口坐标换算成原窗口对应窗口/子窗口坐标后转发消息 */
static void ForwardMouse(int vx, int vy, UINT msg, WPARAM wParam) {
    if (!g_target || !IsWindow(g_target)) return;

    /* 查看窗显示的就是原窗口客户区，坐标只需加上平移量 */
    POINT pt;
    pt.x = g_panX + vx;
    pt.y = g_panY + vy;

    HWND hwnd = g_target;
    for (int i = 0; i < 16; i++) {
        HWND child = ChildWindowFromPointEx(hwnd, pt,
                          CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
        if (!child || child == hwnd) break;
        MapWindowPoints(hwnd, child, &pt, 1);
        hwnd = child;
    }

    if (msg == WM_MOUSEWHEEL) {
        POINT sp = pt;
        ClientToScreen(hwnd, &sp);   /* 滚轮消息要求屏幕坐标 */
        PostMessageW(hwnd, msg, wParam, MAKELPARAM((short)sp.x, (short)sp.y));
    } else {
        PostMessageW(hwnd, msg, wParam, MAKELPARAM((short)pt.x, (short)pt.y));
    }

    if (msg != WM_MOUSEMOVE) {
        g_focusGuardUntil = GetTickCount() + FOCUS_GUARD_MS;
        KeepViewForInput();
    }
}

static void ForwardKey(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (!g_target || !IsWindow(g_target)) return;

    DWORD tid = GetWindowThreadProcessId(g_target, NULL);
    HWND focus = g_target;

    GUITHREADINFO gi;
    ZeroMemory(&gi, sizeof(gi));
    gi.cbSize = sizeof(gi);
    if (GetGUIThreadInfo(tid, &gi) && gi.hwndFocus) focus = gi.hwndFocus;

    PostMessageW(focus, msg, wParam, lParam);
    g_focusGuardUntil = GetTickCount() + FOCUS_GUARD_MS;
    KeepViewForInput();
}

static LRESULT CALLBACK RoamProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_TIMER:
        if (wParam == ROAM_TIMER) {
            if (!g_target || !IsWindow(g_target)) {
                LogInfo(L"原窗口已关闭，窗口漫游自动退出");
                RoamingClose();
                return 0;
            }
            /* 最小化会让抓图变黑，自动还原；只有开了隐藏才需要放回屏幕外并改用自绘 */
            if (IsIconic(g_target)) {
                ShowWindow(g_target, SW_RESTORE);
                if (g_offscreen) {
                    MoveTargetOffscreen();
                    g_selfDraw = TRUE;
                }
            }
            KeepViewForInput();
            CaptureTarget();
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        }
        break;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hWnd, &ps);
        RECT cr;
        GetClientRect(hWnd, &cr);
        if (g_memDC) {
            BitBlt(dc, 0, 0, cr.right, cr.bottom, g_memDC, g_panX, g_panY, SRCCOPY);
        } else {
            FillRect(dc, &cr, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
        EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_SIZE:
        ClampPan();
        InvalidateRect(hWnd, NULL, FALSE);
        return 0;

    case WM_ERASEBKGND:
        return 1;   /* 画面由 WM_PAINT 覆盖，避免闪烁 */

    case WM_LBUTTONDOWN:
        /* 原窗口已被藏到屏幕外，不能把它切到前台；键盘输入由 ForwardKey 转发 */
        ForwardMouse(LoWord(lParam), HiWord(lParam), msg, MouseKeys() | MK_LBUTTON);
        return 0;

    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDBLCLK:
        ForwardMouse(LoWord(lParam), HiWord(lParam), msg, MouseKeys());
        return 0;

    case WM_MOUSEMOVE:
        ForwardMouse(LoWord(lParam), HiWord(lParam), msg, MouseKeys());
        return 0;

    case WM_MOUSEWHEEL: {
        POINT pt;
        pt.x = LoWord(lParam);
        pt.y = HiWord(lParam);
        ScreenToClient(hWnd, &pt);
        ForwardMouse(pt.x, pt.y, msg, wParam);
        return 0;
    }

    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        ForwardKey(msg, wParam, lParam);
        return 0;

    case WM_CLOSE:
        DestroyWindow(hWnd);
        return 0;

    case WM_DESTROY: {
        KillTimer(hWnd, ROAM_TIMER);
        g_view = NULL;
        /* 用户直接关查看窗时，也要把原窗口放回原来的位置 */
        RestoreTargetPlacement();
        if (g_notifyClose && g_notify) {
            PostMessageW(g_notify, WM_ROAM_VIEW_CLOSED, 0, 0);
        }
        g_notify = NULL;
        g_notifyClose = FALSE;
        return 0;
    }
    }

    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static BOOL EnsureClass(void) {
    static BOOL done = FALSE;
    if (done) return TRUE;

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = RoamProc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)); /* IDC_ARROW */
    wc.hbrBackground = NULL;
    wc.lpszClassName = ROAM_CLASS;

    if (!RegisterClassExW(&wc)) {
        if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return FALSE;
    }
    done = TRUE;
    return TRUE;
}

BOOL RoamingOpen(HWND target, const Config* cfg, HWND notify) {
    if (!target || !IsWindow(target)) {
        LogError(L"窗口漫游：目标窗口无效");
        return FALSE;
    }
    if (RoamingIsOpen()) RoamingClose();
    if (!EnsureClass()) {
        LogError(L"窗口漫游：注册窗口类失败，错误码 %lu", GetLastError());
        return FALSE;
    }

    g_cfg = *cfg;
    g_target = target;
    g_panX = 0;
    g_panY = 0;
    g_offscreen = FALSE;
    g_selfDraw = FALSE;
    g_blankStreak = 0;
    g_focusGuardUntil = 0;

    /* 原窗口若处于最小化，先还原才能拿到正确位置并正常抓图 */
    if (IsIconic(target)) {
        ShowWindow(target, SW_RESTORE);
        g_selfDraw = TRUE;
    }
    GetWindowRect(target, &g_origRect);

    RECT adj;
    adj.left = 0;
    adj.top = 0;
    adj.right = cfg->roam_w;
    adj.bottom = cfg->roam_h;
    AdjustWindowRectEx(&adj, WS_OVERLAPPEDWINDOW, FALSE, 0);
    int w = adj.right - adj.left;
    int h = adj.bottom - adj.top;

    g_view = CreateWindowExW(0, ROAM_CLASS,
                             L"窗口漫游（可拖动边缘改大小）",
                             WS_OVERLAPPEDWINDOW,
                             CW_USEDEFAULT, CW_USEDEFAULT, w, h,
                             NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!g_view) {
        LogError(L"窗口漫游：创建查看窗口失败，错误码 %lu", GetLastError());
        g_target = NULL;
        return FALSE;
    }

    g_notify = notify;
    g_notifyClose = TRUE;
    ShowWindow(g_view, SW_SHOWNOACTIVATE);
    SetTimer(g_view, ROAM_TIMER, (UINT)cfg->roam_refresh_ms, NULL);

    /* 查看窗也是可见画面的一部分，截图限制要一起生效 */
    if (cfg->module_screenshot) RoamingSetCaptureExcluded(TRUE);

    /* 隐藏原窗口：移到屏幕外但保持可见。部分程序（GPU 渲染）移出屏幕后会停止绘制，
       所以默认不隐藏，由配置文件 hide_original 决定。 */
    if (cfg->roam_hide_original) MoveTargetOffscreen();

    CaptureTarget();
    ClampPan();
    InvalidateRect(g_view, NULL, TRUE);

    RECT tr;
    GetClientRect(target, &tr);
    LogInfo(L"窗口漫游已打开：查看 %dx%d，原窗口客户区 %dx%d（%ls）",
            cfg->roam_w, cfg->roam_h,
            tr.right - tr.left, tr.bottom - tr.top,
            cfg->roam_hide_original ? L"原窗口已移到屏幕外" : L"原窗口保持原位");
    return TRUE;
}

void RoamingClose(void) {
    /* 程序主动关闭时已由主程序恢复状态，不再排队发送手动关闭通知 */
    g_notifyClose = FALSE;
    if (g_view && IsWindow(g_view)) {
        KillTimer(g_view, ROAM_TIMER);
        DestroyWindow(g_view);
    }
    g_view = NULL;
    g_notify = NULL;
    g_focusGuardUntil = 0;
    RestoreTargetPlacement();
    g_target = NULL;
    ReleaseDib();
}

void RoamingSetCaptureExcluded(BOOL exclude) {
    if (!g_view || !IsWindow(g_view)) return;
    if (SetWindowDisplayAffinity(g_view, exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE)) {
        LogInfo(L"漫游查看窗截图限制：%ls", exclude ? L"已排除" : L"已恢复");
    } else {
        LogError(L"漫游查看窗设置截图限制失败，错误码 %lu", GetLastError());
    }
}

BOOL RoamingIsOpen(void) {
    return (g_view && IsWindow(g_view)) ? TRUE : FALSE;
}

void RoamingPan(int dx, int dy) {
    if (!RoamingIsOpen()) return;
    g_panX += dx;
    g_panY += dy;
    ClampPan();
    InvalidateRect(g_view, NULL, FALSE);
}

HWND RoamingTarget(void) {
    return g_target;
}

HWND RoamingView(void) {
    return RoamingIsOpen() ? g_view : NULL;
}
