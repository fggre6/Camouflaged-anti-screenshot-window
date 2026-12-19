// session.cpp — 多进程会话注册表 / 进程扫描 / 注入 / 前端命令分发
// 说明：注入逻辑与 cmd_tool.c 中的同名函数各自独立（GUI 版最终取代控制台版），
//       共享的只有 exclude_dll.c 约定的命名事件与共享内存协议。
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>
#include <wchar.h>
#include <stdio.h>
#include <string>
#include <vector>
#include "session.h"
#include "gui.h"
#include "util.h"
#include "camo_multi.h"

/* ============ 与 exclude_dll.c 一致的协议 ============ */
#define DLL_STATUS_MAGIC 0x4553444CUL
typedef struct {
    DWORD magic, success, failed, unsupported, lastError, disabled, tick;
} DllStatus;

static Config* g_cfg = NULL;
static HANDLE g_scanStop = NULL;
static HANDLE g_scanThread = NULL;

/* ============ 小工具 ============ */
static bool TargetIs32Bit(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    BOOL wow = FALSE;
    if (!IsWow64Process(h, &wow)) wow = FALSE;
    CloseHandle(h);
    return wow ? true : false;
}

static std::wstring JsonEscape(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size() + 8);
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        switch (c) {
        case L'"':  o += L"\\\""; break;
        case L'\\': o += L"\\\\"; break;
        case L'\n': o += L"\\n"; break;
        case L'\r': o += L"\\r"; break;
        case L'\t': o += L"\\t"; break;
        default:
            if ((unsigned)c < 0x20) { wchar_t b[8]; swprintf(b, 8, L"\\u%04x", (unsigned)c); o += b; }
            else o += c;
        }
    }
    return o;
}

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0);
    if (n <= 0) return L"";
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

/* ============ 注入核心（PID 维度） ============ */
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

static BOOL InjectDirect(DWORD pid, const wchar_t* dllPath) {
    HANDLE hProc = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_CREATE_THREAD,
                               FALSE, pid);
    if (!hProc) {
        LogError(L"无法打开进程 PID=%lu，错误码 %lu（请用管理员权限运行）", pid, GetLastError());
        return FALSE;
    }
    size_t pathSize = (wcslen(dllPath) + 1) * sizeof(WCHAR);
    LPVOID pRemote = VirtualAllocEx(hProc, NULL, pathSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!pRemote) { CloseHandle(hProc); return FALSE; }
    if (!WriteProcessMemory(hProc, pRemote, dllPath, pathSize, NULL)) {
        VirtualFreeEx(hProc, pRemote, 0, MEM_RELEASE); CloseHandle(hProc); return FALSE;
    }
    HMODULE k = GetModuleHandleW(L"kernel32.dll");
    FARPROC pLoad = GetProcAddress(k, "LoadLibraryW");
    if (!pLoad) { VirtualFreeEx(hProc, pRemote, 0, MEM_RELEASE); CloseHandle(hProc); return FALSE; }
    HANDLE hThread = CreateRemoteThread(hProc, NULL, 0, (LPTHREAD_START_ROUTINE)pLoad,
                                        pRemote, 0, NULL);
    if (!hThread) { VirtualFreeEx(hProc, pRemote, 0, MEM_RELEASE); CloseHandle(hProc); return FALSE; }
    WaitForSingleObject(hThread, 8000);
    DWORD code = 0; GetExitCodeThread(hThread, &code);
    CloseHandle(hThread);
    VirtualFreeEx(hProc, pRemote, 0, MEM_RELEASE);
    CloseHandle(hProc);
    if (code == 0) { LogError(L"PID=%lu 的 LoadLibraryW 返回 NULL", pid); return FALSE; }
    return TRUE;
}

static BOOL InjectViaHelper(DWORD pid, const wchar_t* dllPath) {
    wchar_t helper[MAX_PATH];
    GetExeSibling(L"msedgewebview.exe", helper, MAX_PATH);
    if (GetFileAttributesW(helper) == INVALID_FILE_ATTRIBUTES) {
        LogError(L"找不到 32 位注入助手 msedgewebview.exe");
        return FALSE;
    }
    wchar_t cmd[MAX_PATH * 3];
    swprintf(cmd, MAX_PATH * 3, L"\"%ls\" %lu \"%ls\"", helper, pid, dllPath);
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si)); ZeroMemory(&pi, sizeof(pi)); si.cb = sizeof(si);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, NULL, &si, &pi)) {
        LogError(L"启动 32 位注入助手失败，错误码 %lu", GetLastError());
        return FALSE;
    }
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    if (code != 0) { LogError(L"32 位注入助手失败（退出码 %lu）", code); return FALSE; }
    return TRUE;
}

static BOOL InjectEnsurePid(DWORD pid) {
    if (WaitDllReady(pid, 150)) return TRUE;   // 已注入且就绪
    BOOL is32 = TargetIs32Bit(pid);
    wchar_t dll[MAX_PATH];
    GetExeSibling(is32 ? L"exclude_dll32.dll" : L"exclude_dll64.dll", dll, MAX_PATH);
    if (GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) {
        LogError(L"找不到 %ls", dll);
        return FALSE;
    }
    LogInfo(L"注入 %ls 到 PID %lu（%ls）", dll, pid, is32 ? L"32 位" : L"64 位");
    BOOL ok = is32 ? InjectViaHelper(pid, dll) : InjectDirect(pid, dll);
    if (!ok) return FALSE;
    if (!WaitDllReady(pid, 3000)) {
        LogError(L"PID=%lu 的 DLL 已加载但未就绪", pid);
        return FALSE;
    }
    return TRUE;
}

