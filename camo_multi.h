// camo_multi.h — 多窗口光学迷彩（按 HWND 管理多个迷彩会话）
#ifndef CAMO_MULTI_H
#define CAMO_MULTI_H

#include <windows.h>
#include "config.h"

/* 给指定窗口开启迷彩；重复调用同一窗口会刷新参数。返回是否至少有一项视觉生效。 */
BOOL CamoMultiEnable(HWND target, const Config* cfg);

/* 关闭指定窗口的迷彩（恢复样式、销毁着色层）。 */
void CamoMultiDisable(HWND target);

/* 某窗口当前是否开启迷彩。 */
BOOL CamoMultiIsActive(HWND target);

/* 同步指定目标窗口的着色层截图限制（跟随该窗口自身防截图开关，而非全局配置）。 */
void CamoMultiSetWindowCaptureExcluded(HWND target, BOOL exclude);

/* 关闭全部（退出时调用）。 */
void CamoMultiShutdown(void);

#endif
