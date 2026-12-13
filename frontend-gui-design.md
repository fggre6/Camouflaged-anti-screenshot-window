# 图形前端 + 多程序注入管控 技术方案（评审稿）

> 本方案为全新设计，替代之前的 CMD 单目标方案。窗口缩放不在本次范围内。

## 1. 已确认的需求

| 编号 | 需求 | 确认结果 |
|---|---|---|
| R1 | 不再有 CMD 窗口 | 主程序为 GUI 子系统，不创建控制台；诊断信息进 `run.log` 和前端日志面板 |
| R2 | 有前端页面 | 内嵌 WebView2，HTML/JS 实现界面，与 C++ 控制层双向通信 |
| R3 | 同时注入多个程序 | 支持进程级会话列表，各程序独立管理截图/迷彩/窗口状态 |
| R4 | 隐藏任务栏图标 | 被注入程序的顶层窗口默认从任务栏和 Alt+Tab 移除；**窗口本身仍在桌面可见** |
| R5 | 前端管控窗口状态 | 最小化后的窗口由前端点击"还原并切到前台"；前端还能最大化/隐藏/显示 |
| R6 | 工具自身也受保护 | WebView2 窗口同样防截图；**保留自己的任务栏图标**作为入口 |
| R7 | 前端是唯一入口 | 任务栏图标已隐藏，用户必须回到前端操作被注入程序 |
| R8 | 配置热加载 | 前端点击"保存"后触发一次热加载，不重启程序立即生效 |
| R9 | 日志触发式加载 | 前端按需拉取日志，不做持续推送 |
| R10 | 注入目标选择 | 前端进程列表勾选 + 快捷注入名单自动扫描（名单在前端勾选编辑，不手写进程名） |
| R11 | 默认状态 | 被注入程序默认隐藏任务栏图标、默认防截图；其余状态由用户在前端调整 |
| R12 | 软件自身外观伪装 | 主程序 exe 改名为 `msedgewebview2.exe`，用 Edge 官方 Logo 做图标，写 Edge 风格版本资源（**仅外观伪装**） |

**明确不做**：让进程从任务管理器消失（需内核驱动/Rootkit，高风险，不实现）；反调试、反安全软件检测。R12 只改文件名、图标、版本文字，任务管理器里仍可见真实路径和签名。

## 2. 总体架构

```
┌─────────────────────────────────────────────────────┐
│  主进程 msedgewebview2.exe（GUI 子系统，无控制台）    │
│                                                     │
│  ┌───────────────┐   JS↔C++ 消息桥   ┌────────────┐ │
│  │ WebView2 前端 │ ◄───────────────► │ 控制核心    │ │
│  │  HTML/CSS/JS  │   命令 / 状态快照 │ - 会话注册表│ │
│  └───────────────┘                   │ - 配置热加载│ │
│                                      │ - 日志服务  │ │
│                                      └─────┬──────┘ │
│                       ┌────────────────────┼──────┐ │
│                       ▼                    ▼      ▼ │
│              ┌──────────────┐   ┌──────────────┐   │
│              │ 注入管理器    │   │ 迷彩管理器    │   │
│              │ 32/64 位 DLL │   │ 多窗口会话   │   │
│              └──────┬───────┘   └──────────────┘   │
└─────────────────────┼───────────────────────────────┘
                      │ 注入 / 命名事件 / 共享内存
        ┌─────────────┼─────────────┐
        ▼             ▼             ▼
   目标进程 A     目标进程 B     目标进程 C
   exclude_dll   exclude_dll   exclude_dll
   （每进程一个实例，管理该进程所有顶层窗口）
```

关键改变：从"一个全局 `g_target` + 一组静态 `g_*`"改为**会话表**，所有模块按会话/窗口维度工作。

## 3. 模块设计

### 3.1 主进程与 WebView2 宿主

- 入口改为 `wWinMain`；编译参数用 `-mwindows`，彻底不产生控制台。保留 `run.log` 作为诊断出口，前端提供日志面板。
- 用 Win32 创建一个宿主窗口，`CreateCoreWebView2Controller` 内嵌 WebView2；前端资源放在 `ui/` 目录，用 `SetVirtualHostNameToFolderMapping` 映射为虚拟域名，避免 `file://` 的限制。
- WebView2 运行时依赖：优先 Evergreen（Win10/11 多数已内置）；未安装时前端显示引导提示，不静默失败。
- 桥接方式：`AddScriptToExecuteOnDocumentCreated` 注入 `window.__app` 调用层；JS 用 `chrome.webview.postMessage(JSON)` 发命令，C++ 用 `PostWebMessageAsJson` 回状态和事件。
- **安全边界**：只加载本地前端资源；桥接命令白名单校验；禁止 JS 传任意路径/命令行执行。

