// config.c — INI 配置读取、快捷键解析、进程白名单
#define WINVER 0x0601
#define _WIN32_WINNT 0x0601
#include "config.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>

/* 支持的按键名 → 虚拟键码 */
typedef struct { const wchar_t* name; UINT vk; } KeyName;

static const KeyName g_keys[] = {
    /* 字母 */
    {L"A",'A'},{L"B",'B'},{L"C",'C'},{L"D",'D'},{L"E",'E'},{L"F",'F'},
    {L"G",'G'},{L"H",'H'},{L"I",'I'},{L"J",'J'},{L"K",'K'},{L"L",'L'},
    {L"M",'M'},{L"N",'N'},{L"O",'O'},{L"P",'P'},{L"Q",'Q'},{L"R",'R'},
    {L"S",'S'},{L"T",'T'},{L"U",'U'},{L"V",'V'},{L"W",'W'},{L"X",'X'},
    {L"Y",'Y'},{L"Z",'Z'},
    /* 数字 */
    {L"0",'0'},{L"1",'1'},{L"2",'2'},{L"3",'3'},{L"4",'4'},
    {L"5",'5'},{L"6",'6'},{L"7",'7'},{L"8",'8'},{L"9",'9'},
    /* 功能键 */
    {L"F1",VK_F1},{L"F2",VK_F2},{L"F3",VK_F3},{L"F4",VK_F4},
    {L"F5",VK_F5},{L"F6",VK_F6},{L"F7",VK_F7},{L"F8",VK_F8},
    {L"F9",VK_F9},{L"F10",VK_F10},{L"F11",VK_F11},{L"F12",VK_F12},
    /* 方向键 */
    {L"UP",VK_UP},{L"DOWN",VK_DOWN},{L"LEFT",VK_LEFT},{L"RIGHT",VK_RIGHT},
    /* 常用键 */
    {L"HOME",VK_HOME},{L"END",VK_END},{L"PGUP",VK_PRIOR},{L"PGDN",VK_NEXT},
    {L"INSERT",VK_INSERT},{L"DELETE",VK_DELETE},
    {L"SPACE",VK_SPACE},{L"ENTER",VK_RETURN},{L"RETURN",VK_RETURN},
    {L"TAB",VK_TAB},{L"ESC",VK_ESCAPE},{L"ESCAPE",VK_ESCAPE},
    {L"BACKSPACE",VK_BACK},{L"BACK",VK_BACK},
    {L"PAUSE",VK_PAUSE},{L"CAPSLOCK",VK_CAPITAL},{L"NUMLOCK",VK_NUMLOCK},
    /* 符号键 */
    {L"MINUS",VK_OEM_MINUS},{L"PLUS",VK_OEM_PLUS},{L"EQUAL",VK_OEM_PLUS},
    {L"COMMA",VK_OEM_COMMA},{L"PERIOD",VK_OEM_PERIOD},
    {L"SLASH",VK_OEM_2},{L"SEMICOLON",VK_OEM_1},{L"QUOTE",VK_OEM_7},
    {L"LBRACKET",VK_OEM_4},{L"RBRACKET",VK_OEM_6},{L"BACKSLASH",VK_OEM_5},
    {L"TILDE",VK_OEM_3},
};

static void Trim(wchar_t* s) {
    if (!s) return;
    wchar_t* p = s;
    while (*p == L' ' || *p == L'\t') p++;
    if (p != s) wmemmove(s, p, wcslen(p) + 1);
    size_t n = wcslen(s);
    while (n > 0) {
        wchar_t c = s[n - 1];
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') s[--n] = 0;
        else break;
    }
}

/* 可移植分词：不依赖 wcstok（MinGW C11 版是 3 参数，RedPanda GCC 是 2 参数）。
   用法：wchar_t* ctx = NULL; wchar_t* t = TokNext(&ctx, L"+"); 之后循环 TokNext(&ctx, L"+")。
   会原地用 \0 分隔 token，语义与经典 strtok/2 参数 wcstok 一致。 */
