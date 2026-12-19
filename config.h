// config.h — 配置读取与快捷键解析
#ifndef CONFIG_H
#define CONFIG_H

#include <windows.h>

#define MAX_WHITELIST  32
#define MAX_QUICK      64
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

    /* [gui] 图形前端默认行为 */
    int default_hide_taskbar;     /* 注入后默认隐藏任务栏图标 */
    int default_block_screenshot; /* 注入后默认防截图 */
    int webview_protect;          /* 前端窗口自身防截图 */
    int hide_all_screenshot;      /* 一键隐藏时顺带对全部会话开启防截图 */
    int hide_all_camouflage;      /* 一键隐藏时顺带对全部被控窗口开启光学迷彩 */

    /* [quick] 快捷注入名单（小写进程名，带 .exe） */
    wchar_t quick[MAX_QUICK][MAX_NAME_LEN];
    int     quick_count;

    /* [screenshot] 白名单进程名（小写，带 .exe） */
    wchar_t whitelist[MAX_WHITELIST][MAX_NAME_LEN];
    int     whitelist_count;

    /* [camouflage] */
    int base_alpha;       /* 原窗口整体透明度 1-255 */
    int tint_alpha;       /* 背景着色层透明度 0-255 */
    int tint_enable;
    int sample_gap;       /* 取色采样点距窗口边缘像素 */
    int camo_refresh_ms;  /* 跟随刷新间隔 */

    /* [hotkeys] */
    HotkeyDef hk_screenshot;
    HotkeyDef hk_camouflage;
    HotkeyDef hk_repick;
    HotkeyDef hk_hide_all;        /* 一键最小化隐藏控制窗口与全部被控窗口 */
} Config;

void ConfigSetDefaults(Config* cfg);

/* 读取配置文件；失败时保留默认值并返回 FALSE */
BOOL ConfigLoad(const wchar_t* path, Config* cfg);

/* 把配置写回 UTF-8 INI 文件（供前端保存后热加载使用） */
BOOL ConfigSave(const wchar_t* path, const Config* cfg);

/* 设置快捷注入名单（逗号分隔，转小写），返回条目数 */
int ConfigSetQuickList(Config* cfg, const wchar_t* csv);

/* 解析 "CTRL+ALT+S" 这类写法；失败时写日志并返回 FALSE */
BOOL ConfigParseHotkey(const wchar_t* text, HotkeyDef* out);

/* 进程名（如 notepad.exe）是否在配置文件白名单中 */
BOOL ConfigProcessIsWhitelisted(const Config* cfg, const wchar_t* exeName);

/* 取 PID 对应的 exe 文件名（不含路径），失败返回 FALSE */
BOOL ConfigGetExeName(DWORD pid, wchar_t* out, size_t cch);

#endif