static BOOL InjectSetScreenshot(DWORD pid, BOOL disable) {
    if (!InjectEnsurePid(pid)) return FALSE;
    wchar_t name[64];
    swprintf(name, 64, L"Local\\ExcludeDll_%ls_%lu", disable ? L"Disable" : L"Enable", pid);
    HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    if (!h) return FALSE;
    SetEvent(h);
    CloseHandle(h);
    Sleep(200);
    DllStatus st;
    if (!ReadDllStatus(pid, &st)) return FALSE;
    LogInfo(L"PID %lu %ls截图：成功 %lu / 系统降级 %lu / 失败 %lu",
            pid, disable ? L"禁用" : L"恢复", st.success, st.unsupported, st.failed);
    return TRUE;
}

/* ============ 会话注册表 ============ */
struct WinEntry { HWND hwnd; std::wstring title; BOOL minimized; BOOL visible; BOOL camo; };
struct Session {
    DWORD pid;
    std::wstring name;
    BOOL injected;
    BOOL screenshotOn;
    BOOL taskbarHidden;
    std::vector<WinEntry> windows;
};
static std::vector<Session> g_sessions;
/* UI 线程与后台扫描线程都会读写 g_sessions，必须串行化，否则 vector 并发修改会损坏内存 */
static CRITICAL_SECTION g_sessLock;
static bool g_sessLockReady = false;

struct SessLock {
    SessLock()  { if (g_sessLockReady) EnterCriticalSection(&g_sessLock); }
    ~SessLock() { if (g_sessLockReady) LeaveCriticalSection(&g_sessLock); }
};

static Session* FindSessionNoLock(DWORD pid) {
    for (size_t i = 0; i < g_sessions.size(); ++i)
        if (g_sessions[i].pid == pid) return &g_sessions[i];
    return NULL;
}
static Session* FindSession(DWORD pid) {
    for (size_t i = 0; i < g_sessions.size(); ++i)
        if (g_sessions[i].pid == pid) return &g_sessions[i];
    return NULL;
}

/* 顶层窗口回调上下文 */
struct EnumCtx {
    DWORD pid;
    bool collectAll;                 // true=收集候选进程，false=只收集指定 pid 的窗口
    std::vector<Session>* sessions;  // collectAll 时用
    std::vector<WinEntry>* windows;  // 指定 pid 时用
};

static BOOL IsSystemClass(const wchar_t* cls) {
    static const wchar_t* bad[] = {
        L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
        L"Windows.UI.Core.CoreWindow", L"ApplicationFrameWindow",
        L"Windows.UI.Input.InputSite.WindowClass",
        L"Microsoft.UI.Content.DesktopChildSiteBridge",
        L"XamlExplorerHostIslandWindow", L"MultitaskingViewFrame",
        L"ForegroundStaging", L"TaskListThumbnailWnd"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        if (_wcsicmp(cls, bad[i]) == 0) return TRUE;
    return FALSE;
}

static BOOL CALLBACK EnumWindowsProc(HWND hWnd, LPARAM lp) {
    EnumCtx* ctx = (EnumCtx*)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(hWnd, &pid);
    if (pid == 0) return TRUE;
    if (!ctx->collectAll && pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hWnd)) return TRUE;
    if (GetWindow(hWnd, GW_OWNER) != NULL) return TRUE;
    wchar_t cls[128] = {0};
    GetClassNameW(hWnd, cls, 128);
    if (IsSystemClass(cls)) return TRUE;
    int len = GetWindowTextLengthW(hWnd);
    if (len <= 0 || len >= 512) return TRUE;
    RECT rc;
    if (!GetWindowRect(hWnd, &rc) || rc.right - rc.left <= 0 || rc.bottom - rc.top <= 0) return TRUE;

    if (ctx->collectAll) {
        // 候选进程：跳过自身与白名单
        if (pid == GetCurrentProcessId()) return TRUE;
        wchar_t exe[MAX_NAME_LEN] = {0};
        if (ConfigGetExeName(pid, exe, MAX_NAME_LEN) &&
            g_cfg && ConfigProcessIsWhitelisted(g_cfg, exe)) return TRUE;
        Session* found = NULL;
        for (size_t i = 0; i < ctx->sessions->size(); ++i)
            if ((*ctx->sessions)[i].pid == pid) { found = &(*ctx->sessions)[i]; break; }
        if (!found) {
            Session s; ZeroMemory(&s, sizeof(Session));
            s.pid = pid; s.injected = FALSE; s.screenshotOn = FALSE; s.taskbarHidden = FALSE;
            if (exe[0]) s.name = exe; else s.name = L"(未知进程)";
            ctx->sessions->push_back(s);
            found = &ctx->sessions->back();
        }
        wchar_t title[512]; GetWindowTextW(hWnd, title, 512);
        WinEntry we; we.hwnd = hWnd; we.title = title;
        we.minimized = IsIconic(hWnd); we.visible = IsWindowVisible(hWnd);
        we.camo = CamoMultiIsActive(hWnd);
        found->windows.push_back(we);
    } else if (ctx->windows) {
        WinEntry we;
        we.hwnd = hWnd;
        wchar_t title[512]; GetWindowTextW(hWnd, title, 512);
        we.title = title;
        we.minimized = IsIconic(hWnd);
        we.visible = IsWindowVisible(hWnd);
        we.camo = CamoMultiIsActive(hWnd);
        ctx->windows->push_back(we);
    }
    return TRUE;
}