static wchar_t* TokNext(wchar_t** ctx, const wchar_t* delim) {
    if (!ctx || !*ctx) return NULL;
    wchar_t* p = *ctx;
    while (*p && wcschr(delim, *p)) p++;      /* 跳过分隔符 */
    if (*p == 0) { *ctx = NULL; return NULL; }
    wchar_t* start = p;
    while (*p && !wcschr(delim, *p)) p++;     /* 找 token 结尾 */
    if (*p == 0) {
        *ctx = NULL;
    } else {
        *p = 0;
        *ctx = p + 1;
    }
    return start;
}

static UINT KeyNameToVk(const wchar_t* name) {
    for (size_t i = 0; i < sizeof(g_keys) / sizeof(g_keys[0]); i++) {
        if (_wcsicmp(g_keys[i].name, name) == 0) return g_keys[i].vk;
    }
    return 0;
}

BOOL ConfigParseHotkey(const wchar_t* text, HotkeyDef* out) {
    if (!out) return FALSE;
    ZeroMemory(out, sizeof(*out));
    if (!text) return FALSE;

    wchar_t buf[64];
    wcsncpy(buf, text, 63);
    buf[63] = 0;
    Trim(buf);
    if (buf[0] == 0) return FALSE;   /* 留空 = 不注册，不算错误 */

    wcscpy(out->raw, buf);

    /* 转大写，方便匹配 */
    for (wchar_t* p = buf; *p; p++) *p = (wchar_t)towupper(*p);

    UINT mods = 0;
    wchar_t* ctx = buf;              /* 从头开始切分；结束TokNext 会把 ctx 置 NULL */
    wchar_t* tok = TokNext(&ctx, L"+");
    wchar_t* lastKey = NULL;

    while (tok) {
        Trim(tok);
        if (tok[0] == 0) {
            tok = TokNext(&ctx, L"+");
            continue;
        }

        UINT vk = KeyNameToVk(tok);
        if (vk != 0) {
            /* 视为按键；如果后面还有 token，说明按键不在最后，按错误处理 */
            lastKey = tok;
            wchar_t* next = TokNext(&ctx, L"+");
            if (next) {
                LogError(L"快捷键写法无效：%ls（按键 %ls 必须放在最后）", text, tok);
                return FALSE;
            }
            out->vk = vk;
            break;
        }

        if (_wcsicmp(tok, L"CTRL") == 0 || _wcsicmp(tok, L"CONTROL") == 0) mods |= MOD_CONTROL;
        else if (_wcsicmp(tok, L"ALT") == 0) mods |= MOD_ALT;
        else if (_wcsicmp(tok, L"SHIFT") == 0) mods |= MOD_SHIFT;
        else if (_wcsicmp(tok, L"WIN") == 0 || _wcsicmp(tok, L"WINDOWS") == 0) mods |= MOD_WIN;
        else {
            LogError(L"快捷键写法无效：%ls（无法识别的部分：%ls）", text, tok);
            return FALSE;
        }
        tok = TokNext(&ctx, L"+");
    }

    if (!lastKey || out->vk == 0) {
        LogError(L"快捷键写法无效：%ls（缺少主键，例如 CTRL+ALT+S）", text);
        return FALSE;
    }

    out->mods = mods;
    out->valid = TRUE;
    return TRUE;
}

