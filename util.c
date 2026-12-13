// util.c — 控制台输出、日志、路径工具
#define WINVER 0x0601
#define _WIN32_WINNT 0x0601
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <wchar.h>

static HANDLE g_log = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_logLock;
static BOOL g_logLockReady = FALSE;

void ConsolePrintf(const wchar_t* fmt, ...) {
    wchar_t wbuf[2048];
    va_list ap;
    va_start(ap, fmt);
    vswprintf(wbuf, 2048, fmt, ap);
    va_end(ap);

    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (hOut && GetConsoleMode(hOut, &mode)) {
        DWORD written = 0;
        WriteConsoleW(hOut, wbuf, (DWORD)wcslen(wbuf), &written, NULL);
    } else {
        char ubuf[8192];
        int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1,
                                    ubuf, (int)sizeof(ubuf), NULL, NULL);
        if (n > 0) {
            fwrite(ubuf, 1, (size_t)(n - 1), stdout);
            fflush(stdout);
        }
    }
}

void GetExeDir(wchar_t* out, size_t cch) {
    if (!out || cch == 0) return;
    GetModuleFileNameW(NULL, out, (DWORD)cch);
    wchar_t* slash = wcsrchr(out, L'\\');
    if (slash) slash[1] = 0;
    else out[0] = 0;
}

void GetExeSibling(const wchar_t* name, wchar_t* out, size_t cch) {
    wchar_t dir[MAX_PATH] = {0};
    GetExeDir(dir, MAX_PATH);
    swprintf(out, cch, L"%ls%ls", dir, name);
}

static void LogWriteRaw(const char* data, int len) {
    if (g_log == INVALID_HANDLE_VALUE || len <= 0) return;
    DWORD written = 0;
    WriteFile(g_log, data, (DWORD)len, &written, NULL);
}

static void LogV(const wchar_t* level, const wchar_t* fmt, va_list ap) {
    wchar_t body[2048];
    vswprintf(body, 2048, fmt, ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[2304];
    swprintf(line, 2304,
             L"%04d-%02d-%02d %02d:%02d:%02d [%ls] %ls\r\n",
             st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond,
             level, body);

    char ubuf[9216];
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, ubuf, (int)sizeof(ubuf), NULL, NULL);
    if (n <= 1) return;

    if (g_logLockReady) EnterCriticalSection(&g_logLock);
    LogWriteRaw(ubuf, n - 1);
    if (g_logLockReady) LeaveCriticalSection(&g_logLock);
}

BOOL LogInit(void) {
    wchar_t path[MAX_PATH];
    GetExeSibling(L"run.log", path, MAX_PATH);
    g_log = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ,
                        NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_log == INVALID_HANDLE_VALUE) return FALSE;

    LARGE_INTEGER size;
    size.QuadPart = 0;
    if (GetFileSizeEx(g_log, &size) && size.QuadPart == 0) {
        static const char bom[] = "\xEF\xBB\xBF"; /* UTF-8 BOM，方便记事本识别 */
        LogWriteRaw(bom, 3);
    }
    InitializeCriticalSection(&g_logLock);
    g_logLockReady = TRUE;
    return TRUE;
}

void LogClose(void) {
    if (g_logLockReady) {
        DeleteCriticalSection(&g_logLock);
        g_logLockReady = FALSE;
    }
    if (g_log != INVALID_HANDLE_VALUE) {
        CloseHandle(g_log);
        g_log = INVALID_HANDLE_VALUE;
    }
}

void LogInfo(const wchar_t* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    LogV(L"INFO", fmt, ap);
    va_end(ap);
}

void LogError(const wchar_t* fmt, ...) {
    wchar_t body[2048];
    va_list ap;
    va_start(ap, fmt);
    vswprintf(body, 2048, fmt, ap);
    va_end(ap);

    va_start(ap, fmt);
    LogV(L"ERROR", fmt, ap);
    va_end(ap);

    ConsolePrintf(L"[错误] %ls\n", body);
}
