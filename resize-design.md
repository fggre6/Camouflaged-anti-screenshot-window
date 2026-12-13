# 被注入窗口「自定义缩放」技术方案（评审稿）

## 1. 需求与边界

- 目标：注入 DLL 生效后，目标进程内**每一个顶层程序窗口**都能由用户自由拖拽边缘改大小，即使程序原生把窗口做成了固定尺寸。
- 约束：不能改目标程序源码；沿用现有 `exclude_dll32.dll` / `exclude_dll64.dll` 注入架构；不破坏截图限制与光学迷彩两个模块。
- 关键事实：注入是按进程做的（见 `cmd_tool.c` 的 `ScreenshotEnsureInjected`），所以「每一个窗口」= 对该进程的顶层窗口逐个处理，并且要覆盖注入之后新创建的窗口。

## 2. 难点

1. 固定尺寸窗口通常有两个锁：样式里没有 `WS_THICKFRAME`（没有可拖的边框），以及 `WM_GETMINMAXINFO` 里把 `ptMinTrackSize` 和 `ptMaxTrackSize` 设成同一个值。
2. 程序可能自己处理 `WM_NCHITTEST`，把边框区域也报告成 `HTCLIENT`，导致拖不动。
3. 程序可能完全不处理 `WM_SIZE`：窗口变大了，里面的控件和内容不跟着变，留下空白或错乱。
4. GPU / DirectX / 游戏窗口可能只按固定后备缓冲绘制，简单放大窗口会出现拉伸、黑边，甚至停止绘制。
5. 新窗口在注入之后才创建，必须有自动发现机制。

## 3. 可选实现方式对比

| 方案 | 核心做法 | 内容是否重排 | 兼容性 | 复杂度 | 适用 |
|---|---|---|---|---|---|
| **A. 窗口子类化 + 样式改写**（推荐主方案） | DLL 内给目标窗口加 `WS_THICKFRAME`，挂钩窗口过程，改写 `WM_GETMINMAXINFO` / `WM_NCHITTEST`，必要时处理 `WM_SIZE` | 取决于程序自身；可补做子控件等比缩放 | 标准 Win32 / MFC / Qt / 多数桌面程序 | 中 | 绝大多数普通软件 |
| **B. 自绘拖拽 + SetWindowPos** | 不依赖系统 sizing 循环，自己识别边缘按下、捕获鼠标、拖动时 `SetWindowPos`；可给程序补发 `WM_SIZE` | 同 A | 无边框 / 自绘标题栏窗口 | 中高 | A 失效时的补充 |
| **C. 代理容器 + 镜像缩放** | 建一个自己的可缩放容器窗口，抓取原窗口画面拉伸绘制进去；输入按缩放比反向转发 | 不重排，整体缩放 | GPU / 游戏 / 完全无视 `WM_SIZE` 的程序 | 高 | 兜底 |
| **D. PrintWindow + StretchBlt** | C 的简化版，用 GDI 抓图拉伸 | 不重排 | GPU 窗口常黑屏 | 低 | 仅作 C 的低版本降级 |

**不建议**用跨进程 `SetParent` 把目标窗口塞进自己的容器：微软明确不推荐跨进程重父类，会破坏输入队列、激活和 Z 序，稳定性和 A/B/C 没法比。

## 4. 推荐架构：以 A 为主、B 补边、C 兜底

### 4.1 进程内窗口管理（在现有 DLL 里扩展）

复用 `exclude_dll.c` 已有的工作线程和 `EnumWindows` 扫描逻辑，把「每 1 秒重扫窗口设置截图限制」扩展为同时做缩放准备：

```
EnumWindows → 过滤：PID == 本进程 / IsWindowVisible / 无 Owner /
              非 WS_EX_TOOLWINDOW / 非 IsShellClass（沿用现有名单）
           → 对每个顶层窗口调用 MakeResizable(hwnd)
```

`MakeResizable` 做三件事：

1. 记录原始 `GWL_STYLE` / `GWLP_WNDPROC`，便于完全还原。
2. `SetWindowLongPtr(GWL_STYLE, style | WS_THICKFRAME | WS_MAXIMIZEBOX)`，然后 `SetWindowPos(hwnd, NULL, 0,0,0,0, SWP_NOSIZE|SWP_NOMOVE|SWP_NOZORDER|SWP_FRAMECHANGED)` 让样式立即生效。
3. 子类化窗口过程：优先 `SetWindowSubclass`（comctl32 v6，链式调用更干净，需 `-lcomctl32`），回退 `SetWindowLongPtr(GWLP_WNDPROC)` + `CallWindowProc`。