static std::vector<WinEntry> CollectWindows(DWORD pid) {
    std::vector<WinEntry> v;
    EnumCtx ctx; ZeroMemory(&ctx, sizeof(ctx));
    ctx.pid = pid; ctx.collectAll = false; ctx.windows = &v;
    EnumWindows(EnumWindowsProc, (LPARAM)&ctx);
    return v;
}

/* 任务栏图标隐藏：用 ITaskbarList::DeleteTab/AddTab 只移除任务栏按钮，不改窗口样式。
   以前改 WS_EX_TOOLWINDOW / 清 WS_EX_APPWINDOW 有两个副作用（已复现）：
   1) 最小化时窗口不会真正移出屏幕，而是缩成一个极小标题条卡在屏幕左下角；
   2) 系统激活时会跳过工具窗口，控制程序最小化后其他普通窗口会盖到被控窗口上面。 */
static void SetTaskbarButtonVisible(HWND hWnd, BOOL visible) {
    if (!hWnd || !IsWindow(hWnd)) return;
    ITaskbarList* tbl = NULL;
    if (FAILED(CoCreateInstance(CLSID_TaskbarList, NULL, CLSCTX_INPROC_SERVER,
                                IID_ITaskbarList, (void**)&tbl)) || !tbl) return;
    if (SUCCEEDED(tbl->HrInit())) {
        if (visible) tbl->AddTab(hWnd);
        else         tbl->DeleteTab(hWnd);
    }
    tbl->Release();
}

/* ============ JSON 输出 ============ */
static void Post(const std::wstring& json) { GuiPostJson(json.c_str()); }

void SessionPushSnapshot(void) {
    SessLock lk;   // 统一加锁，避免与后台扫描线程并发修改 g_sessions
    // 刷新各窗口的实时状态（最小化/可见），保留任务栏样式原值
    for (size_t i = 0; i < g_sessions.size(); ++i) {
        Session& s = g_sessions[i];
        for (size_t k = 0; k < s.windows.size(); ++k) {
            WinEntry& w = s.windows[k];
            if (!IsWindow(w.hwnd)) continue;
            w.minimized = IsIconic(w.hwnd);
            w.visible = IsWindowVisible(w.hwnd);
        }
    }
    std::wstring j = L"{\"event\":\"sessions\",\"sessions\":[";
    for (size_t i = 0; i < g_sessions.size(); ++i) {
        if (i) j += L",";
        Session& s = g_sessions[i];
        j += L"{\"pid\":" + std::to_wstring(s.pid);
        j += L",\"name\":\"" + JsonEscape(s.name) + L"\"";
        j += L",\"injected\":" + std::wstring(s.injected ? L"true" : L"false");
        j += L",\"screenshot\":" + std::wstring(s.screenshotOn ? L"true" : L"false");
        j += L",\"taskbarHidden\":" + std::wstring(s.taskbarHidden ? L"true" : L"false");
        j += L",\"windows\":[";
        for (size_t k = 0; k < s.windows.size(); ++k) {
            if (k) j += L",";
            WinEntry& w = s.windows[k];
            j += L"{\"hwnd\":\"" + std::to_wstring((unsigned long long)w.hwnd) + L"\"";
            j += L",\"title\":\"" + JsonEscape(w.title) + L"\"";
            j += L",\"minimized\":" + std::wstring(w.minimized ? L"true" : L"false");
            j += L",\"visible\":" + std::wstring(w.visible ? L"true" : L"false");
            j += L",\"camo\":" + std::wstring(w.camo ? L"true" : L"false") + L"}";
        }
        j += L"]}";
    }
    j += L"]}";
    Post(j);
}

/* 极简 JSON 取值：cmd 名称 */
static std::wstring GetCmd(const std::wstring& json) {
    size_t p = json.find(L"\"cmd\"");
    if (p == std::wstring::npos) return L"";
    p = json.find(L':', p);
    if (p == std::wstring::npos) return L"";
    p++;
    while (p < json.size() && (json[p] == L' ' || json[p] == L'\"')) p++;
    size_t e = p;
    while (e < json.size() && json[e] != L'\"' && json[e] != L',' && json[e] != L'}') e++;
    return json.substr(p, e - p);
}

/* 极简 JSON 取某个字符串字段的值（如 "action":"restore" / "hwnd":"123"） */
static std::wstring GetStr(const std::wstring& json, const wchar_t* key) {
    std::wstring k = std::wstring(L"\"") + key + L"\"";
    size_t p = json.find(k);
    if (p == std::wstring::npos) return L"";
    p = json.find(L':', p);
    if (p == std::wstring::npos) return L"";
    p++;
    while (p < json.size() && (json[p] == L' ' || json[p] == L'\"')) p++;
    size_t e = p;
    while (e < json.size() && json[e] != L'\"' && json[e] != L',' && json[e] != L'}') e++;
    return json.substr(p, e - p);
}

