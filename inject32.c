// inject32.c — 32 位注入助手（由 64 位主程序调用，输出名 msedgewebview.exe）
// 用法: msedgewebview.exe <pid> <dll路径>
// 退出码: 0=成功  1=失败  2=参数错误
#define WINVER 0x0601
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <stdio.h>
#include <shellapi.h>

static void PrintW(const wchar_t* text) {
    char buf[2048];
    int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, buf, (int)sizeof(buf), NULL, NULL);
    if (n > 1) {
        fwrite(buf, 1, (size_t)(n - 1), stdout);
        fflush(stdout);
    }
}

static BOOL InjectDll(DWORD pid, const wchar_t* dllPath) {
    HANDLE hProc = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_WRITE |
                               PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION,
                               FALSE, pid);
    if (!hProc) {
        PrintW(L"无法打开进程，请以管理员身份运行。\n");
        return FALSE;
    }

    size_t pathSize = (wcslen(dllPath) + 1) * sizeof(WCHAR);
    LPVOID pRemote = VirtualAllocEx(hProc, NULL, pathSize,
                                    MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!pRemote) {
        PrintW(L"VirtualAllocEx 失败。\n");
        CloseHandle(hProc);
        return FALSE;
    }

    if (!WriteProcessMemory(hProc, pRemote, dllPath, pathSize, NULL)) {
        PrintW(L"WriteProcessMemory 失败。\n");
        VirtualFreeEx(hProc, pRemote, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return FALSE;
    }

    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC pLoadLib = GetProcAddress(hKernel32, "LoadLibraryW");
    if (!pLoadLib) {
        PrintW(L"找不到 LoadLibraryW。\n");
        VirtualFreeEx(hProc, pRemote, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return FALSE;
    }

    HANDLE hThread = CreateRemoteThread(hProc, NULL, 0,
                                        (LPTHREAD_START_ROUTINE)pLoadLib,
                                        pRemote, 0, NULL);
    if (!hThread) {
        PrintW(L"CreateRemoteThread 失败（可能跨位数或权限不足）。\n");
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
        PrintW(L"LoadLibraryW 返回 NULL。\n");
        return FALSE;
    }
    return TRUE;
}

int main(void) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc < 3) {
        PrintW(L"用法: msedgewebview.exe <pid> <dll路径>\n");
        if (argv) LocalFree(argv);
        return 2;
    }

    DWORD pid = (DWORD)wcstoul(argv[1], NULL, 10);
    if (pid == 0) {
        PrintW(L"PID 无效。\n");
        LocalFree(argv);
        return 2;
    }

    BOOL ok = InjectDll(pid, argv[2]);
    LocalFree(argv);
    return ok ? 0 : 1;
}
