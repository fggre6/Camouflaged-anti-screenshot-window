// roam.h — 模块3 窗口漫游：查看原窗口的任意局部区域，并可交互
#ifndef ROAM_H
#define ROAM_H

#include <windows.h>
#include "config.h"

#define WM_ROAM_VIEW_CLOSED (WM_APP + 12)

BOOL RoamingOpen(HWND target, const Config* cfg, HWND notify);
void RoamingClose(void);
BOOL RoamingIsOpen(void);
void RoamingPan(int dx, int dy);   /* 按像素平移显示区域 */
HWND RoamingTarget(void);
HWND RoamingView(void);            /* 查看窗口句柄（未打开返回 NULL） */
void RoamingSetCaptureExcluded(BOOL exclude); /* 查看窗同步截图限制开关 */

#endif