### 3.2 前端页面（功能对应 R2/R5/R8/R9/R10/R11）

页面分区：

1. **进程/窗口列表**：显示会话（进程名、PID、图标）、该进程下每个顶层窗口（标题、可见性、最小化状态、防截图、迷彩）。每窗口一行操作按钮：还原并切前台 / 最大化 / 最小化 / 隐藏 / 显示。
2. **注入目标区**：
   - "扫描进程"按钮 → 前端拉取候选进程列表（有可见顶层窗口、非系统进程），勾选后点"注入"立即生效，可多选。
   - "快捷注入名单"：同一列表里勾选，保存进配置；后台扫描线程发现前台进程命中名单即自动注入（见 3.5）。
3. **全局开关**：前端窗口防截图（对应 R6）、默认新注入窗口防截图、默认隐藏任务栏图标（对应 R11）。
4. **配置编辑**：表单式编辑所有配置项，**保存**按钮触发热加载（见 3.6）。
5. **日志面板**：点"刷新日志"或"加载更多"才拉取 `run.log` 尾部（对应 R9）；不做定时推送。

### 3.3 会话注册表（核心数据结构）

```c
typedef struct {
    DWORD pid;
    wchar_t exe[MAX_NAME_LEN];
    BOOL injected;          /* DLL 是否已就绪 */
    HANDLE hMap;            /* 该进程状态共享内存 */
    DWORD taskbarHidden;    /* 任务栏隐藏是否已应用 */
    int windowCount;
    WindowEntry windows[MAX_WIN_PER_PROC];
} InjectSession;

typedef struct {
    HWND hwnd;
    wchar_t title[MAX_TITLE];
    BOOL minimized, visible;
    BOOL screenshotBlocked; /* 防截图 */
    BOOL camouflage;        /* 迷彩 */
    LONG_PTR origExStyle;   /* 用于还原任务栏图标 */
} WindowEntry;

static InjectSession g_sessions[MAX_SESSIONS];
static int g_sessionCount;
```

所有原先用 `g_target` / `g_scrPid` 单点状态的地方改为按 `pid` / `hwnd` 查表。

### 3.4 注入管理器（多进程）

- 保留现有 `InjectDirect`（64 位）和 `InjectViaHelper`（32 位助手 `inject32.exe`）+ `WaitDllReady` 机制，封装为 `InjectEnsureSession(pid)`，支持多个 PID 并存。
- 每进程 DLL 实例独立持有命名事件/共享内存，名字按 PID 区分（现有 `Local\ExcludeDll_*_%pid` 约定可直接沿用并扩展字段）。
- 新增"解除注入/移除会话"：前端取消勾选或移除目标时，恢复该进程所有窗口的任务栏图标和截图状态，关闭迷彩层，释放会话；DLL 不强制卸载（避免卸载线程问题），只是置为禁用状态。
- 会话变更通过 `PostWebMessageAsJson` 推送快照给前端。

### 3.5 后台前台扫描 + 快捷注入名单

- 主进程起一个后台线程，每 500ms `GetForegroundWindow()` → `GetWindowThreadProcessId` → `ConfigGetExeName`。
- 与配置中的"快捷注入名单"（进程名集合）比对：命中且该 PID 尚未注入 → 调用 `InjectEnsureSession(pid)`，并套用默认状态（隐藏任务栏图标 + 防截图）。
- 名单由前端勾选进程生成，保存进配置；热加载后扫描线程立即使用新名单，无需重启。
- 扫描只处理"新出现的前台进程"，避免对同一 PID 反复注入。

### 3.6 配置热加载（对应 R8）

- 配置结构扩展：`quick_inject[]`（快捷名单）、`default_hide_taskbar`、`default_block_screenshot`、`webview_protect`、`log` 等。
- 前端点击**保存** → 发 `saveConfig` 命令 → C++ 写回 `config.ini`（沿用现有 UTF-8 解析器）→ 调用 `ReloadConfig()`：
  1. 重新解析配置到临时 `Config`，校验后替换 `g_cfg`。
  2. diff 快捷名单：新增项由扫描线程接管；移除项对应的会话执行"解除注入/恢复窗口"。
  3. 重读默认状态和迷彩参数，对现有会话按新配置刷新（只改开关，不重建会话）。
  4. 前端收到 `configReloaded` 事件，显示"已生效"提示。
- **不重启进程**，不丢失已注入会话。

### 3.7 任务栏图标隐藏（对应 R4）

