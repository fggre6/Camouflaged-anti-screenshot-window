// util.h — 控制台输出、日志、路径工具
#ifndef UTIL_H
#define UTIL_H

#include <windows.h>

/* 宽字符控制台输出：控制台走 WriteConsoleW，重定向时降级为 UTF-8 */
void ConsolePrintf(const wchar_t* fmt, ...);

/* 日志：写到 exe 同目录 run.log，UTF-8 编码 */
BOOL LogInit(void);
void LogClose(void);
void LogInfo(const wchar_t* fmt, ...);
void LogError(const wchar_t* fmt, ...);   /* 同时输出到控制台 */

/* exe 所在目录（带结尾反斜杠） */
void GetExeDir(wchar_t* out, size_t cch);

/* exe 同目录下的文件完整路径 */
void GetExeSibling(const wchar_t* name, wchar_t* out, size_t cch);

#endif
