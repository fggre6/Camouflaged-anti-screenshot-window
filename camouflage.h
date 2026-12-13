// camouflage.h — 模块2 光学迷彩（原窗口分层透明 + 背景取色着色层）
#ifndef CAMOUFLAGE_H
#define CAMOUFLAGE_H

#include <windows.h>
#include "config.h"

#define WM_CAMO_TARGET_GONE (WM_APP + 11)

BOOL CamouflageEnable(HWND target, const Config* cfg, HWND notify);
void CamouflageDisable(void);
BOOL CamouflageIsActive(void);
HWND CamouflageTarget(void);
void CamouflageSetCaptureExcluded(BOOL exclude); /* 着色层同步截图限制开关 */

#endif
