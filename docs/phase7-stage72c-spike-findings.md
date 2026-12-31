# 阶段 7.2-C spike-1 面板结构实测记录（只读诊断，未改生产代码）

- 目的：在写注入层/导航之前，用真实日志确认"展开的分类面板"的视觉树结构、命中元素与关键锚点。
- 方式：在开发版 DLL 中临时加 `[spike]` 诊断日志（`FrameCtx_Hook` 命中时转储视觉子树）＋一个临时的 `Tick` 哨兵文件触发（`ExpandCategoryByKey`）。**诊断代码与哨兵触发均已回退，未进入提交**；测试后本机已还原官方 1.1.0。
- 环境：Windows 11 Build 26300 / StartMenu.dll 2610.22004.400.0 / 100% DPI。

## 1. 实测证据（`%LOCALAPPDATA%\w11cat\logs\w11cat.log`，保留在日志中）

### 1.1 根级卡片的视觉结构（对照组）
```
[20:45:46.316] [spike] frame up-chain: StartMenu.CategoryControl <- ContentPresenter <- Grid <- GridViewItem <- ItemsWrapGrid <- ...
[20:45:46.316] [spike] frame d0 StartMenu.CategoryControl ItemsSource=IObservableVector`1<Object> items=4 tpl=0
```
→ 根级卡片是 `StartMenu.CategoryControl`，其 `ItemsSource` 是该分类的组集合（4 个预览项），无 ItemTemplate。

### 1.2 自定义分类展开面板（右键卡片→打开分类，`ExpandCategoryByKey` 成功：`[expand] OnCategoryOpened key=custom:c2026123014521578000 impl=00000237BCE2DDA0`）

在面板空白处右键：
```
[20:46:27.003] [ctx] univtile src=... class=Windows.UI.Xaml.Controls.Grid app=''
[20:46:27.003] [ctx] frame hit=1 key='custom:c2026123014521578000' app='' card=000002378F3D95F0
[20:46:27.003] [spike] frame up-chain: Grid <- Border <- ScrollViewer <- Border <- GridView <- Grid <- Grid <- StartMenu.UniversalTileContainer <- ...
[20:46:27.003] [spike] frame d0 Grid
[20:46:27.003] [spike] frame d1 ScrollContentPresenter / Grid / Grid / Grid / Border
[20:46:27.003] [spike] frame d2 ItemsPresenter / ScrollBar / ScrollBar
[20:46:27.003] [spike] frame d3 ContentControl / ItemsWrapGrid / ContentControl
```
→ 面板由 `StartMenu.UniversalTileContainer` 承载；命中元素 `Grid`（DataContext = 当前分类 `AllAppsGroupViewModel`，故 `ResolveHit` 直接命中并给出 `custom:…`）；内部是 `ScrollViewer → ItemsPresenter → ItemsWrapGrid`。

### 1.3 原生分类展开面板（`cat:0` 其他；由哨兵 `ExpandCategoryByKey("cat:0")` 展开成功）

在面板内容右缘（非磁贴位置）右键：
```
[20:55:24.402] [ctx] frame hit=1 key='cat:0' app='' card=000002DF1E18CE40
[20:55:24.402] [spike] frame up-chain: ItemsWrapGrid <- ItemsPresenter <- ScrollContentPresenter <- Grid <- Border <- ScrollViewer <- Border <- GridView <- Grid <- Grid
[20:55:24.402] [spike] frame d0 ItemsWrapGrid
[20:55:24.402] [spike] frame d1 GridViewItem ...（每项：Border > Grid > ContentPresenter > Grid > TextBlock='Andows' 等）
```
→ 与自定义分类面板**同一套骨架**：`Grid > Grid > GridView > Border > ScrollViewer > Border > Grid(DataContext=组 VM) > ScrollContentPresenter > ItemsPresenter > ItemsWrapGrid`。命中元素既可能是内层 `Grid`（1.2）也可能是 `ItemsWrapGrid`（1.3），但都带当前分类的组 VM DataContext。

### 1.4 面板边界与命中范围（重要）
- 面板"空白角落/边距"并不总是可命中：在面板外缘 `(1027,731)` 右键落到面板外：
```
[20:54:57.514] [ctx] blank-area ignored (not AllApps) chain=Border < Grid < StartMenu.FolderModal < Grid < StartMenu.StartHome
[20:54:57.514] [ctx] frame hit=0 key='' app='' card=0000000000000000
```
→ 面板底色本身在边距处不做命中测试，事件穿透到 `StartMenu.FolderModal`（开始菜单的模态层）。**这解释了"为什么有的空白处能弹菜单、有的边角不能"**：只有落在 `GridView/ItemsPresenter` 覆盖区域内的空白才会得到 `hit=1`。
- 面板在 1680×1050 下的位置（两例一致）：约 x 617–1063、y 370–753（宽约 446、高约 380），标题居中在上方（"娱乐" / "其他"）。

### 1.5 其他实测
- 由菜单项激活（键盘 ↓/Enter 或 悬停+点击）可稳定触发 `[menu] item clicked`，但焦点会记忆上次激活项，自动化的坐标/按键定位不能依赖固定序号。
- 宿主重启后若未经过"右键卡片"上下文，`g_ccImplByKey` 里的旧 `impl` 指针可能已指向别的卡片，`ExpandCategoryByKey` 会走 `impl stale … dropped` 分支（本次哨兵即遇到：`[expand] impl stale (key=custom:…44700, impl now='cat:0'), dropped`）。正常用户路径（右键卡片 → 打开分类）会在弹出菜单前 `RecordCcImpl`，因此不受影响；但该分支提示：**面板导航所需的"当前节点上下文"不能依赖 `g_ccImplByKey`**。

## 2. 对 7.2-C 设计的结论修正

| 问题 | 结论 |
|---|---|
| 面板锚点 | 面板内容根 = `GridView` 所在的两个 `Grid` 之一（含 `ScrollViewer` 的内容网格）；实际可注入位置：`ScrollViewer` 的父级 `Border`/`Grid` 内、`GridView` 之前插入横向卡片容器。 |
| 当前分类 key | 展开时由 `ResolveHit`（组 VM DataContext）给出 = **打开面板时的分类**（rootKey）。进入子分类后该 DOM 不变，因此**必须由 w11cat 的导航状态给出 currentKey**（这正是任务书 P0-1 要求的"当前打开视图对应的稳定分类身份"）。 |
| 空白处右键可达性 | 只有落在 `GridView/ItemsPresenter` 区域的空白才触发 `hit=1`；边距/圆角处落到 `FolderModal`（无菜单）。若希望整块面板空白都能新建子分类，需要额外覆盖层把命中区域扩到面板全幅——这属于注入层职责，且要保证不挡磁贴。 |
| 应用磁贴右键 | 面板内磁贴走 `AllAppsCtx_Hook`/`UnivTileCtx_Hook` → `HandleGridCtx` → `ResolveTileAppName` → `EffectiveDestByName` → `ArmNativeMenuCtx` → 原生菜单 + `CreateMenuFlyout_Hook`。该链路对"当前组是哪个分类"不敏感（按应用名解析归属），**只要磁贴仍是原生渲染、且 `EffectiveDestByName` 返回当前归属，深层同样成立**——因此 C2 的修复重点在"进入子分类后磁贴必须仍是原生渲染的原生 tile"，而不是另写应用菜单。 |
| 目录 | 本次 spike 未改动任何生产源码，未新增提交；诊断代码与哨兵已全部回退（`git checkout -- src/w11cat/w11cat.cpp src/w11cat/watch/expected_dll_hash.h`），分支 HEAD 仍为 `b8e4d39`。 |

## 3. 下一步（C1–C5 尚未开始编码）

1. **C1（父级上下文）**：引入 `PanelNav`（`rootKey` + `stack<key>`，纯 view 状态，数据仍以 `category_tree` 为准）；所有"当前分类"相关入口（空白右键/子分类卡片右键/新建子分类对话框/添加应用/移除应用/移动到）统一从 `PanelNav.current()` 取；`ResolveHit` 只用于判断"是否点在当前面板内容上"，不再作为父级来源。≥2 层时必须用 `stack.back()`。
2. **C2（深层应用右键）**：A1（`ItemsSource` 换为子分类隐藏组 `Apps`，仍是原生 tile 对象）→ 原生右键链路天然生效；若 A1 经 spike-3 验证不可行，则 A2 需保证磁贴对象仍为 `g_appVms` 的原生 tile VM。另需在 `HandleGridCtx` 中加一条：当源元素位于 w11cat 注入层时不要误登记为分类右键。
3. **C3/C4（卡片呈现与导航）**：注入层容器 + 卡片元素 + 「‹」返回；锚点用 §2 结论；`ItemsWrapGrid`/`GridView` 结构差异做容错查找（`GridView` 或 `ItemsWrapGrid` 任一命中均可）。
4. **C5**：回归 + 多层级实机矩阵（A→A1→A11→A111→A12、B→B1）×（创建/进入/返回/空白右键/卡片右键/应用右键/移动/重开/重启）。

> 说明：本文件是 spike-1 的记录与设计修正，不代表 7.2-C 的任何 P0 已修复；C1–C5 的代码与验收均未完成。
