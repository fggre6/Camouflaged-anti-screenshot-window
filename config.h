// config.h — 配置读取与快捷键解析
#ifndef CONFIG_H
#define CONFIG_H

#include <windows.h>

#define MAX_WHITELIST  32
#define MAX_NAME_LEN   64

typedef struct {
    BOOL  valid;          /* 解析是否成功 */
    UINT  mods;           /* MOD_CONTROL / MOD_ALT / MOD_SHIFT / MOD_WIN */
    UINT  vk;             /* 虚拟键码 */
    wchar_t raw[64];      /* 原始写法，仅用于日志 */
} HotkeyDef;

typedef struct {
    /* [general] */
    int countdown;
    int log_enable;
    int pause_exit;

    /* [modules] */
    int module_screenshot;
    int module_camouflage;
    int module_roaming;

    /* [screenshot] 白名单进程名（小写，带 .exe） */
    wchar_t whitelist[MAX_WHITELIST][MAX_NAME_LEN];
    int     whitelist_count;

    /* [camouflage] */
    int base_alpha;       /* 原窗口整体透明度 1-255 */
    int tint_alpha;       /* 背景着色层透明度 0-255 */
    int tint_enable;
    int sample_gap;       /* 取色采样点距窗口边缘像素 */
    int camo_refresh_ms;  /* 跟随刷新间隔 */

    /* [roaming] */
    int roam_w, roam_h;
    int roam_step;
    int roam_refresh_ms;
    int roam_hide_original; /* 1=把原窗口移到屏幕外（部分程序会因此黑屏），默认 0 */

    /* [hotkeys] */
    HotkeyDef hk_screenshot;
    HotkeyDef hk_camouflage;
    HotkeyDef hk_roaming;
    HotkeyDef hk_repick;
    HotkeyDef hk_roam_up;
    HotkeyDef hk_roam_down;
    HotkeyDef hk_roam_left;
    HotkeyDef hk_roam_right;
} Config;

void ConfigSetDefaults(Config* cfg);

/* 读取配置文件；失败时保留默认值并返回 FALSE */
BOOL ConfigLoad(const wchar_t* path, Config* cfg);

/* 解析 "CTRL+ALT+S" 这类写法；失败时写日志并返回 FALSE */
BOOL ConfigParseHotkey(const wchar_t* text, HotkeyDef* out);

/* 进程名（如 notepad.exe）是否在配置文件白名单中 */
BOOL ConfigProcessIsWhitelisted(const Config* cfg, const wchar_t* exeName);

/* 取 PID 对应的 exe 文件名（不含路径），失败返回 FALSE */
BOOL ConfigGetExeName(DWORD pid, wchar_t* out, size_t cch);

#endif