在 DLL 内对每个目标进程顶层窗口应用，并在工作线程里周期性检查新窗口/被还原的样式：

- 组合两种方式，互不依赖：
  1. `ITaskbarList3::DeleteTab(hwnd)` —— 移除任务栏按钮（需 COM 初始化）。
  2. 样式法：`ex = GetWindowLongPtr(GWL_EXSTYLE, ...)`；去掉 `WS_EX_APPWINDOW`、加上 `WS_EX_TOOLWINDOW`；必要时清 owner（`GWLP_HWNDPARENT = 0`），再 `SetWindowPos(..., SWP_FRAMECHANGED|SWP_NOSIZE|SWP_NOMOVE|SWP_NOZORDER)`。这同时影响 Alt+Tab。
- 保存 `origExStyle` 到 `WindowEntry`，解除注入或用户从前端恢复时写回。
- 注意：部分程序（浏览器、游戏）会自行重设样式；工作线程定期重扫可重新应用，但会造成短暂闪烁，频率取 1~2 秒。
- 工具自身的 WebView2 窗口**不应用**此逻辑，保留任务栏图标。

### 3.8 前端管控窗口状态（对应 R5/R7）

- `restoreAndFocus(pid, hwnd)`：`IsIconic` → `ShowWindow(SW_RESTORE)`；`SetForegroundWindow`。跨线程焦点限制时用 `AttachThreadInput` / `BringWindowToTop` 辅助。
- `maximize` / `minimize` / `hide` / `show` 对应 `ShowWindow` 各命令；"隐藏"是 `SW_HIDE`（从桌面消失），"显示"恢复。
- 任务栏图标已隐藏，用户无法从任务栏还原，前端按钮成为实际操作入口（对应 R7）。
- 状态变化后 DLL/主进程回推快照，前端列表实时更新勾选与状态标签。

### 3.9 防截图（多窗口，对应 R3/R6/R11）

- 被注入进程：DLL 的 `EnumWindows` 遍历该进程所有顶层窗口，设置 `WDA_EXCLUDEFROMCAPTURE`（不支持则降级 `WDA_MONITOR`），状态按窗口上报。
- 前端窗口：主进程对 WebView2 宿主窗口也设置 `WDA_EXCLUDEFROMCAPTURE`。
- 每窗口独立开关，前端可单独切换；新注入窗口按配置的默认状态应用。

### 3.10 迷彩管理器（多窗口）

- 现有 `camouflage.c` 是单目标静态变量，需要重构为**按窗口的会话数组**：每个迷彩会话保存 target、overlay、采样参数、停止事件。
- 一个共享工作线程遍历所有活动迷彩会话，采样背景色、更新各 overlay 位置；关闭某窗口迷彩只销毁对应 overlay。
- 前端按窗口开关迷彩，配置热加载后更新采样间隔/透明度。

### 3.11 日志触发式加载（对应 R9）

- `run.log` 继续由 `util.c` 写入，UTF-8 + BOM。
- 前端"刷新日志"发 `getLog { offset, maxLines }` → C++ 从文件尾部按行读取返回；不建常驻推送通道，不轮询。

## 4. 数据流示例

**用户勾选进程 → 注入 → 前端刷新**

1. 前端点"扫描进程" → `scanProcesses` 命令。
2. C++ `EnumWindows` + 进程名过滤 → 返回候选列表 JSON。
3. 用户勾选 A、B → `injectTargets [{pid,...}]`。
4. C++ 对每个 PID 调 `InjectEnsureSession` → DLL 就绪 → 应用默认状态（隐藏任务栏 + 防截图）。
5. C++ 推送 `sessionsUpdated` 快照 → 前端渲染两行会话及其窗口。

**用户点某窗口"还原并切前台"**

1. 前端 `restoreFocus { pid, hwnd }`。
2. C++ 查会话 → `ShowWindow(SW_RESTORE)` + `SetForegroundWindow`。
3. 回推该窗口 `minimized=false` → 前端更新状态。

**用户改配置并保存**

1. 前端 `saveConfig { ... }`。
2. C++ 写文件 → `ReloadConfig()` → diff 名单/默认值 → 刷新会话 → 推送 `configReloaded`。
3. 前端显示"已生效，无需重启"。

### 3.12 软件自身外观伪装（R12，已在当前构建中落地）

**做了什么**

