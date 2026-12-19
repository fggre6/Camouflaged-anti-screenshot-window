// gui.h — WebView2 图形前端宿主与消息桥
#ifndef GUI_H
#define GUI_H

#include <windows.h>

typedef void (*GuiLogFn)(const wchar_t* level, const wchar_t* msg);

/* 启动 GUI 消息循环（阻塞，直到窗口关闭）。返回进程退出码。 */
int GuiRun(HINSTANCE hInst, int nCmdShow);

/* 从 UI 线程外安全地推送 JSON 消息给前端（线程安全）。 */
void GuiPostJson(const wchar_t* json);

/* 注册日志回调：GUI 内部诊断转给主程序日志系统。 */
void GuiSetLogSink(GuiLogFn fn);

/* 设置前端宿主窗口自身的防截图（WDA_EXCLUDEFROMCAPTURE）。 */
void GuiSetCaptureExcluded(BOOL exclude);

/* 注册/更新“一键最小化并隐藏”全局热键；enable=FALSE 表示注销。返回是否成功。 */
BOOL GuiSetHideAllHotkey(UINT mods, UINT vk, BOOL enable);

/* 最小化控制窗口自身（热键触发时用）。 */
void GuiMinimizeSelf(void);

#endif