void ConfigSetDefaults(Config* cfg) {
    ZeroMemory(cfg, sizeof(*cfg));
    cfg->countdown = 5;
    cfg->log_enable = 1;
    cfg->pause_exit = 1;

    cfg->module_screenshot = 1;
    cfg->module_camouflage = 1;

    cfg->default_hide_taskbar = 1;
    cfg->default_block_screenshot = 1;
    cfg->webview_protect = 1;
    cfg->hide_all_screenshot = 1;
    cfg->hide_all_camouflage = 1;
    cfg->quick_count = 0;

    static const wchar_t* defWl[] = {
        L"explorer.exe", L"dwm.exe", L"textinputhost.exe", L"shellhost.exe",
        L"startmenuexperiencehost.exe", L"searchhost.exe", L"lockapp.exe",
        L"sihost.exe", L"csrss.exe", L"winlogon.exe", L"taskhostw.exe",
        L"ctfmon.exe", L"smartscreen.exe"
    };
    cfg->whitelist_count = 0;
    for (size_t i = 0; i < sizeof(defWl) / sizeof(defWl[0]) &&
                       cfg->whitelist_count < MAX_WHITELIST; i++) {
        wcsncpy(cfg->whitelist[cfg->whitelist_count], defWl[i], MAX_NAME_LEN - 1);
        cfg->whitelist_count++;
    }

    cfg->base_alpha = 200;
    cfg->tint_alpha = 70;
    cfg->tint_enable = 1;
    cfg->sample_gap = 10;
    cfg->camo_refresh_ms = 200;

    ConfigParseHotkey(L"CTRL+ALT+S", &cfg->hk_screenshot);
    ConfigParseHotkey(L"CTRL+ALT+C", &cfg->hk_camouflage);
    ConfigParseHotkey(L"CTRL+ALT+W", &cfg->hk_repick);
    ConfigParseHotkey(L"CTRL+ALT+H", &cfg->hk_hide_all);
}

/* 以 UTF-8 读取整个文本文件，返回 malloc 的宽字符串 */
static wchar_t* ReadUtf8File(const wchar_t* path) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;

    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 || size.QuadPart > (16 * 1024 * 1024)) {
        CloseHandle(h);
        return NULL;
    }

    DWORD len = (DWORD)size.QuadPart;
    char* buf = (char*)malloc(len + 1);
    if (!buf) { CloseHandle(h); return NULL; }

    DWORD read = 0;
    BOOL ok = ReadFile(h, buf, len, &read, NULL);
    CloseHandle(h);
    if (!ok) { free(buf); return NULL; }
    buf[read] = 0;

    char* start = buf;
    if (read >= 3 && (unsigned char)start[0] == 0xEF &&
        (unsigned char)start[1] == 0xBB && (unsigned char)start[2] == 0xBF) {
        start += 3;
    }

    int wlen = MultiByteToWideChar(CP_UTF8, 0, start, -1, NULL, 0);
    if (wlen <= 0) { free(buf); return NULL; }

    wchar_t* wbuf = (wchar_t*)malloc(sizeof(wchar_t) * (size_t)wlen);
    if (!wbuf) { free(buf); return NULL; }

    MultiByteToWideChar(CP_UTF8, 0, start, -1, wbuf, wlen);
    free(buf);
    return wbuf;
}

static int ParseInt(const wchar_t* v, int def) {
    wchar_t* end = NULL;
    long n = wcstol(v, &end, 10);
    if (end == v) return def;
    return (int)n;
}

static void SetWhitelist(Config* cfg, const wchar_t* value) {
    cfg->whitelist_count = 0;
    wchar_t buf[1024];
    wcsncpy(buf, value, 1023);
    buf[1023] = 0;

    wchar_t* ctx = buf;              /* 从头开始切分 */
    wchar_t* tok = TokNext(&ctx, L",");
    while (tok && cfg->whitelist_count < MAX_WHITELIST) {
        Trim(tok);
        if (tok[0]) {
            wchar_t* dst = cfg->whitelist[cfg->whitelist_count];
            wcsncpy(dst, tok, MAX_NAME_LEN - 1);
            dst[MAX_NAME_LEN - 1] = 0;
            for (wchar_t* p = dst; *p; p++) *p = (wchar_t)towlower(*p);
            cfg->whitelist_count++;
        }
        tok = TokNext(&ctx, L",");
    }
}