/* 取带引号的字符串字段，允许值内部含逗号（如 quick 名单）。
   "key":"value with, commas" → value with, commas */
static std::wstring GetQuoted(const std::wstring& json, const wchar_t* key) {
    std::wstring k = std::wstring(L"\"") + key + L"\"";
    size_t p = json.find(k);
    if (p == std::wstring::npos) return L"";
    p = json.find(L':', p);
    if (p == std::wstring::npos) return L"";
    p++;
    while (p < json.size() && json[p] != L'\"') p++;   // 找到起始引号
    if (p >= json.size()) return L"";
    p++;
    size_t e = json.find(L'\"', p);                     // 结束引号（名单里不含引号）
    if (e == std::wstring::npos) e = json.size();
    return json.substr(p, e - p);
}

/* 极简 JSON 取整数字段 */
static int GetInt(const std::wstring& json, const wchar_t* key, int def) {
    std::wstring k = std::wstring(L"\"") + key + L"\"";
    size_t p = json.find(k);
    if (p == std::wstring::npos) return def;
    p = json.find(L':', p);
    if (p == std::wstring::npos) return def;
    p++;
    while (p < json.size() && (json[p] < L'0' || json[p] > L'9') && json[p] != L'-') p++;
    if (p >= json.size()) return def;
    return wcstol(json.c_str() + p, NULL, 10);
}

/* 极简 JSON 取 pids 数组 */
static std::vector<DWORD> GetPids(const std::wstring& json) {
    std::vector<DWORD> v;
    size_t p = json.find(L"\"pids\"");
    if (p == std::wstring::npos) return v;
    p = json.find(L'[', p);
    if (p == std::wstring::npos) return v;
    p++;
    while (p < json.size() && json[p] != L']') {
        while (p < json.size() && (json[p] < L'0' || json[p] > L'9')) p++;
        if (p >= json.size() || json[p] == L']') break;
        unsigned long n = 0;
        while (p < json.size() && json[p] >= L'0' && json[p] <= L'9') {
            n = n * 10 + (json[p] - L'0'); p++;
        }
        if (n) v.push_back((DWORD)n);
    }
    return v;
}

static std::wstring ReadLogTail(size_t maxBytes = 16384) {
    wchar_t path[MAX_PATH];
    GetExeSibling(L"run.log", path, MAX_PATH);
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return L"（暂无日志）";
    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0) { CloseHandle(h); return L"（日志为空）"; }
    LONGLONG skip = 0;
    if (size.QuadPart > (LONGLONG)maxBytes) skip = size.QuadPart - (LONGLONG)maxBytes;
    SetFilePointer(h, (LONG)skip, NULL, FILE_BEGIN);
    DWORD len = (DWORD)(size.QuadPart - skip);
    std::string buf(len, '\0');
    DWORD read = 0;
    ReadFile(h, &buf[0], len, &read, NULL);
    CloseHandle(h);
    buf.resize(read);
    return Utf8ToWide(buf);
}

/* 当前配置的 JSON 快照（供前端填充表单） */
static std::wstring ConfigJson(void) {
    std::wstring j = L"{\"event\":\"config\",\"hide_taskbar\":";
    j += std::to_wstring(g_cfg ? g_cfg->default_hide_taskbar : 1);
    j += L",\"block_screenshot\":" + std::to_wstring(g_cfg ? g_cfg->default_block_screenshot : 1);
    j += L",\"webview_protect\":" + std::to_wstring(g_cfg ? g_cfg->webview_protect : 1);
    j += L",\"base_alpha\":" + std::to_wstring(g_cfg ? g_cfg->base_alpha : 200);
    j += L",\"tint_alpha\":" + std::to_wstring(g_cfg ? g_cfg->tint_alpha : 70);
    j += L",\"tint_enable\":" + std::to_wstring(g_cfg ? g_cfg->tint_enable : 1);
    j += L",\"refresh_ms\":" + std::to_wstring(g_cfg ? g_cfg->camo_refresh_ms : 200);
    j += L",\"hide_all_screenshot\":" + std::to_wstring(g_cfg ? g_cfg->hide_all_screenshot : 1);
    j += L",\"hide_all_camouflage\":" + std::to_wstring(g_cfg ? g_cfg->hide_all_camouflage : 1);
    j += L",\"hide_all_hotkey\":\"";
    if (g_cfg && g_cfg->hk_hide_all.valid) j += JsonEscape(g_cfg->hk_hide_all.raw);
    j += L"\",\"quick\":\"";
    if (g_cfg) {
        for (int i = 0; i < g_cfg->quick_count; ++i) {
            if (i) j += L",";
            j += JsonEscape(g_cfg->quick[i]);
        }
    }
    j += L"\"}";
    return j;
}