### 4.2 子类回调要处理的消息

- **`WM_GETMINMAXINFO`**：先调用原过程，再把 `ptMinTrackSize` 改为配置的下限（如 200×150），`ptMaxTrackSize` 放宽到虚拟桌面尺寸。这一步专门解固定尺寸对话框的锁。
- **`WM_NCHITTEST`**：先调用原过程；若返回 `HTCLIENT` 且光标落在窗口矩形边缘 `border` 像素内，改返回 `HTLEFT` / `HTRIGHT` / `HTTOP` / `HTBOTTOM` / 四个角，让系统进入标准尺寸循环。
- **`WM_SIZE`**：
  - 默认放行原过程——大多数 Win32/MFC 程序会在这里自己布局子控件。
  - 可选 `scale_children=1`：首次进入时快照各子窗口相对客户区的比例，之后按比例 `MoveWindow`。要设置重入标志防止递归。
  - 程序完全不处理 `WM_SIZE` 时，这一步只能保证「窗口框架变大」，内容空白问题要靠 C 方案。
- **`WM_PAINT` / `WM_ERASEBKGND`**：一般不用碰；若出现客户区残留，可在缩放结束后 `InvalidateRect` 一次。
- **`WM_NCDESTROY` / 显式关闭**：`RemoveWindowSubclass` 或恢复原 `GWLP_WNDPROC`，恢复原样式，避免卸载后留下后遗症。

伪代码（关键分支）：

```c
static LRESULT CALLBACK ResizeSubclass(HWND h, UINT msg, WPARAM wp, LPARAM lp, ...) {
    LRESULT r = DefSubclassProc(h, msg, wp, lp);   // 先让程序自己处理
    switch (msg) {
    case WM_GETMINMAXINFO: {
        MINMAXINFO* m = (MINMAXINFO*)lp;
        m->ptMinTrackSize.x = g_minW;  m->ptMinTrackSize.y = g_minH;
        m->ptMaxTrackSize.x = g_maxW;  m->ptMaxTrackSize.y = g_maxH;
        break;
    }
    case WM_NCHITTEST:
        if (r == HTCLIENT) {
            int edge = HitTestBorder(h, LOWORD(lp), HIWORD(lp), g_border);
            if (edge != HTNOWHERE) return edge;
        }
        break;
    case WM_SIZE:
        if (g_scaleChildren) ScaleChildren(h);
        break;
    case WM_NCDESTROY:
        RemoveWindowSubclass(h, ResizeSubclass, uIdSubclass);
        break;
    }
    return r;
}
```

### 4.3 新窗口自动发现（三选一，按顺序上）

1. **轮询 `EnumWindows`**（推荐先做）：沿用 DLL 工作线程已有的 1 秒扫描，发现未处理的窗口就 `MakeResizable`。实现最稳，延迟最多 1 秒。
2. **CBT Hook**：在目标进程 UI 线程装 `WH_CBT`，`HCBT_CREATEWND` 时立刻处理，延迟为零。
3. **IAT Hook `CreateWindowExW/A`**：最及时，但要改导入表、处理 32/64 位差异，也更容易被保护软件判定为篡改，放到最后。

### 4.4 B 方案：自绘拖拽（补无边框窗口）

对返回 `HTCLIENT` 且 `WS_THICKFRAME` 也不生效的自绘窗口：在子类里处理 `WM_LBUTTONDOWN`，判断是否在边缘；命中则 `SetCapture`，`WM_MOUSEMOVE` 中用 `SetWindowPos` 实时改尺寸，并按需向程序补发 `WM_SIZE`。注意鼠标捕获要在 `WM_LBUTTONUP` 里释放，且拖动期间屏蔽程序的移动逻辑。

### 4.5 C 方案：镜像缩放（兜底）

针对游戏、播放器、GPU 绘制窗口：

- 原窗口保持原生尺寸（藏到屏幕外或置于底层，可复用之前漫游模块验证过的 `PrintWindow` 抓图与输入转发思路，但那套代码已删除，需要重写一个精简版）。
- 用 **Windows Graphics Capture (WGC) + D3D11** 抓原窗口成纹理，在自己的可缩放容器窗口里拉伸呈现。WGC 从 Win10 1809 起可用，对硬件加速内容比 `PrintWindow` 可靠得多；DRM 保护内容仍抓不到。
- 容器窗口要自己处理拖拽缩放、焦点守卫，并把鼠标/键盘/滚轮按缩放比反向映射转发给原窗口（滚轮坐标必须是屏幕坐标，这是老代码踩过的坑）。
- 低版本系统可降级为 `PrintWindow` + `StretchBlt`，但要预期 GPU 窗口黑屏。

