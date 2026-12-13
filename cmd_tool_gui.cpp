// cmd_tool_gui.cpp — GUI 版主入口
// 默认启动 WebView2 图形前端（无控制台）；保留 --help/--list 的诊断输出。
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <wchar.h>
#include "util.h"
#include "config.h"
#include "gui.h"
#include "session.h"

static Config g_cfg;

static void GuiLogSink(const wchar_t* level, const wchar_t* msg) {
    if (wcscmp(level, L"ERROR") == 0) LogError(L"[GUI] %ls", msg);
    else LogInfo(L"[GUI] %ls", msg);
}

static bool HasArg(const wchar_t* arg) {
    int n = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!argv) return false;
    bool found = false;
    for (int i = 1; i < n; ++i) {
        if (_wcsicmp(argv[i], arg) == 0) { found = true; break; }
    }
    LocalFree(argv);
    return found;
}

// MinGW 的 GUI 入口是 WinMain；wWinMain 仅在 MSVC 下作为宽字符入口。
int WINAPI wWinMainImpl(HINSTANCE hInst, HINSTANCE, LPWSTR, int nCmdShow);

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR, int nCmdShow) {
    return wWinMainImpl(hInst, hPrev, NULL, nCmdShow);
}

int WINAPI wWinMainImpl(HINSTANCE hInst, HINSTANCE, LPWSTR, int nCmdShow) {
    SetProcessDPIAware();

    wchar_t cfgPath[MAX_PATH];
    GetExeSibling(L"config.ini", cfgPath, MAX_PATH);
    ConfigSetDefaults(&g_cfg);
    ConfigLoad(cfgPath, &g_cfg);
    if (g_cfg.log_enable == 0) { /* 日志关闭 */ }

    if (!LogInit()) { /* 无日志文件也能继续 GUI */ }
    LogInfo(L"==== GUI 启动 ====");
    GuiSetLogSink(GuiLogSink);
    SessionInit(&g_cfg);

    // 前端窗口自身防截图（在 GUI 创建窗口后由消息桥应用；这里记录初值由 saveConfig/ready 触发）
    int ret = GuiRun(hInst, nCmdShow);

    LogInfo(L"==== GUI 退出（%d）====", ret);
    LogClose();
    return ret;
}