/* ============ 命令处理 ============ */
void SessionHandleCommand(const wchar_t* jsonText) {
    if (!jsonText) return;
    std::wstring json(jsonText);
    std::wstring cmd = GetCmd(json);

    if (cmd == L"scanProcesses") {
        std::vector<Session> candidates;
        EnumCtx ctx; ZeroMemory(&ctx, sizeof(ctx));
        ctx.collectAll = true; ctx.sessions = &candidates;
        EnumWindows(EnumWindowsProc, (LPARAM)&ctx);
        // 加锁取一份已注入 PID 快照，避免与后台扫描线程并发读写 g_sessions
        std::vector<DWORD> injected;
        {
            SessLock lk;
            for (size_t i = 0; i < g_sessions.size(); ++i) injected.push_back(g_sessions[i].pid);
        }
        std::wstring out = L"{\"event\":\"processList\",\"processes\":[";
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (i) out += L",";
            Session& s = candidates[i];
            bool isInj = false;
            for (size_t k = 0; k < injected.size(); ++k)
                if (injected[k] == s.pid) { isInj = true; break; }
            out += L"{\"pid\":" + std::to_wstring(s.pid);
            out += L",\"name\":\"" + JsonEscape(s.name) + L"\"";
            out += L",\"injected\":" + std::wstring(isInj ? L"true" : L"false");
            out += L",\"windows\":" + std::to_wstring(s.windows.size()) + L"}";
        }
        out += L"]}";
        Post(out);
        LogInfo(L"扫描到 %zu 个候选进程", candidates.size());
        return;
    }

    if (cmd == L"injectTargets") {
        std::vector<DWORD> pids = GetPids(json);
        for (size_t i = 0; i < pids.size(); ++i) {
            DWORD pid = pids[i];
            {
                SessLock lk;
                if (FindSession(pid)) continue;   // 已存在
            }
            if (!InjectEnsurePid(pid)) {
                Post(L"{\"event\":\"error\",\"message\":\"注入失败，请检查权限与目标\"}");
                continue;
            }
            Session s; ZeroMemory(&s, sizeof(Session));
            s.pid = pid; s.injected = TRUE;
            wchar_t exe[MAX_NAME_LEN] = {0};
            if (ConfigGetExeName(pid, exe, MAX_NAME_LEN)) s.name = exe;
            else s.name = L"(未知进程)";
            // 默认：防截图开、隐藏任务栏图标
            s.screenshotOn = InjectSetScreenshot(pid, TRUE);
            s.windows = CollectWindows(pid);
            s.taskbarHidden = TRUE;
            for (size_t k = 0; k < s.windows.size(); ++k)
                SetTaskbarButtonVisible(s.windows[k].hwnd, FALSE);
            {
                SessLock lk;
                g_sessions.push_back(s);
            }
            LogInfo(L"已注入并建立会话：%ls（PID %lu）", s.name.c_str(), pid);
        }
        SessionPushSnapshot();
        return;
    }

    if (cmd == L"windowAction") {
        std::wstring action = GetStr(json, L"action");
        std::wstring hwndStr = GetStr(json, L"hwnd");
        unsigned long long hv = wcstoull(hwndStr.c_str(), NULL, 10);
        HWND hWnd = (HWND)(UINT_PTR)hv;
        if (!hWnd || !IsWindow(hWnd)) {
            Post(L"{\"event\":\"error\",\"message\":\"窗口已关闭\"}");
            SessionPushSnapshot();
            return;
        }
        if (action == L"restore") {
            if (IsIconic(hWnd)) ShowWindow(hWnd, SW_RESTORE);
            // 跨线程设置前台：附加到前台线程输入队列再切换
            DWORD fgTid = GetWindowThreadProcessId(GetForegroundWindow(), NULL);
            DWORD myTid = GetCurrentThreadId();
            BOOL attached = (fgTid && fgTid != myTid) ? AttachThreadInput(myTid, fgTid, TRUE) : FALSE;
            ShowWindow(hWnd, SW_SHOW);
            BringWindowToTop(hWnd);
            SetForegroundWindow(hWnd);
            SetFocus(hWnd);
            if (attached) AttachThreadInput(myTid, fgTid, FALSE);
            LogInfo(L"还原并切换窗口 HWND=%llu", hv);
        } else if (action == L"maximize") {
            if (IsIconic(hWnd)) ShowWindow(hWnd, SW_RESTORE);
            ShowWindow(hWnd, SW_MAXIMIZE);
            LogInfo(L"最大化窗口 HWND=%llu", hv);
        } else if (action == L"minimize") {
            ShowWindow(hWnd, SW_MINIMIZE);
            LogInfo(L"最小化窗口 HWND=%llu", hv);
        } else if (action == L"hide") {
            ShowWindow(hWnd, SW_HIDE);
            LogInfo(L"隐藏窗口 HWND=%llu", hv);
        } else if (action == L"show") {
            ShowWindow(hWnd, SW_SHOW);
            LogInfo(L"显示窗口 HWND=%llu", hv);
        }
        SessionPushSnapshot();
        return;
    }

    if (cmd == L"removeTarget") {
        size_t p = json.find(L"\"pid\"");
        DWORD pid = 0;
        if (p != std::wstring::npos) {
            p = json.find(L':', p); p++;
            while (p < json.size() && (json[p] < L'0' || json[p] > L'9')) p++;
            pid = wcstoul(json.c_str() + p, NULL, 10);
        }
        {
            SessLock lk;
            for (size_t i = 0; i < g_sessions.size(); ++i) {
                if (g_sessions[i].pid != pid) continue;
                Session& s = g_sessions[i];
                for (size_t k = 0; k < s.windows.size(); ++k) {
                    CamoMultiDisable(s.windows[k].hwnd);
                    if (s.taskbarHidden)
                        SetTaskbarButtonVisible(s.windows[k].hwnd, TRUE);
                }
                if (s.screenshotOn) InjectSetScreenshot(pid, FALSE);
                g_sessions.erase(g_sessions.begin() + i);
                LogInfo(L"已移除会话 PID %lu", pid);
                break;
            }
        }
        SessionPushSnapshot();
        return;
    }

    if (cmd == L"toggleScreenshot") {
        std::wstring pidsRaw = GetStr(json, L"pid");
        DWORD pid = wcstoul(pidsRaw.c_str(), NULL, 10);
        BOOL want = FALSE;
        std::vector<HWND> wins;
        {
            SessLock lk;
            Session* s = FindSession(pid);
            if (!s || !s->injected) {
                Post(L"{\"event\":\"error\",\"message\":\"会话不存在\"}");
                return;
            }
            want = !s->screenshotOn;
            for (size_t k = 0; k < s->windows.size(); ++k) wins.push_back(s->windows[k].hwnd);
        }
        BOOL ok = InjectSetScreenshot(pid, want);
        if (ok) {
            SessLock lk;
            Session* s = FindSession(pid);
            if (s) s->screenshotOn = want;
            for (size_t k = 0; k < wins.size(); ++k)
                CamoMultiSetWindowCaptureExcluded(wins[k], want ? TRUE : FALSE);
            LogInfo(L"PID %lu 防截图切换为 %ls", pid, want ? L"开" : L"关");
        } else {
            Post(L"{\"event\":\"error\",\"message\":\"切换防截图失败\"}");
        }
        SessionPushSnapshot();
        return;
    }

    if (cmd == L"toggleCamo") {
        std::wstring hwndStr = GetStr(json, L"hwnd");
        HWND hWnd = (HWND)(UINT_PTR)wcstoull(hwndStr.c_str(), NULL, 10);
        if (!hWnd || !IsWindow(hWnd)) {
            Post(L"{\"event\":\"error\",\"message\":\"窗口已关闭\"}");
            return;
        }
        if (CamoMultiIsActive(hWnd)) {
            CamoMultiDisable(hWnd);
            LogInfo(L"关闭迷彩 HWND=%llu", (unsigned long long)hWnd);
        } else {
            if (g_cfg && CamoMultiEnable(hWnd, g_cfg))
                LogInfo(L"开启迷彩 HWND=%llu", (unsigned long long)hWnd);
            else
                Post(L"{\"event\":\"error\",\"message\":\"迷彩未能生效（窗口可能受保护）\"}");
        }
        SessionPushSnapshot();
        return;
    }

    if (cmd == L"getConfig") {
        Post(ConfigJson());
        return;
    }

    if (cmd == L"saveConfig") {
        if (!g_cfg) { Post(L"{\"event\":\"error\",\"message\":\"配置未初始化\"}"); return; }
        // 从前端表单字段更新内存配置
        g_cfg->default_hide_taskbar     = GetInt(json, L"hide_taskbar", g_cfg->default_hide_taskbar);
        g_cfg->default_block_screenshot = GetInt(json, L"block_screenshot", g_cfg->default_block_screenshot);
        g_cfg->webview_protect          = GetInt(json, L"webview_protect", g_cfg->webview_protect);
        g_cfg->base_alpha   = GetInt(json, L"base_alpha", g_cfg->base_alpha);
        g_cfg->tint_alpha   = GetInt(json, L"tint_alpha", g_cfg->tint_alpha);
        g_cfg->tint_enable  = GetInt(json, L"tint_enable", g_cfg->tint_enable);
        g_cfg->camo_refresh_ms = GetInt(json, L"refresh_ms", g_cfg->camo_refresh_ms);
        g_cfg->hide_all_screenshot = GetInt(json, L"hide_all_screenshot", g_cfg->hide_all_screenshot);
        g_cfg->hide_all_camouflage = GetInt(json, L"hide_all_camouflage", g_cfg->hide_all_camouflage);

        // quick：只有消息里确实带了这个字段才更新。
        // 若前端消息缺少 quick（异常/旧版前端/输入法组合态等），绝不能把名单清空。
        if (json.find(L"\"quick\"") != std::wstring::npos) {
            std::wstring quick = GetQuoted(json, L"quick");
            ConfigSetQuickList(g_cfg, quick.c_str());
        }

        // 一键隐藏快捷键：留空=注销；格式错误保持原值并提示
        if (json.find(L"\"hide_all_hotkey\"") != std::wstring::npos) {
            std::wstring hkRaw = GetQuoted(json, L"hide_all_hotkey");
            if (hkRaw.empty()) {
                ZeroMemory(&g_cfg->hk_hide_all, sizeof(g_cfg->hk_hide_all));
            } else {
                HotkeyDef parsed;
                if (ConfigParseHotkey(hkRaw.c_str(), &parsed)) {
                    g_cfg->hk_hide_all = parsed;
                } else {
                    Post(L"{\"event\":\"error\",\"message\":\"一键隐藏快捷键格式无效（示例：CTRL+ALT+H）\"}");
                }
            }
        }

        wchar_t cfgPath[MAX_PATH];
        GetExeSibling(L"config.ini", cfgPath, MAX_PATH);
        BOOL saved = ConfigSave(cfgPath, g_cfg);
        if (!saved) { Post(L"{\"event\":\"error\",\"message\":\"配置写入失败\"}"); return; }

        // 热加载生效：前端窗口自身防截图随开关切换。
        // 迷彩着色层的截图限制属于各自目标窗口，不能跟 webview_protect 绑定：
        // 它必须在每个会话防截图状态变化时按目标窗口逐个同步（见下方与 toggleScreenshot）。
        GuiSetCaptureExcluded((BOOL)g_cfg->webview_protect);

        // 重新注册一键隐藏热键
        if (!GuiSetHideAllHotkey(g_cfg->hk_hide_all.valid ? g_cfg->hk_hide_all.mods : 0,
                                 g_cfg->hk_hide_all.vk,
                                 g_cfg->hk_hide_all.valid ? TRUE : FALSE)) {
            Post(L"{\"event\":\"error\",\"message\":\"一键隐藏快捷键注册失败（可能已被其他程序占用）\"}");
        }

        // 对现有会话按新的默认防截图状态刷新，并同步其迷彩着色层的捕获排除状态
        {
            SessLock lk;
            for (size_t i = 0; i < g_sessions.size(); ++i) {
                Session& s = g_sessions[i];
                BOOL want = g_cfg->default_block_screenshot;
                if (s.screenshotOn != want) {
                    if (InjectSetScreenshot(s.pid, want)) s.screenshotOn = want;
                }
                for (size_t k = 0; k < s.windows.size(); ++k)
                    CamoMultiSetWindowCaptureExcluded(s.windows[k].hwnd, s.screenshotOn ? TRUE : FALSE);
            }
        }
        LogInfo(L"配置已保存并热加载：%ls", cfgPath);
        Post(L"{\"event\":\"configReloaded\",\"ok\":true}");
        Post(ConfigJson());
        SessionPushSnapshot();
        return;
    }

    if (cmd == L"getLog") {
        std::wstring text = ReadLogTail();
        std::wstring out = L"{\"event\":\"log\",\"text\":\"" + JsonEscape(text) + L"\"}";
        Post(out);
        return;
    }

    if (cmd == L"hello") {
        // 前端主动握手：回 ready + 全量初始数据，避免依赖后端推送时机
        static bool greeted = false;
        if (!greeted) { LogInfo(L"前端已连接"); greeted = true; }
        Post(L"{\"event\":\"ready\"}");
        Post(ConfigJson());
        SessionPushSnapshot();
        return;
    }

    if (cmd == L"ping") {
        Post(L"{\"event\":\"pong\",\"ok\":true}");
        return;
    }
}

