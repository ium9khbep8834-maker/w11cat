# 技术可行性分析（阶段 7.2-B，原型对应实现路线）

> 本阶段不写生产代码、不构建/部署 DLL。以下结论均基于对 `src/w11cat/w11cat.cpp`、`src/w11cat/storage/config_store.*`、`model/category_tree.*`、`ui/category_card_sync.*`、`model/card_layout.*` 的阅读，以及 2026-12-31 实机日志（`%LOCALAPPDATA%\w11cat\logs\w11cat.log`）与截图 `build/ui/33-expanded.png`、`34-expanded-rclick.png`。

## 1. 已确认可复用的机制（现状代码，不改）

| 机制 | 位置 | 结论 |
|---|---|---|
| 分类卡片/面板空白处右键 → 当前分类 key | `FrameCtx_Hook` → `ResolveHit`（`w11cat.cpp`） | 已实测：在展开面板空白处右键，日志 `[ctx] frame hit=1 key='cat:16' app='' card=…`，随后走 `ShowCardMenu(key)` 弹出「分类：娱乐」菜单（截图 34）。`ResolveHit` 逻辑：从源元素向上 ≤80 层，取 `FrameworkElement.DataContext` 为 `StartMenu.AllAppsGroupViewModel` 的元素 → `g_customPtrToKey`（自定义组）或 `g_getCategoryId`（原生组）→ key。**父级判定无需新增全局状态。** |
| 菜单构建 | `AppendCategoryActions` | 7.2 已加入「新建子分类…」「移动到 ▸（带路径目标、根目录）」，卡片与面板空白右键盘均走同一函数，天然一致。 |
| 子分类创建与持久化 | `ShowNewCategoryDialog(parentKey)` → `CreateCustomUnder` → schema v3 | 7.1/7.2 已实现并在开发版实测：`parent="custom:…"` 正确落盘，根网格不泄漏。 |
| 嵌套节点仍然"活着" | `ApplyPass`：所有 custom 都 `CreateGroup` 成原生 `AllAppsGroupViewModel`；仅 `parent==""` 才 `vec.Append` 到根向量 | 7.2 已实现"隐藏组"：嵌套组对象保留在 `g_customGroups`/`g_customPtrToKey`，参与应用观测与 `SetGroupApps` 同步。实测日志 `created hidden custom group 'Sub1' …`。**这是"子分类内部的应用可被管理"的数据基础——隐藏组本身就是原生 group VM，其 `Apps` 集合与根级组同型。** |
| 组内应用同步 | `SetGroupApps` 增量 diff（不清空重建），保留非磁贴不透明项 | 复用，不改。 |
| 卡片/磁贴右键原生菜单 | `ArmNativeMenuCtx` + `CreateMenuFlyout_Hook` | 复用，不改。应用事件路径按 `ResolveTileAppName` + `EffectiveDestByName` 解析，天然适配任意层级（应用归属即当前所在子分类 key）。 |
| 面板关闭/宿主事件 | `InstallWindowEventsOnce` 里的 `CoreWindow.VisibilityChanged`（`g_evCoreVisibility`）与 `Tick` 的 `menu visible` 轮询 | 可用于"面板隐藏 → 清理注入层与导航状态"，不需要新 hook。 |

## 2. 拟采用的实现路线（阶段 7.2-C 才落地）

### 2.1 面板内卡片呈现（不碰 `Apps` 集合，绝不重犯 `0x80004002` 实验）