static void SetNameList(wchar_t dst[MAX_QUICK][MAX_NAME_LEN], int* count, int maxCount,
                        const wchar_t* value) {
    *count = 0;
    wchar_t buf[2048];
    wcsncpy(buf, value, 2047);
    buf[2047] = 0;
    wchar_t* ctx = buf;
    wchar_t* tok = TokNext(&ctx, L",");
    while (tok && *count < maxCount) {
        Trim(tok);
        if (tok[0]) {
            wcsncpy(dst[*count], tok, MAX_NAME_LEN - 1);
            dst[*count][MAX_NAME_LEN - 1] = 0;
            for (wchar_t* p = dst[*count]; *p; p++) *p = (wchar_t)towlower(*p);
            (*count)++;
        }
        tok = TokNext(&ctx, L",");
    }
}

static void ApplyKey(Config* cfg, const wchar_t* section, const wchar_t* key, const wchar_t* value) {
    (void)section;
    if (_wcsicmp(key, L"countdown") == 0) cfg->countdown = ParseInt(value, cfg->countdown);
    else if (_wcsicmp(key, L"log") == 0) cfg->log_enable = ParseInt(value, cfg->log_enable);
    else if (_wcsicmp(key, L"pause_exit") == 0) cfg->pause_exit = ParseInt(value, cfg->pause_exit);

    else if (_wcsicmp(key, L"screenshot") == 0) cfg->module_screenshot = ParseInt(value, cfg->module_screenshot);
    else if (_wcsicmp(key, L"camouflage") == 0) cfg->module_camouflage = ParseInt(value, cfg->module_camouflage);

    else if (_wcsicmp(key, L"hide_taskbar") == 0) cfg->default_hide_taskbar = ParseInt(value, cfg->default_hide_taskbar);
    else if (_wcsicmp(key, L"block_screenshot") == 0) cfg->default_block_screenshot = ParseInt(value, cfg->default_block_screenshot);
    else if (_wcsicmp(key, L"webview_protect") == 0) cfg->webview_protect = ParseInt(value, cfg->webview_protect);
    else if (_wcsicmp(key, L"hide_all_screenshot") == 0) cfg->hide_all_screenshot = ParseInt(value, cfg->hide_all_screenshot);
    else if (_wcsicmp(key, L"hide_all_camouflage") == 0) cfg->hide_all_camouflage = ParseInt(value, cfg->hide_all_camouflage);
    else if (_wcsicmp(key, L"quick") == 0) SetNameList(cfg->quick, &cfg->quick_count, MAX_QUICK, value);

    else if (_wcsicmp(key, L"whitelist") == 0) SetWhitelist(cfg, value);

    else if (_wcsicmp(key, L"base_alpha") == 0) cfg->base_alpha = ParseInt(value, cfg->base_alpha);
    else if (_wcsicmp(key, L"tint_alpha") == 0) cfg->tint_alpha = ParseInt(value, cfg->tint_alpha);
    else if (_wcsicmp(key, L"tint_enable") == 0) cfg->tint_enable = ParseInt(value, cfg->tint_enable);
    else if (_wcsicmp(key, L"sample_gap") == 0) cfg->sample_gap = ParseInt(value, cfg->sample_gap);
    else if (_wcsicmp(key, L"refresh_ms") == 0) cfg->camo_refresh_ms = ParseInt(value, cfg->camo_refresh_ms);

    else if (_wcsicmp(key, L"screenshot_toggle") == 0) ConfigParseHotkey(value, &cfg->hk_screenshot);
    else if (_wcsicmp(key, L"camouflage_toggle") == 0) ConfigParseHotkey(value, &cfg->hk_camouflage);
    else if (_wcsicmp(key, L"target_repick") == 0) ConfigParseHotkey(value, &cfg->hk_repick);
    else if (_wcsicmp(key, L"hide_all") == 0) ConfigParseHotkey(value, &cfg->hk_hide_all);
    else LogInfo(L"配置中有未知项：%ls（已忽略）", key);
}

