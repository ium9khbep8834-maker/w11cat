# 阶段 7.2-C 实施记录（C1–C4 已落地，C5 部分）

- 分支 `feature/nested-categories-right-click`，提交：`7256a9d`（PanelNav 模块+50 项测试）、`82dae0d`（面板层/导航/上下文接入）。
- 基线 `5f32a049…` 未变；master / 标签 / 归档分支 / 发布包未触碰；测试后本机已还原官方 v1.1.0。

## 1. 实现要点

### C1 父级上下文
- `w11cat.cpp` 接入 `PanelNav g_nav`：`ExpandCategoryByKey` 成功后 `PanelNavStart(key)`；`CommitChange` 后 `PanelNavReconcile`（删除/移动/重命名按真实 parent 链重建）；面板关闭（`CoreWindow.VisibilityChanged=false` → `Tick` 检测 `!g_menuVisible`）→ `PanelNavReset`。
- 面板内空白右键：`FrameCtx_Hook` 命中 `g_nav.rootKey` 且导航已深入时，改用 `PanelNavCurrent(g_nav)`（日志 `[ctx] panel blank: NavCurrent <root> -> <cur>`）。
- 菜单「新建子分类…」：打开菜单时捕获 `PanelMenuCtx{key, gen}`，回调经 `ResolveCreateSubParent` 校验——导航上下文绑定（key==current）时要求 `gen` 未变且仍为当前；卡片显式目标时校验 key 存在；过期/无效一律拒绝并记日志，绝不回退根级。

### C2 深层应用右键
- 进入子分类后磁贴仍为原生 tile（`ItemsSource` 切到子分类隐藏组 `Apps`），原生右键链路不变：`univtile → ResolveTileAppName → EffectiveDestByName → ArmNativeMenuCtx → 原生菜单 + CreateMenuFlyout_Hook`。实测二级/三级均输出正确的 `app` 与 `key=当前子分类`。

### C3/C4 面板层与导航
- 锚点发现 `FindPanelLayerInfo`：遍历 `StartMenu.UniversalTileContainer` 子树，取 DataContext 匹配 rootKey 的 `GridView`（其父 `Grid` 为注入 host），按标题文本匹配标题 `TextBlock`。
- 注入层：`StackPanel`（横向居中置顶）内含单个 `‹` 返回按钮（`E72B`，仅 `canBack` 时可见）+ 子分类卡片行；将原生 `GridView` 的 `Margin.Top` 下推 `kCardRowH=152` 让出卡片行；关闭/重置时完整还原。
- 卡片：120×120 圆角白卡 + 2×2 槽位（仅该子分类**直接**应用的首字符字形，最多 4 个，不递归孙级）+ 名称（单行省略）；`Tapped` 进入子级，`ContextRequested` 复用 `ShowCardMenu(childKey)`。
- 进入：`PanelNavPush(childKey)` + 交换原生 `GridView.ItemsSource` 为子分类隐藏组 `Apps`（首次切换前保存原 ItemsSource）；标题改当前分类名；卡片行重建。
- 返回：`PanelNavBack()` + 重新应用（回到 root 时恢复原 ItemsSource）。
- 清理：`PanelLayerDetachUi` 还原 ItemsSource/Margin/标题文本并移除注入层；`ResetRuntimeStateForInit` 一并重置。
- 关键修复：进入/返回后的视觉更新经 `PostUi` 延迟到输入事件之后执行——此前在 `Tapped` 处理器内同步改 `ItemsSource` 导致 `StartMenuExperienceHost` 在 `Windows.UI.Xaml.dll` 访问冲突崩溃（事件日志 0xc0000005 @23:36:31），延迟后不再崩溃。
- 配置变更后 `PanelLayerMarkDirty` 置脏，`Tick` 刷新当前面板（新建子分类立即可见）。

## 2. 实机验证（Win11 26300，开发版 DLL 临时部署，均见 `%LOCALAPPDATA%\w11cat\logs\w11cat.log` 与 `build/ui/72..84*.png`）

测试树（写入 v3 配置，测试前配置已备份/还原）：`ai → 游戏(g1) → Steam2(g2)`；`娱乐`。

| 场景 | 结果 | 证据 |
|---|---|---|
| 打开 ai 面板 | 锚点发现、层附着、1 张卡片「游戏」(glyphs=1) | 23:41:08 日志、`72-crop.png` |
| 点击「游戏」进入二级 | depth=2、ItemsSource 切换、标题=游戏、出现「←」、卡片「Steam2」(U)、原生磁贴 Game Bar 系统 | 23:41:20、`75-crop.png` |
| 进入三级 Steam2 | depth=3、卡片 0、canBack=1、返回按钮可见、磁贴 UU远程 | 23:44:19、`77-crop.png` |
| 返回二级/一级 | `back -> custom:g1 depth=2`；`back -> …ai depth=1` + `items restored to root source`、canBack=0 | 23:48:39/42 |
| 二级空白右键 | `panel blank: NavCurrent …4700 -> custom:g1`，菜单表头「分类：游戏」 | `79-blank-menu-depth2.png` |
| 二级创建子分类 | 菜单「新建子分类…」输入 SubX → `CreateCustom 'SubX' … parent=custom:g1`；磁盘 `config.json`：`SubX.parent=custom:g1`；面板刷新 cards=2（Steam2/SubX） | 23:45:14 日志、`82-crop.png` |
| 二级应用右键 | `app='Game Bar'` → `native menu += w11cat submenus app='Game Bar' key=custom:g1`，原生菜单项完整 | 23:45:28、`81-app-rclick-depth2.png` |
| 三级应用右键 | `app='UU远程'` → `key=custom:g2` | 23:48:25、`83-app-rclick-depth3.png` |
| 关闭面板清理 | `VisibilityChanged visible=0` → `[nav] layer detached` → `[nav] panel closed -> nav reset` | 23:49:12 |

## 3. 自动化测试（`tests/run_tests.ps1` 实跑，EXITCODE=0）

UNIT 536（484→486 基线 + 50 PanelNav）/ SECURITY 43 / RELEASE_TRUST 37 / WATCHER 4 / BOOTSTRAP 42 / INSTALL 417 / LIFECYCLE PASS / ALL_TESTS_PASSED。旧测试无删除；`config_store` 版本断言在 7.1 已随 schema v3 更新。

## 4. 已知限制 / 未覆盖

- 卡片 2×2 槽位使用应用名首字符作为默认图标方案（原生应用图标 API 不可达）；仅直属应用，不递归。
- 返回按钮在无子卡片时居中（有卡片时位于卡片行左侧）。
- 面板边距/圆角处空白不属于面板命中区（spike-1 已知）；未扩大命中范围，因此右键需落在面板内容区。
- 「移动到」目标/「移除应用/恢复系统原分类」的菜单命令执行复用既有代码（key 语义已核对），未在实机逐项点验；删除/移动后的导航栈重建仅有单元测试覆盖。
- 未跑 100 次开关循环；未在宿主/Explorer 重启后重复面板导航（宿主重启后为全新首次附着路径）。
- 嵌套卡片的深/浅文本截断与原生视觉像素级对照未逐一比对。