### 4.6 与现有模块的联动

- **截图限制**：`SetWindowDisplayAffinity` 与窗口尺寸无关，现有每秒重扫会持续生效；无需改 `exclude_dll.c` 的禁用逻辑。
- **光学迷彩**：`camouflage.c` 每 200ms 按目标矩形移动着色层，窗口缩放后自动跟随，无需改动。
- **若启用 C 方案**：容器窗口属于主进程，必须像以前的漫游查看窗一样设置 `WDA_EXCLUDEFROMCAPTURE`，否则缩放后的画面会被截屏泄露；同时把迷彩目标指向容器窗口。

### 4.7 配置设计

在 `config.ini` 增加 `[resize]` 段（源码里同步加 `Config` 字段、默认值与 `ClampConfig`）：

```ini
[resize]
enable=0                  ; 默认关，按需开启
mode=native               ; native=子类化原生缩放 | mirror=镜像缩放兜底
min_width=200
min_height=150
border=8                  ; 边缘命中厚度（像素）
lock_aspect=0             ; 锁定宽高比
scale_children=0          ; 子控件等比缩放（可能破坏某些程序布局）
whitelist=                ; 留空=所有进程；逗号分隔 exe 名
blacklist=explorer.exe,dwm.exe
resize_toggle=CTRL+ALT+Z
```

## 5. 风险与对策

| 风险 | 对策 |
|---|---|
| 反作弊 / 受保护进程拦截注入或子类化 | 维持白名单机制；失败时写日志并跳过该窗口，不影响其它窗口 |
| 程序自己还原窗口样式或摘掉子类 | 工作线程定期校验样式位与子类是否仍在，必要时重装；避免高频重装导致闪烁 |
| 跨进程重父类带来的输入、激活、Z 序问题 | 不用 `SetParent`；A/B 在目标进程内改，C 只用镜像容器 |
| 缩放后内容不重排 | `scale_children` 可选；仍不行的走 C 方案，明确告知用户这是「整体缩放」而非「重新布局」 |
| DPI / 多显示器坐标错位 | 主程序已有 `SetProcessDPIAware`；坐标换算用 `PhysicalToLogicalPointForPerMonitorDPI` 一类的 API |
| 子类回调里崩溃会拖垮目标进程 | 回调入口加 SEH 保护，异常时恢复原窗口过程并关闭本窗口的缩放功能 |
| DLL 卸载后残留改动 | 显式禁用时恢复原样式和窗口过程；`DLL_PROCESS_DETACH` 里只做资源释放，不做耗时 API 调用 |

## 6. 实施步骤（按里程碑）

1. 在 `exclude_dll.c` 加窗口枚举与子类化框架，先只做 `WS_THICKFRAME` + `WM_GETMINMAXINFO`，验证能拖出尺寸变化。
2. 加 `WM_NCHITTEST` 边缘命中，验证标准拖动体验。
3. 加新窗口轮询发现、样式/子类自检重装、卸载还原。
4. 加 `scale_children` 与配置项、快捷键、日志。
5. 实现 B 方案（自绘拖拽）覆盖自绘标题栏窗口。
6. 实现 C 方案（WGC + D3D11 镜像容器）覆盖游戏/GPU 窗口，并补输入转发与截图排除。
7. 文档与测试矩阵落地。

## 7. 验收测试矩阵

- 标准 Win32 对话框 / MFC 程序 / Qt 程序 / 浏览器 / DirectX 游戏各选一个。
- 检查：拖四边与四角、最小/最大尺寸限制、最大化/还原、子控件是否错位、多窗口同时生效、注入后新建窗口是否自动生效、退出后是否完全还原。
- 兼容性检查：与截图限制同时开启、与光学迷彩同时开启、32 位与 64 位目标进程各测一遍。

---

**结论**：先用 A 方案落地，能覆盖大多数「原生不支持缩放」的软件；B 和 C 作为补丁和兜底，按实际遇到的程序类型分阶段实现。不建议一上来就做镜像容器——它的输入转发、焦点守卫和黑屏问题都已经在被删除的漫游模块里暴露过，成本远高于直接改窗口本身。