static void ClampConfig(Config* cfg) {
    if (cfg->countdown < 1) cfg->countdown = 1;
    if (cfg->countdown > 60) cfg->countdown = 60;
    if (cfg->base_alpha < 20) cfg->base_alpha = 20;
    if (cfg->base_alpha > 255) cfg->base_alpha = 255;
    if (cfg->tint_alpha < 0) cfg->tint_alpha = 0;
    if (cfg->tint_alpha > 255) cfg->tint_alpha = 255;
    if (cfg->sample_gap < 1) cfg->sample_gap = 1;
    if (cfg->sample_gap > 200) cfg->sample_gap = 200;
    if (cfg->camo_refresh_ms < 50) cfg->camo_refresh_ms = 50;
    if (cfg->camo_refresh_ms > 5000) cfg->camo_refresh_ms = 5000;
}

BOOL ConfigLoad(const wchar_t* path, Config* cfg) {
    ConfigSetDefaults(cfg);

    wchar_t* text = ReadUtf8File(path);
    if (!text) {
        LogError(L"无法读取配置文件：%ls（将使用默认值：截图限制与光学迷彩开启）", path);
        return FALSE;
    }

    /* 逐行处理 */
    wchar_t section[64] = {0};
    wchar_t* line = text;
    while (line && *line) {
        wchar_t* next = wcschr(line, L'\n');
        if (next) { *next = 0; next++; }

        /* 去掉行尾 \r */
        size_t n = wcslen(line);
        if (n && line[n - 1] == L'\r') line[n - 1] = 0;

        /* 去掉注释 */
        for (wchar_t* p = line; *p; p++) {
            if (*p == L';' || *p == L'#') { *p = 0; break; }
        }

        Trim(line);
        if (line[0] == 0) {
            line = next;
            continue;
        }
        if (line[0] == L'[') {
            wchar_t* rb = wcschr(line, L']');
            if (rb) *rb = 0;
            wcsncpy(section, line + 1, 63);
            section[63] = 0;
            Trim(section);
            line = next;
            continue;
        }

        wchar_t* eq = wcschr(line, L'=');
        if (!eq) { line = next; continue; }
        *eq = 0;
        wchar_t* key = line;
        wchar_t* value = eq + 1;
        Trim(key);
        Trim(value);

        ApplyKey(cfg, section, key, value);
        line = next;
    }

    free(text);
    ClampConfig(cfg);
    return TRUE;
}

BOOL ConfigProcessIsWhitelisted(const Config* cfg, const wchar_t* exeName) {
    if (!cfg || !exeName) return FALSE;
    wchar_t lower[MAX_NAME_LEN];
    wcsncpy(lower, exeName, MAX_NAME_LEN - 1);
    lower[MAX_NAME_LEN - 1] = 0;
    for (wchar_t* p = lower; *p; p++) *p = (wchar_t)towlower(*p);

    for (int i = 0; i < cfg->whitelist_count; i++) {
        if (wcscmp(cfg->whitelist[i], lower) == 0) return TRUE;
    }
    return FALSE;
}

BOOL ConfigGetExeName(DWORD pid, wchar_t* out, size_t cch) {
    if (!out || cch == 0) return FALSE;
    out[0] = 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return FALSE;

    wchar_t path[MAX_PATH * 2] = {0};
    DWORD len = (DWORD)(sizeof(path) / sizeof(path[0]));
    BOOL ok = QueryFullProcessImageNameW(h, 0, path, &len);
    CloseHandle(h);
    if (!ok) return FALSE;

    wchar_t* slash = wcsrchr(path, L'\\');
    const wchar_t* base = slash ? slash + 1 : path;
    wcsncpy(out, base, cch - 1);
    out[cch - 1] = 0;
    return TRUE;
}

/* ============ 写回配置（前端保存 → 热加载） ============ */
static void SaveLine(HANDLE h, const wchar_t* line) {
    char buf[4096];
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, buf, (int)sizeof(buf), NULL, NULL);
    if (n > 1) {
        DWORD written = 0;
        WriteFile(h, buf, (DWORD)(n - 1), &written, NULL);
    }
    WriteFile(h, "\r\n", 2, NULL, NULL);
}