- **不**向父组的 `Apps` 向量追加任何对象（该实验已验证失败并回退）。
- 改为**视觉层就地注入**：在原生展开面板的内容元素（即 `ResolveHit` 命中的 `hi.card`，其 `DataContext` 为当前分类 group VM）内部，插入一个 w11cat 自有的容器元素（如 `StackPanel`/`Grid`，透明背景），位置在原生磁贴 `ItemsControl` 之前、同一滚动宿主内，使子分类卡片行成为面板网格的第一行并随内容一起滚动。
- 子分类卡片元素：`Border`（`CornerRadius` 对齐原生卡片）+ 2×2 缩略 + 名称 `TextBlock`。视觉 token（圆角、底色、边框、字号）在 spike 中优先从原生 `CategoryControl` 实例读取；读不到时退化为与 26H2 一致的内置常量。**不新增任何类/色/布局体系。**
- 注入层生命周期（全部在 UI 线程，复用既有 `PostUi` 调度）：
  - 创建：首次需要在某面板显示卡片行时创建；按"面板元素身份 + 当前节点 key"记忆，避免重复注入（元素已带 w11cat 标记则跳过）。
  - 更新：数据变更（`CommitChange`/`Tick`）时按当前节点重新计算直属子分类列表（`ChildKeysOf`）并增量重建卡片；节点/父级变化时重算。
  - 移除：面板关闭（`CoreWindow.VisibilityChanged` 不可见 / `Tick` 判定 menu invisible 持续）→ 移除注入层、清空导航状态；面板元素被原生重建（宿主重绘 / StartMenu 重启）→ 旧元素失联即整体丢弃重建。
  - 为宿主重启提供恢复：DLL 随宿主重新注入，状态天然为空，首次展开面板时重建。
- 风险缓冲：注入层所有 API 调用包 try/catch，任何一步失败只记日志并跳过（退化为当前 v1.1.0 行为，不影响原生界面）。

### 2.2 面板内导航（同一面板切换内容）

- 导航状态（**仅 view 状态**，不是数据源）：`{ rootKey（打开面板时的分类 key）, stack<vector<key>>（从 root 到当前节点，含 root） }`；数据一律来自 `Config`/`category_tree`，每次操作后按 key 重新解析名称/子节点/成员，不缓存分类数据副本。
- 进入子分类（点击卡片）：
  - `stack.push_back(childKey)`；标题文本改为当前节点名；
  - 内容切换的**首选方案 A1**：把面板原生 `ItemsControl` 的 `ItemsSource` 临时换成子分类隐藏组的 `Apps`（原生工厂创建的同型集合，`SetGroupApps` 后续变更会原地更新，磁贴随数据刷新）；返回/关闭时恢复为打开面板时保存的原 `ItemsSource` 引用。
  - **备选 A2**（A1 若被证实不可行）：在注入层内自建 `ItemsControl` 并克隆原生 `ItemTemplate`/`ItemContainerStyle`/`ItemsPanel`，`ItemsSource` 指向子分类 `Apps` 集合或 `g_appVms` 顺序列表。
- 返回：注入层在面板左上角绘制单个轻量「‹」按钮（仅 `stack.size() ≥ 2` 时可见），点击 `stack.pop_back()` 并重新应用（切回父节点内容/标题；回到 root 时恢复原生 ItemsSource 并隐藏按钮）。
- 关闭面板（点击外部/菜单隐藏）：清空状态；再次打开同一分类从该分类根视图开始。

### 2.3 事件处理（哪些复用，哪些新增）

| 事件 | 现有链路 | 7.2-C 需要做什么 |
|---|---|---|
| 根网格空白右键 | `FrameCtx_Hook` → `!hit && IsInAllAppsArea` → `ShowBlankAreaMenu` | 不动 |
| 展开面板空白右键（root 节点） | `FrameCtx_Hook` → `ResolveHit` 命中当前分类 → `ShowCardMenu(key)` | 不动（菜单已含「新建子分类…」） |
| 展开面板空白右键（已在子分类视图，注入层为源） | 现状：`ResolveHit` 失败（注入元素无原生 group VM DataContext）→ 原生兜底（无操作） | **新增一个分支**：`FrameCtx_Hook` 检测源元素位于 w11cat 注入层（元素→注入层映射表）→ 用 view 状态 `currentKey` 弹 `ShowCardMenu` 并 `args.Handled(true)` |
| 子分类卡片右键 | — | 卡片元素自身 `ContextRequested` → `ShowCardMenu(childKey)`（复用同一菜单） |
| 子分类卡片左键 | — | 卡片 `Click`/`Tapped` → 进入 §2.2 |
| 面板内应用磁贴右键（root 或子分类内） | `AllAppsCtx_Hook`/`UnivTileCtx_Hook` → `HandleGridCtx` → `ResolveTileAppName` + `EffectiveDestByName` → 原生菜单 + `CreateMenuFlyout_Hook` 追加 | 复用；A1 下磁贴来自子分类 `Apps`，`EffectiveDestByName` 返回子分类 key，语义正确 |
| 「‹」返回 | — | 按钮 `Click` → `stack.pop_back()` |
| 面板隐藏/关闭 | `CoreWindow.VisibilityChanged`、`Tick` menu visible | 复用现有事件做清理（不新增 hook） |

