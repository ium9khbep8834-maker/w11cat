# Windows 11 原生开始菜单 Category 视图自定义管理 — 最终报告

> **文档状态（2026-12-30，v1.0.1）**：本文是 v1.0.0 之前的原始设计与验收记录，保留作为历史参考。文中“开机自启未实现计划任务”“待验证项”等表述已被后续版本取代；当前行为与安全边界以 [README](../README.md) 和 [docs/security-audit-report.md](security-audit-report.md) 为准。

日期：2026-12-27　目标机：Windows 11 Pro 26H2 build 26300.10251 x64
真实实现：`C:\Windows\SystemApps\MicrosoftWindows.Client.Core_cw5n1h2txyewy\StartMenu.dll`（2610.22004.400.0），宿主 `StartMenuExperienceHost.exe`

---

## 1. 结果概述

在不重写开始菜单、不替换原生卡片、不使用独立窗口的前提下，通过进程内 DLL 注入 + MinHook + C++/WinRT + 原生 ViewModel 工厂，实现了对原生 Category 视图的自定义管理：

- 右键原生分类卡片（磁贴 / 卡片标签 / 卡片空白）与自定义卡片 → 原生 `MenuFlyout` 自定义菜单
- 重命名分类、自定义分类图标（图片或内置 Segoe Fluent Icons 字形，以原生 XAML 徽标叠加在卡片右下角）
- 向分类添加应用、从分类移除应用、调整应用所属分类（子菜单列出全部分类）
- 新建全新自定义分类（经原生工厂创建 `AllAppsGroupViewModel`，由原生 `CategoryControl` 模板渲染）、删除自定义分类（应用回落原生分类）
- 数据持久化到 `%LOCALAPPDATA%\Win11StartCategoryStudio\config.json`，宿主重启 / 开始菜单重开后自动重放

所有编辑界面均为原生 `ContentDialog` / `MenuFlyout`；分类卡片始终是原生 `StartMenu.CategoryControl`，未做任何自绘替换。

---

## 2. 交付物