static void SaveInt(HANDLE h, const wchar_t* key, int val) {
    wchar_t line[256];
    swprintf(line, 256, L"%ls=%d", key, val);
    SaveLine(h, line);
}

static void SaveStr(HANDLE h, const wchar_t* key, const wchar_t* val) {
    wchar_t line[4096];
    swprintf(line, 4096, L"%ls=%ls", key, val);
    SaveLine(h, line);
}

static void SaveList(HANDLE h, const wchar_t* key,
                     const wchar_t (*items)[MAX_NAME_LEN], int rows, int count) {
    if (count > rows) count = rows;
    wchar_t line[4096];
    wcsncpy(line, key, 4095);
    line[4095] = 0;
    for (int i = 0; i < count; i++) {
        wcscat(line, i == 0 ? L"=" : L",");
        wchar_t tmp[MAX_NAME_LEN + 1];
        wcsncpy(tmp, items[i], MAX_NAME_LEN); tmp[MAX_NAME_LEN] = 0;
        wcscat(line, tmp);
    }
    if (count == 0) wcscat(line, L"=");
    SaveLine(h, line);
}

BOOL ConfigSave(const wchar_t* path, const Config* cfg) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    const char bom[] = "\xEF\xBB\xBF";
    DWORD w = 0; WriteFile(h, bom, 3, &w, NULL);

    SaveLine(h, L"; 配置文件（UTF-8，前端保存后热加载，无需重启）");
    SaveLine(h, L"[general]");
    SaveInt(h, L"countdown", cfg->countdown);
    SaveInt(h, L"log", cfg->log_enable);
    SaveInt(h, L"pause_exit", cfg->pause_exit);

    SaveLine(h, L"[modules]");
    SaveInt(h, L"screenshot", cfg->module_screenshot);
    SaveInt(h, L"camouflage", cfg->module_camouflage);

    SaveLine(h, L"[gui]");
    SaveInt(h, L"hide_taskbar", cfg->default_hide_taskbar);
    SaveInt(h, L"block_screenshot", cfg->default_block_screenshot);
    SaveInt(h, L"webview_protect", cfg->webview_protect);
    SaveInt(h, L"hide_all_screenshot", cfg->hide_all_screenshot);
    SaveInt(h, L"hide_all_camouflage", cfg->hide_all_camouflage);

    SaveLine(h, L"[quick]");
    SaveList(h, L"quick", cfg->quick, MAX_QUICK, cfg->quick_count);

    SaveLine(h, L"[screenshot]");
    SaveList(h, L"whitelist", cfg->whitelist, MAX_WHITELIST, cfg->whitelist_count);

    SaveLine(h, L"[camouflage]");
    SaveInt(h, L"base_alpha", cfg->base_alpha);
    SaveInt(h, L"tint_alpha", cfg->tint_alpha);
    SaveInt(h, L"tint_enable", cfg->tint_enable);
    SaveInt(h, L"sample_gap", cfg->sample_gap);
    SaveInt(h, L"refresh_ms", cfg->camo_refresh_ms);

    SaveLine(h, L"[hotkeys]");
    SaveStr(h, L"screenshot_toggle", cfg->hk_screenshot.valid ? cfg->hk_screenshot.raw : L"");
    SaveStr(h, L"camouflage_toggle", cfg->hk_camouflage.valid ? cfg->hk_camouflage.raw : L"");
    SaveStr(h, L"target_repick", cfg->hk_repick.valid ? cfg->hk_repick.raw : L"");
    SaveStr(h, L"hide_all", cfg->hk_hide_all.valid ? cfg->hk_hide_all.raw : L"");

    CloseHandle(h);
    return TRUE;
}

int ConfigSetQuickList(Config* cfg, const wchar_t* csv) {
    SetNameList(cfg->quick, &cfg->quick_count, MAX_QUICK, csv);
    return cfg->quick_count;
}