不重写整个右键系统；只新增"注入层元素识别"一个分支与注入层内几个元素级处理器。

## 3. 稳定边界

- 不修改：`rva_table.h`、Hook 集合与 `InstallHooks`、MinHook、注入流程、`w11cat-watch`、安装/升级/回滚/卸载逻辑、`bootstrap`/签名、`card_layout`、`category_card_sync` 的同步算法、`AppRegistry` 观测规则。
- 不新增 RVA、不新增 Hook 点；只用公开 XAML API 与既有钩子线程（UI 线程 `PostUi`）。
- 如 7.2-C spike 发现必须新 Hook/新 RVA 才能完成（例如面板的创建事件没有可用入口），将单独列出证据申请批准，不擅自实施。

## 4. 已知风险与验证清单（7.2-C 的 spike 顺序）

| 编号 | 风险/未知 | 验证方式 | 失败后的退路 |
|---|---|---|---|
| R1 | 面板内容元素（`hi.card`）的类名、其内部结构（滚动宿主/ItemsControl/标题 TextBlock）未记录 | spike-1：仅在 `FrameCtx_Hook` 命中面板时打印 `hi.card` 类名并遍历记录子孙结构（日志；不注入） | 找到稳定锚点前不注入；换锚点（如面板 XAML 根） |
| R2 | 子分类卡片"2×2 应用预览图标"的图标来源：原生磁贴 VM 的图标属性不在已知接口内；`image_loader` 只支持自定义图标路径 | spike-2：确认能否从原生 tile VM 或 XAML 元素取得 `ImageSource`（如实时渲染/可视化画笔） | 退路：卡片显示"子分类名 + 应用数/子分类数"的纯文字缩略（需用户确认外观变化） |
| R3 | A1 的 `ItemsSource` 切换是否被原生覆写/破坏动画或选中态 | spike-3：切换后观察 5 秒 + 触发一次 `ApplyPass`，确认磁贴仍正确、右键仍可用；返回后恢复 | 退到 A2（自建 ItemsControl 克隆模板） |
| R4 | 注入层命中测试与滚动冲突：面板空白处右键需要注入层可命中，但不能挡住磁贴点击/滚轮 | spike-4：`Background=null` 容器 + 仅卡片/按钮可命中；空白处右键由容器事件补获，滚轮与磁贴点击做实测 | 调整容器层级/事件路由（`AddHandler(...handledEventsToo)`) |
| R5 | 视觉 token 取自何处 | spike-5：从原生 `CategoryControl` 读取 `CornerRadius`/`Background`/字号；读不到用常量 | 常量需用户认可与原生一致 |
| R6 | 面板关闭时未恢复 ItemsSource/标题 | 关闭路径统一走清理函数（菜单隐藏 + 失去可见性双触发，幂等） | 清理失败则强制重建宿主注入（`StartMenuExperienceHost` 重启后自然恢复） |
| R7 | 宿主/开始菜单重建后注入层失联 | 元素映射表按 `WeakRef` 语义校验，`Tick` 发现失效即整体重建 | 退化到原版行为 |
| R8 | 多级进入后面板空白右键/磁贴右键归属 | 实机逐层日志核对 `key` 与当前节点一致 | 若 A1 下 `FrameCtx`/`UnivTileCtx` 的上下文无法正确解析，回到 A2 或显式注入层映射 |

## 5. 7.2-C 的范围（本阶段不做，待评审通过后另行任务书）

1. spike R1→R5 日志验证（无 UI 变更，只加诊断日志）。
2. 注入层实现（卡片行 + 返回按钮）+ 事件分支。
3. A1/A2 导航实现与清理。
4. 单元测试不变（纯逻辑已在 7.1 覆盖）；新增实机验证清单：多层创建/进入/返回、移动到其他父级、删除、应用移动、宿主重启、Explorer 重启。
5. 全部现有测试保持通过（基线：UNIT 486 等）。