| 路径 | 说明 |
|---|---|
| `build\w11cat.dll` | 产品 DLL（687,104 字节，zig 0.15.2 编译） |
| `src\w11cat\w11cat.cpp` | 唯一产品源码（约 2000 行） |
| `tools\build_zig.ps1` | 当前可用构建脚本（zig） |
| `tools\build.ps1` | 原 MSVC 构建脚本（备用；本机 MSVC 工具链已不在） |
| `tools\inject.ps1` / `watch.ps1` / `cycle.ps1` | 注入 / 自动跟随注入 / 重启宿主并注入 |
| `tools\ui.ps1` / `shot.ps1` | UI 自动化（win/esc/click/rclick/move/type/ctrla/enter/tab/wheel）与截图 |
| `docs\research-log.md` | 逆向与实验全记录（含 exp1–exp5、符号表、RVA、方案对比） |
| `docs\final-report.md` | 本报告 |
| `research\logs\*.png`、`research\state\pause-20261227\` | 验证截图与暂停时现场快照 |
| `%LOCALAPPDATA%\Win11StartCategoryStudio\config.json` | 持久化配置（运行时数据，独立存储，不改系统文件） |
| `%LOCALAPPDATA%\Win11StartCategoryStudio\logs\w11cat.log` | 运行日志（>4MB 轮转 `.old`） |

---

## 3. 架构

```
┌─────────────────────────── StartMenuExperienceHost.exe ───────────────────────────┐
│                                                                                   │
│  w11cat.dll（注入）                                                                │
│  ┌─ 交互层 ────────────────────────────────────────────────────────────────────┐   │
│  │ Hook CategoryControl::OnContextRequested (0x11DDC0)  ← 磁贴右键             │   │
│  │ Hook StartBlendedFlexFrame::OnContextRequested (0x18FF24) ← 卡片背景/标签右键│   │
│  │   → ResolveHit（OriginalSource 向上 + DataContext 类名 + 接口 vtable 定位）  │   │
│  │   → ShowCardMenu：原生 MenuFlyout（移动子菜单/移除/重命名/图标/增删应用/…）  │   │
│  │   → 原生 ContentDialog：重命名、图标、添加应用、移除应用、新建、删除确认     │   │
│  └─────────────────────────────────────────────────────────────────────────────┘   │
│  ┌─ 数据引擎 ApplyPass（脏标记驱动，兜底每 4 tick≈2.6s）───────────────────────┐   │
│  │ m_allAppsList(0x472628) → CategorizedGroups(thunk 0x2D4150)                 │   │
│  │  原生组：按 EffectiveDest 计算期望应用列表 → SetGroupApps(get_Apps 0x0F8E00) │   │
│  │  自定义组：IAllAppsGroupViewModelFactory::CreateInstance(0x0F0770)          │   │
│  │           → Append 到 CategorizedGroups（原生 UI 自动渲染原生卡片）         │   │
│  └─────────────────────────────────────────────────────────────────────────────┘   │
│  ┌─ 视觉层 VisualPass（每 2 tick）────────────────────────────────────────────┐   │
│  │ Window::Current().Content() → 找 StartMenu.CategoryControl                  │   │
│  │ UpdateCard：改名(标签 TextBlock)、徽标(Border W11CatIconBadge, Row0/Z100)、 │   │
│  │            SyncCardItems(卡片 ItemsSource ← group.Apps 前 4 个 tile VM)     │   │
│  └─────────────────────────────────────────────────────────────────────────────┘   │
│  ┌─ 改名 Hook ────────────────────────────────────────────────────────────────┐   │
│  │ get_DisplayName (0x054460) / get_ZoomedOutDisplayName (0x0F9570)            │   │
│  │  自定义组返回自定义名；原生组返回 renames 覆盖值（HSTRING 正确释放）        │   │
│  └─────────────────────────────────────────────────────────────────────────────┘   │
│  调度：worker 线程 650ms → RunOnUiThread（WH_CALLWNDPROC + SendMessageTimeout）    │
│  存储：config.json（临时文件 + MoveFileEx 原子写）、w11cat.log（4MB 轮转）         │
└───────────────────────────────────────────────────────────────────────────────────┘
```

### 配置模型（config.json）

```json
{
  "version": 1,
  "customs": [ { "id": "c2026...", "name": "游戏收藏", "apps": ["Excel", "Game Bar"] } ],
  "renames": { "cat:13": "办公效率" },
  "icons":   { "cat:16": { "path": "D:\\...\\test-icon.png", "glyph": "" } },
  "appDest": { "Game Bar": "cat:13", "媒体播放器": "none" }
}
```

- key 规则：原生 `cat:<CategoryId>`（CategoryId 来自原生 `get_CategoryId`，不硬编码语言映射）；自定义 `custom:<id>`
- `appDest` 值为 `none` 表示从该分类移除（不属于任何分类）；删除自定义分类时自动清理其 `appDest`

---

## 4. 实验与验证记录

| 阶段 | 内容 | 结果 |
|---|---|---|
| exp1 | 注入 + UI 线程执行 + 视觉树探测 | 成功（578 节点视觉树） |
| exp2 | 右键事件拦截（5 个候选 Hook） | 成功，确定 `CategoryControl` / `StartBlendedFlexFrame` 两条路径 |
| exp3 | 原生数据模型读写（CategoryId / Apps / CategorizedGroups） | 成功，记录 RVA 与调用约定 |
| exp4 | 原生工厂 `CreateInstance` 创建自定义组 → Append → 原生渲染第 6 张卡片 | 成功（核心里程碑） |
| exp5 | 产品化 DLL：菜单/对话框/数据引擎/视觉层/持久化/同步 | 全部验证通过 |

关键截图证据（`research\logs\`）：
- `s45.png`：磁贴右键自定义菜单；`s50.png`：菜单（含"将「X」移动到"子菜单）
- `s52/s53.png`：图标对话框与路径输入；`s60.png`+`crop5.png`：图片徽标（紫色 W）位于卡片内右下角；`s61.png`：重启后保持
- `s63/s64.png`：移动到子菜单展开；`s66.png`：移动后卡片变化
- `s71.png`：ItemsSource 同步后各卡片正确；`s75.png`：删除自定义分类后剩 5 张原生卡片
- `s77.png`：运行时移除应用即时刷新（娱乐 3→2 磁贴）
- `s78.png`：原生卡片标签右键菜单
- `s80.png`：内置字形徽标（`\uE7FC`）
- `s81.png`：成品 `build\w11cat.dll` 注入后最终状态

崩溃检查：最近 40 分钟 Application 事件 1000 无新增；仅开发过程中出现过 1 次（已修复：args 未解引用）。

---

## 5. 验收标准对照

| # | 验收标准 | 状态 | 证据 |
|---|---|---|---|
| 1 | 原生开始菜单完整保留 | ✅ | 未替换任何系统 UI；注入/不注入时原生界面一致（s79/s81） |
| 2 | 原生分类卡片未被替换/自绘 | ✅ | 所有卡片均为原生 `CategoryControl` + 原生 `AllAppsGroupViewModel`（exp4/exp5） |
| 3 | 可右键进入编辑 | ✅ | 磁贴（s45/s50）、卡片标签（s78）、卡片空白/自定义空卡片（s72）均弹原生 `MenuFlyout` |
| 4 | 可创建自定义分类 | ✅ | `ShowNewCategoryDialog` → 工厂创建 → Append → 原生卡片渲染（t4 s36；z6 流程复验） |
| 5 | 可改名、改图标 | ✅ | 改名 `cat:13→办公效率`（s81）；图片徽标（s60/crop5）与内置字形徽标（s80） |
| 6 | 可管理分类应用 | ✅ | 添加应用（t4 s39-s41）、移除应用（自定义内/原生内，s77）、移动到其他分类（s66） |
| 7 | 可持久化 | ✅ | `config.json` 原子写；重启宿主后 `[cfg] loaded` 重放（s42/s61/s79） |
| 8 | 开始菜单重启后仍有效 | ✅ | 多次 `cycle.ps1` 重启宿主并重新注入，状态恢复（s61/s79/s81） |
| 9 | 原生动画/交互无明显损坏 | ✅ | 未改原生模板/布局；仅叠加徽标 Border（IsHitTestVisible=false）与改标签文字；菜单/对话框为原生控件；短时运行无崩溃 |
| 10 | Windows 更新兼容有明确方案 | ✅ | 见第 6 节（签名校验 + 集中 RVA + 失败降级 + 版本探测） |

---

## 6. Windows 更新兼容方案

1. **集中 RVA 表 + 字节签名校验**：`ResolveFunctions()` 对每个 RVA 校验 8 字节函数头（`SigCheck`）；不匹配仅记 `[hook] signature mismatch: …`，不安装该 Hook，不崩溃、不调用错误地址。
2. **降级运行**：部分 Hook 缺失时其余功能继续工作（例如 `get_DisplayName` 失配则改名仍由 VisualPass 标签生效）。
3. **工厂 vtable 校验**：`DllGetActivationFactory("StartMenu.AllAppsGroupViewModel")` 后校验 `vt[6]-base == 0x0F0770`，失配则禁用自定义分类创建并记日志。
4. **不修改系统文件**：全部改动在进程内与用户配置目录；DLL 未注入时开始菜单 100% 原生。
5. **更新后处理流程**：更新后首启若 `StartMenu.dll` 版本变化 → 日志出现 signature mismatch → 用 `tools\symdb.py` / `tools\disasm.py` 按符号/特征重新定位 RVA → 更新 RVA 表 → 重编译。所有 RVA 均集中在 `w11cat.cpp` 顶部宏，改动面最小。
6. **可安全卸载**：导出 `W11Cat_Uninstall()`（`MH_DisableHook` + `MH_Uninitialize`）；杀掉宿主或结束 watcher 即恢复原生。

---

## 7. 使用说明

### 安装 / 启动注入

```powershell
# 方式一：单次注入当前宿主
powershell -ExecutionPolicy Bypass -File tools\inject.ps1 -DllPath build\w11cat.dll
# 方式二：后台 watcher 自动跟随宿主重建（开机后启动一次即可）
powershell -ExecutionPolicy Bypass -File tools\watch.ps1 -DllPath build\w11cat.dll
# 开发调试：重启宿主 + 注入 + 打开开始菜单
powershell -ExecutionPolicy Bypass -File tools\cycle.ps1 -DllPath build\w11cat.dll
```

> 注（历史记录）：v1.0.0 起开机自启已改由 `tools/install.ps1` 注册当前用户计划任务 `w11cat`（登录 45 秒后启动无窗口注入器 `w11cat-watch.exe`，每 3 分钟自检），不再使用启动项里的 `watch.ps1`；详见 README。

### 右键菜单

| 场景 | 菜单项 |
|---|---|
| 磁贴右键 | 分类：X / 将「应用」移动到 ▸（列出全部分类）/ 将「应用」从此分类移除 / 重命名分类… / 自定义图标… / 添加应用… / 移除应用… / 删除分类…（仅自定义）/ 新建分类… |
| 卡片标签/空白/自定义卡片右键 | 分类：X / 重命名分类… / 自定义图标… / 添加应用… / 移除应用… / 删除分类…（仅自定义）/ 新建分类… |

- **重命名**：原生对话框输入新名 → `renames[key]`，原生组经 `get_DisplayName` Hook 同步。
- **自定义图标**：可填图片路径（PNG/JPG/ICO/BMP，WIC 解码）或从"内置符号"下拉选择 Segoe Fluent Icons 字形；徽标显示在卡片内部右下角（22×22 圆角深灰底）。
- **添加应用**：勾选当前分类之外的应用 → 加入该分类（从原分类移出）。
- **移除应用**：对自定义分类，应用回到原生分类；对原生分类，应用置为 `none`（不属于任何分类）。
- **新建分类**：输入名称 → 原生工厂创建空分类卡片。
- **删除分类**：确认后移除自定义组，应用自动回落原生分类。

### 卸载

```powershell
# 停止 watcher，结束宿主（或等其自然退出），删除配置目录
Remove-Item "$env:LOCALAPPDATA\Win11StartCategoryStudio" -Recurse -Force
```

### 构建（zig 工具链）

```powershell
powershell -ExecutionPolicy Bypass -File tools\build_zig.ps1 -OutName w11cat
```

说明：`D:\VS2022BT` MSVC 工具链在本轮已不存在，改用 `C:\zig\zig.exe`（0.15.2）：
`-target x86_64-windows-gnu -std=c++20 -O2 -shared -fms-extensions` + SDK 22621 `cppwinrt` 头 + `build\zinc\__chrono\system_clock.h`（libc++ system_clock 改为 100ns 以匹配 cppwinrt 假设）+ `build\zlib\libuuid.a` + `build\zobj\*.obj`（MinHook 源码以 zig cc 重编）。产物与 MSVC 版行为一致（已实测）。

### Windhawk 打包说明（未实测，本机未安装 Windhawk）

若需以 Windhawk Mod 分发，可按如下映射（Windhawk 内部同样使用 MinHook 与 `Wh_SetFunctionHook`，但 Windhawk 要求 Mod 源码为 C++ 并由其加载器编译）：

1. `mod.json`：`{ "id": "win11-start-category-studio", "name": "Windows 11 Start Category Studio", "version": "1.0.0", "author": "...", "description": "...", "include": ["w11cat.cpp"] }`
2. 入口 `BOOL Wh_ModInit()`：用 `Wh_FindSymbol`/符号地址定位 `StartMenu.dll` 各 RVA（Windhawk 的 `Wh_GetFunctionAddress` 需要符号；无符号时仍用 `GetModuleHandleW(L"StartMenu.dll")+RVA` + 字节签名校验，逻辑与现 DLL 相同），把 `MH_CreateHook` 替换为 `Wh_SetFunctionHook`；`ShowCardMenu` 等 UI 代码不变（需把 `Window::Current()` 相关调用放在 Windhawk 提供的 UI 线程调度里，或继续用 WH_CALLWNDPROC 方案）。
3. 配置路径改为 `%LOCALAPPDATA%\Win11StartCategoryStudio\config.json`（与现 DLL 共用）。
4. 限制：Windhawk Mod 运行在 `StartMenuExperienceHost.exe` 内，与现 DLL 完全同构，但 Windhawk 的符号解析器对 `StartMenu.dll` 无公开符号，需保留 RVA 表；未在本机验证编译/加载。

---

## 8. 已知限制与未验证项

- **拖拽**：未实现。已定位候选函数 `CategoryControl::OnTileDragStarting`（0x11F9B0）/`OnTileDropCompleted`（0x11FD60），但未逆向其参数与行为；"调整应用所属分类"通过右键"移动到"子菜单完成。
- **Windhawk 打包**：仅给出映射方案，未实际编译加载。
- **长期稳定性**：仅在单次会话（约 40 分钟、多次宿主重启）内验证无崩溃；未做 24h 浸泡测试。
- **`移除应用…` 对话框**：代码已实现（CheckBox 列表 + 确认），本轮通过菜单项"将「X」从此分类移除"验证了移除逻辑，对话框 UI 路径未逐项点击验证。
- **`添加应用…` 对话框**：t4 版本验证过（s39/s40/s41），zig 重编后未重复走对话框路径（逻辑未改）。
- **`新建分类…` 对话框**：t4 版本验证过（s36），zig 重编后通过数据引擎创建路径复验（s71 流程）。
- **字形 ComboBox UI**：字形徽标通过直接写 config 的 `glyph` 字段验证（s80）；对话框内 ComboBox 选择路径未实测（点击 ComboBox 时曾导致开始菜单关闭）。
- **卡片槽位与原生重建（已修复视觉回归）**：经实测，分类卡片的 `ItemsSource` 并不是 `group.Apps` 的简单投影，而是原生计算出的「预览槽位」：最多 4 个槽位，应用超出时第 4 个元素是一个嵌套的 `IObservableVector<StartMenu.IAllAppsItemViewModel>`（模板据此渲染「多余应用堆叠」小方块），带套件的分类还会混入 `AllAppsSuiteTileViewModel`。旧实现无条件把槽位重建成「前 4 个磁贴」，因此抹掉了堆叠与套件。现在的实现：配置未改动归属的分组完全不碰 `ItemsSource`；改动过的分组只补必要槽位并复用原生堆叠集合对象。自建 `IObservableVector<Object>` 因参数化 IID 不同，原生模板不会渲染成堆叠（已实测），故不可用。原生在开始菜单重新展开时仍会按自己的数据重建一次，扩展在约 0.3 秒内补回（巡检 250ms）；曾尝试 Hook `UpdateCategoryGroupsAsync` 的协程 Resume（RVA 0x2D15D0）与 `InitializeGroupsInternalAsync` 的 lambda（RVA 0x2C2038），但在本机多次展开/等待中均未触发，故未保留这两个 Hook，避免留下无效改动。
- **右键菜单（本轮重构）**：磁贴右键不再被扩展拦截 —— 原生菜单（固定到“开始”屏幕 / 以管理员身份运行 / 打开文件位置 / 固定到任务栏 / 卸载 / 最近…）照常弹出，由 Hook `CreateMenuFlyout`（RVA 0x213560）在原生构建完成时追加两个顶层二级菜单：「将「应用」移动到」（分类平铺）与「w11cat 分类管理」。`CategoryControl::OnContextRequested`（0x11DDC0）与 `UniversalTileContainer::OnContextRequested`（0x1F0310，分类展开面板）分别登记右键上下文（应用名 → 当前分类）；`AllAppsControl::OnContextRequested`（0xE4BF0）已 Hook 但本机实测展开面板不走它（未触发，保留兼容）。卡片空白处右键仍用扩展自建 MenuFlyout（重命名/图标/增删应用/新建删除分类）；「全部」网格空白处或标题栏右键弹出「新建分类…」（`FrameCtx_Hook` 未命中时回溯到 GridView+SemanticZoom 判定区域）。自建 MenuFlyout 用 `ShowAt(target, FlyoutShowOptions)` 并从 Dispatcher 排队弹出。
- **点击分类标签改为改名（本轮新增）**：Hook `CategoryControl::SeeAllButtonTapped`（RVA 0x1213B0）：点击/触摸卡片下方名称文字不再调用原生 `OnCategoryOpened` 展开分类，而是 `args.Handled(true)` + `PostUi(ShowRenameDialog(key))` 直接弹出「重命名分类」对话框；`SeeAllButtonClicked`（0x121340）不 Hook，键盘回车仍走原生展开。为保留「展开分类」鼠标入口，卡片右键菜单（`AppendCategoryActions` 的卡片级分支）新增「打开分类」项：由 `CategoryControl::OnContextRequested`（0x11DDC0）/ `SeeAllButtonTapped` / `OnApplyTemplate`（0x11D01C）记录 `key -> CategoryControl 实现对象 this`，并以 `[impl+8]` 内部 XAML 对象登记 `g_implByInner` 供 Frame 路径反查；点击时经 `KeyFromCategoryImpl` 校验（VirtualQuery 可读 + vtable 属 Xaml/StartMenu 模块 + DataContext 解析 key 一致）后直接调用原生 `OnCategoryOpened(impl)`（RVA 0x11DC6C）。实测：直接传 XAML 接口指针会崩宿主（ABI 指针 ≠ 实现对象 this）；`AutomationPeer.Invoke` 不触发原生 Click 故弃用；同一开始菜单进程内、识别到 impl 后「打开分类」可用，识别不到时不显示该项。已实测验证：点标签弹改名对话框（改「高效工作」→「办公效率」生效、未展开分类）、卡片空白右键菜单含「打开分类」且点击后原生展开面板出现、宿主不崩。
- **移动应用不退出分类 + 开机自启（本轮新增）**：① 展开分类内右键磁贴「将「应用」移动到」后不再被踢回卡片视图 —— 根因是 `SetGroupApps` 原来清空 `group.Apps` 再重填，集合瞬时为空导致原生收起展开页；改为增量 diff（删多余项 + 逐位置补齐），集合任何时刻非空。实测移出 Excel 后仍停留在「高效工作」展开视图。② 重启后不生效的根因：登录瞬间 `powershell.exe -WindowStyle Hidden` 启动后即被系统终结（计划任务 `LastTaskResult=0xC000013A`，`watch.log` 无当天任何记录，宿主 3 秒后才启动），且无复活机制。修复为原生无窗口注入器 `w11cat-watch.exe`（zig `-Wl,--subsystem,windows`，PE subsystem=2，计划任务直接运行、不拉起 PowerShell），登录触发器延迟 45 秒，另加 Daily + 每 3 分钟 Repetition 触发器做周期自检（实测 `AtLogOn` 上的 Repetition 不会真正触发），注入器内置单实例 mutex、Toolhelp 快照重试、同 pid 5 秒节流、失败 30 秒退避。实测：宿主重启后被自动补注入、注入器被杀后在下个 3 分钟边界自动复活。
- **「新建分类」右键范围 + 资源占用（本轮新增）**：① 原来 `IsInCategoryArea` 用「祖先同时有 GridView 与 SemanticZoom」判定，导致「已固定」「最近使用」等所有空白处都弹「新建分类」。最终实现（第 11 节修正后）：祖先 GridView 的 `Items[0]` 必须与原生 `CategorizedGroups[0]` 是同一对象，**且**源元素到该 GridView 的链路上不能经过 `ContentControl`（项容器）——整个开始菜单内容区共享同一个 GridView（832×736），「已固定/最近使用」的标题与空白都落在项容器内，只有「全部」卡片间隙/右侧/行间空白直接命中 GridView 模板面板（中间失败尝试：`AllAppsControl` 不是 XAML 类名、`ItemsSource` 被原生包装、网格矩形判定无区分度）。实测：「全部」卡片间隙/右侧/行间空白弹新建分类；「已固定」标题/空白/图标间隙、「最近使用」空白/文件项、展开的分类面板空白均保持原生行为。② 资源测试（4 核，菜单打开静止 30s）：未注入宿主 CPU 0.01%/WS 159.5MB；注入后优化前 0.25%/172MB + 注入器 0.378%；优化后 0.098%/160.4MB + 注入器 0.182%，菜单收起时 0.078%。优化内容：注入器轮询 300→800ms 且用「pid+进程创建时间」缓存避免重复模块快照；视觉巡检用「前台窗口是否属于本进程」判断菜单可见性（`IsWindowVisible` 对 UWP CoreWindow 恒为 true），收起时降到每 2 秒一次。
- **新建分类对话框细节（本轮新增）**：① 名称输入改为灰色占位符 `PlaceholderText("我的分类")`，不再预填真文字；空输入点「创建」自动用「我的分类」，重名自动加序号（实测日志 `[cfg] CreateCustom '我的分类'`）。② 对话框灰色遮罩：原生 `SmokeLayerBackground`（Popup 里的 Rectangle）铺满整个窗口 1680×1002，比开始菜单亚克力面板（`AcrylicBorder` 423,124 834×866 圆角 8）大一圈且方角，露出灰色方角。`ConstrainSmokeLayer()` 在 `ShowAsync()` 返回后立即执行（加载回调与 Tick 兜底），实测点击后 45ms 内完成收缩，无方形闪烁；遮罩边界与面板完全一致（x 423..1256、y 124..988）。
- **对话框跟随开始菜单收起（本轮新增）**：打开对话框后点击桌面或其它窗口，对话框随开始菜单动画一起收起并结束会话，不会滞后停留，重开开始菜单也不残留。实现为事件驱动可见性（`CoreWindow.VisibilityChanged` + 窗口/CoreWindow `Activated` 的 `Deactivated`）+ 对话框打开期间 UI 线程 30ms `DispatcherTimer` 检查 `IsStartMenuForeground()`（本进程或 `SearchHost.exe` 视为开始菜单前台，文件选择器打开时不误关），`Tick` 中另有 `!g_menuVisible` 兜底；全部在 UI 线程执行，不再跨线程调度（曾因此致宿主崩溃）。实测点击桌面后 ~70ms 开始淡出、~122ms 消失。本地调试接口（文件通道）只存在于 `F:\w11cat-debug` 调试版，不进入正式源码与发布包。
- **多显示器 / 缩放 / 不同语言**：未测试；应用名匹配按显示名，重名应用（如多个同名快捷方式）可能冲突。
- **原生 `AllApps` 视图（非 Category 视图）**：未修改，保持原生。