/* ============ 后台前台扫描 + 快捷注入 ============ */
/* 名单项匹配进程名：不区分大小写；名单里只写 “pcl2” 也能匹配 “pcl2.exe” */
static bool QuickNameMatches(const wchar_t* entry, const wchar_t* exeName) {
    if (!entry || !exeName || !entry[0] || !exeName[0]) return false;
    if (_wcsicmp(entry, exeName) == 0) return true;
    size_t n = wcslen(entry);
    if (n >= 4 && _wcsicmp(entry + n - 4, L".exe") == 0) return false;   // 已带 .exe 的精确比较就够了
    wchar_t withExt[MAX_NAME_LEN + 8];
    swprintf(withExt, MAX_NAME_LEN + 8, L"%ls.exe", entry);
    return _wcsicmp(withExt, exeName) == 0;
}

static bool IsInQuickList(const wchar_t* exeName) {
    if (!g_cfg) return false;
    for (int i = 0; i < g_cfg->quick_count; ++i)
        if (QuickNameMatches(g_cfg->quick[i], exeName)) return true;
    return false;
}

static DWORD WINAPI ScanThread(LPVOID) {
    // 本线程会调用 ITaskbarList（COM），需自行初始化
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    DWORD lastPid = 0;
    for (;;) {
        if (WaitForSingleObject(g_scanStop, 500) != WAIT_TIMEOUT) break;
        HWND fg = GetForegroundWindow();
        if (!fg || !IsWindow(fg)) continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (!pid || pid == GetCurrentProcessId() || pid == lastPid) continue;
        lastPid = pid;
        if (FindSession(pid)) continue;                 // 已有会话
        wchar_t exe[MAX_NAME_LEN] = {0};
        if (!ConfigGetExeName(pid, exe, MAX_NAME_LEN)) continue;
        if (!IsInQuickList(exe)) continue;              // 不在快捷名单
        if (g_cfg && ConfigProcessIsWhitelisted(g_cfg, exe)) continue;

        LogInfo(L"快捷名单命中：%ls（PID %lu），自动注入", exe, pid);
        if (!InjectEnsurePid(pid)) continue;

        Session s; ZeroMemory(&s, sizeof(Session));
        s.pid = pid; s.injected = TRUE; s.name = exe;
        s.screenshotOn = (g_cfg && g_cfg->default_block_screenshot)
                         ? InjectSetScreenshot(pid, TRUE) : FALSE;
        s.windows = CollectWindows(pid);
        s.taskbarHidden = (g_cfg && g_cfg->default_hide_taskbar) ? TRUE : FALSE;
        for (size_t k = 0; k < s.windows.size(); ++k)
            if (s.taskbarHidden) SetTaskbarButtonVisible(s.windows[k].hwnd, FALSE);
        {
            SessLock lk;
            g_sessions.push_back(s);
        }
        LogInfo(L"快捷注入已建立会话：%ls（PID %lu）", exe, pid);
        SessionPushSnapshot();   // 内部已加锁；跨线程投递由 GuiPostJson 处理
    }
    CoUninitialize();
    return 0;
}

