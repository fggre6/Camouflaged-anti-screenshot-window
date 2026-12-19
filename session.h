// session.h — 多进程会话注册表 / 进程扫描 / 命令分发
#ifndef SESSION_H
#define SESSION_H

#include <windows.h>
#include "config.h"

/* 初始化会话管理器（在 GUI 消息循环前调用）。 */
void SessionInit(Config* cfg);

/* 处理前端发来的 JSON 命令（在 UI 线程调用）。 */
void SessionHandleCommand(const wchar_t* json);

/* 主动推送当前会话快照给前端。 */
void SessionPushSnapshot(void);

/* WebView2 就绪后调用：应用前端防截图初值并推送配置/快照。 */
void SessionOnGuiReady(void);

/* 一键隐藏热键触发：最小化控制窗口与全部被控窗口，并按配置开启防截图/迷彩。 */
void SessionTriggerHideAll(void);

/* 退出时恢复所有会话（任务栏图标等）。 */
void SessionShutdown(void);

#endif