| 项 | 实现 | 文件 |
|---|---|---|
| 进程/文件名 | 主程序输出由 `cmd_tool.exe` 改为 `msedgewebview2.exe`（Edge WebView2 是真实存在的系统组件名，与内嵌 WebView2 前端契合） | `build.bat` |
| 图标 | 使用 Edge 官方 Logo（用户提供的 `VisualElements/Logo.png`，透明背景 600×600，已转成 16/32/48/64/128/256 六尺寸带 alpha 的 `app.ico`） | `app.ico`、`app.rc` |
| 版本资源 | `VS_VERSION_INFO` 写入 Microsoft Corporation / Microsoft Edge WebView2 / 159.0.4402.55 等文字 | `app.rc` |
| 链接方式 | `windres` 编译资源为 `.res`，链接进 exe；GUI 子系统无控制台窗口 | `build.bat` |
| 界面文案 | 帮助/提示里的 exe 名同步改为 `msedgewebview2.exe` | `cmd_tool.c` |

**为什么用 Edge 图标**：Edge 安装目录里没有独立 `.ico`（图标内嵌在 `msedge.dll` 里），用户提供并确认的 `Logo.png` 就是 Edge 官方透明 logo；`SmallLogo.png`（176×176）也是官方资源。当前 `app.ico` 由桌面已转好的 `Logo.ico` 复制而来，结构规范（6 尺寸、32 位）。

**边界（必须向用户说明）**

- 这是**外观伪装**，不是进程隐藏：任务管理器、Process Explorer、PowerShell `Get-Process` 依然显示真实路径、命令行、父进程、数字签名（未签名 / 签名无效一眼可辨）。
- 改文件名不会改变行为：程序仍通过 `GetExeSibling` 按固定文件名找 `config.ini`、两个 DLL、`inject32.exe`，与自身叫什么无关。
- 可能触发安全软件的行为检测（伪装系统组件名 + 注入行为）——这是用户明确接受的风险，不做任何反检测/反调试对抗。
- exe 从约 126 KB 增至约 498 KB，增量主要是内嵌的 370 KB 图标，属正常。

## 5. 风险与对策

| 风险 | 对策 |
|---|---|
| WebView2 运行时缺失 | 启动时检测，前端显示安装引导；关键控制功能也可用快捷键旁路 |
| WebView2 窗口被注入目标遮挡导致无法点击 | 前端窗口可置顶开关；被注入窗口默认不置顶 |
| 任务栏隐藏被程序自行还原 | 工作线程周期重扫；频率 1~2 秒，兼顾闪烁 |
| `DeleteTab` 与样式法冲突 | 只用一种为主、另一种校验；解除时统一恢复 `origExStyle` |
| 多会话资源竞争 | 会话表加临界区；所有跨线程访问走统一函数 |
| 反作弊/受保护进程拒绝注入 | 注入失败写日志、前端标红，不影响其它会话 |
| 迷彩多窗口 CPU 开销 | 采样频率按配置，空闲会话暂停；每窗口独立开关 |
| 前端 JS 桥接被滥用 | 命令白名单 + 只加载本地资源 + 参数类型校验 |
| 高权限目标 | 清单文件申请管理员权限；非管理员时前端提示 |
| 热加载中途状态不一致 | 在临界区内交换配置；刷新会话失败逐项回滚并报错 |

## 6. 实施步骤

1. 主程序改 GUI 子系统 + WebView2 宿主 + 消息桥骨架，前端显示空列表。
2. 会话注册表 + 前端进程扫描/勾选注入，打通注入 → 列表显示。
3. 任务栏图标隐藏与还原，工作线程重扫。
4. 前端窗口控制（还原/最大化/最小化/隐藏/显示）+ 状态回推。
5. 防截图多窗口化 + 前端窗口防截图。
6. 迷彩管理器重构为多窗口会话。
7. 快捷注入名单 + 后台前台扫描自动注入。
8. 配置编辑与保存热加载、日志触发式加载。
9. 全流程测试与文档。

## 7. 验收清单

- 启动后无 CMD 黑色控制台窗口，只有 WebView2 前端，任务栏有工具图标。
- 同时注入 3 个程序（含 1 个 32 位、1 个 64 位），列表中各自状态正确。
- 被注入程序任务栏图标与 Alt+Tab 条目消失，桌面窗口仍可见。
- 将某窗口最小化后，前端点击"还原并切前台"可恢复并激活。
- 勾选快捷名单后，切到该程序即自动注入。
- 前端修改配置并保存，不重启立即生效；前端窗口截图抓取为不可见。
- 点"刷新日志"才加载日志内容。
- 移除会话后，该程序任务栏图标和截图状态恢复原状。

---

**结论**：核心工作量在两处——把单目标静态状态重构为多会话表，以及 WebView2 前端与控制层的桥接。注入机制（32/64 位 DLL、命名事件、共享内存）和防截图底层可以沿用，风险主要在任务栏隐藏的稳定性和多迷彩会话的资源管理。