void SessionOnGuiReady(void) {
    if (g_cfg && g_cfg->webview_protect)
        GuiSetCaptureExcluded(TRUE);   // 仅前端窗口自身；迷彩着色层按各目标窗口状态单独同步
    if (g_cfg)
        GuiSetHideAllHotkey(g_cfg->hk_hide_all.valid ? g_cfg->hk_hide_all.mods : 0,
                            g_cfg->hk_hide_all.vk,
                            g_cfg->hk_hide_all.valid ? TRUE : FALSE);
    Post(ConfigJson());
    SessionPushSnapshot();
}

/* 一键隐藏：立即把控制窗口与所有被控窗口切到最小化/隐藏状态（不论之前是什么状态），
   然后按配置对全部会话开启防截图、为所有被控窗口开启光学迷彩。 */
void SessionTriggerHideAll(void) {
    if (!g_cfg) return;
    LogInfo(L"一键隐藏已触发：最小化全部窗口，防截图=%d 迷彩=%d",
            g_cfg->hide_all_screenshot, g_cfg->hide_all_camouflage);

    struct HideItem { DWORD pid; std::vector<HWND> wins; };
    std::vector<HideItem> items;
    {
        SessLock lk;
        for (size_t i = 0; i < g_sessions.size(); ++i) {
            HideItem it; it.pid = g_sessions[i].pid;
            for (size_t k = 0; k < g_sessions[i].windows.size(); ++k)
                it.wins.push_back(g_sessions[i].windows[k].hwnd);
            items.push_back(it);
        }
    }

    // 1) 被控窗口全部最小化（已隐藏的保持隐藏，已最小化的不动）
    for (size_t i = 0; i < items.size(); ++i) {
        for (size_t k = 0; k < items[i].wins.size(); ++k) {
            HWND h = items[i].wins[k];
            if (!h || !IsWindow(h)) continue;
            if (!IsWindowVisible(h)) continue;          // 已是隐藏状态
            if (!IsIconic(h)) ShowWindow(h, SW_MINIMIZE);
        }
    }

    // 2) 可选：对所有会话开启防截图，并同步其迷彩着色层的捕获排除
    if (g_cfg->hide_all_screenshot) {
        for (size_t i = 0; i < items.size(); ++i) {
            BOOL ok = InjectSetScreenshot(items[i].pid, TRUE);
            if (ok) {
                SessLock lk;
                Session* s = FindSession(items[i].pid);
                if (s) s->screenshotOn = TRUE;
            }
            for (size_t k = 0; k < items[i].wins.size(); ++k)
                CamoMultiSetWindowCaptureExcluded(items[i].wins[k], TRUE);
        }
    }

    // 3) 可选：为所有被控窗口开启光学迷彩
    if (g_cfg->hide_all_camouflage) {
        for (size_t i = 0; i < items.size(); ++i)
            for (size_t k = 0; k < items[i].wins.size(); ++k) {
                HWND h = items[i].wins[k];
                if (!h || !IsWindow(h)) continue;
                if (!CamoMultiIsActive(h) && !CamoMultiEnable(h, g_cfg))
                    LogError(L"一键隐藏：窗口 HWND=%llu 开启迷彩失败", (unsigned long long)h);
            }
    }

    // 4) 最小化控制窗口自身
    GuiMinimizeSelf();
    SessionPushSnapshot();
}

void SessionInit(Config* cfg) {
    g_cfg = cfg;
    if (!g_sessLockReady) { InitializeCriticalSection(&g_sessLock); g_sessLockReady = true; }
    g_scanStop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_scanStop) g_scanThread = CreateThread(NULL, 0, ScanThread, NULL, 0, NULL);
}

void SessionShutdown(void) {
    CamoMultiShutdown();
    if (g_scanStop) SetEvent(g_scanStop);
    if (g_scanThread) {
        WaitForSingleObject(g_scanThread, 1500);
        CloseHandle(g_scanThread);
        g_scanThread = NULL;
    }
    if (g_scanStop) { CloseHandle(g_scanStop); g_scanStop = NULL; }
    {
        SessLock lk;
        for (size_t i = 0; i < g_sessions.size(); ++i) {
            Session& s = g_sessions[i];
            if (s.taskbarHidden)
                for (size_t k = 0; k < s.windows.size(); ++k)
                    SetTaskbarButtonVisible(s.windows[k].hwnd, TRUE);
            if (s.screenshotOn) InjectSetScreenshot(s.pid, FALSE);
        }
        g_sessions.clear();
    }
    if (g_sessLockReady) { DeleteCriticalSection(&g_sessLock); g_sessLockReady = false; }
}
