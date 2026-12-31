# w11cat 阶段 4：分类卡片槽位修复与核心 DLL 分层治理

- 阶段 3 基线提交：`4affc9952e8d3f7aa361e5664926532e67a1ce78`
- 目标分支：`master`
- 本文件按子阶段记录：P0 分类卡片空白槽位/嵌套项目排列修复 → 核心 DLL 分层拆分。每项改动独立提交、单独构建/测试/实机冒烟。

## 一、P0：分类卡片空白槽位与嵌套项目排列异常

### 1.1 问题描述与复现分类

用户截图反馈：

- 「开发人员工具」卡片出现较大空白区域；
- 「其他」卡片出现空白位置（右下角堆叠/嵌套槽缺失或未正常填充）；
- 「娱乐」卡片出现未正常填充的磁贴位置；
- 「ai」卡片也出现类似问题；
- 部分分类仍正常；打开「娱乐」分类后内部项目显示正常，内部存在带子标签的嵌套项目（如 Game Bar、Steam 文件夹）。

本机复现分类（Windows 11 26300 / StartMenu.dll 2610.22004.400.0，当前用户配置 `ai` 6 应用、`娱乐` 1 应用）：

- 脏卡片（有应用被移入/移出自定义分类）：`开发人员工具`（原生项 6 个：3 普通 + 3 嵌套，移出 ChatGPT 后期望普通应用 2）、`其他`（27 项：23 普通 + 4 嵌套，移出 DeepSeek 后 18 普通）、`娱乐`（5 项：4 普通 + 1 嵌套，移出网易云音乐后 3 普通）。
- 未改动的原生卡片 `高效工作`、`实用程序与工具` 显示正常（保留原生预览槽位）。

### 1.2 真实根因（代码追踪 + 实机诊断）

对运行中的开始菜单对象做诊断（临时日志后已替换为生产计数日志），确认：

1. **原生 `group.Apps` 中混有两类对象**：
   - `StartMenu.AllAppsTileViewModel`：普通应用磁贴（可被 AppRegistry/配置管理）；
   - `StartMenu.AllAppsSuiteViewModel`：嵌套项目（套件/文件夹/组合项，如 Game Bar 的「系统」子项、Steam 文件夹）。诊断计数：`高效工作 9 普通+1 嵌套`、`开发人员工具 3+3`、`其他 23+4`、`实用程序与工具 11+2`、`娱乐 4+1`。
2. **卡片预览 ItemsSource 不是 `group.Apps` 的投影，而是原生预览槽位**：
   - 最多 4 个顶层槽位；普通磁贴为 `StartMenu.AllAppsTileViewModel`；
   - 嵌套项目在预览中为 `StartMenu.AllAppsSuiteTileViewModel`（套件/文件夹磁贴，如 `Steam`、`PyCharm`、`Documentation for Desktop Apps`），**不是 `group.Apps` 里的 `AllAppsSuiteViewModel` 本身**；
   - 有效项 >4 时第 4 槽是原生嵌套集合 `Windows.Foundation.Collections.IObservableVector`1<StartMenu.IAllAppsItemViewModel>`（模板渲染为 4 小图标堆叠/文件夹板），其内部最多 4 个预览项，可包含 SuiteTile。
3. **旧实现的具体缺陷**（共同解释所有空白现象）：
   - `IsTileClass` 只认 `AllAppsTileViewModel` / `AllAppsSuiteTileViewModel`，不认 `group.Apps` 实际出现的 `AllAppsSuiteViewModel`，因此快照与期望列表把嵌套项整体排除；
   - `SetGroupApps(..., keepFolders=true)` 把非磁贴项统一收集后放在**最前**，再拼接期望应用，改变原有「嵌套项与普通应用交错」顺序；
   - `SyncCardItems` 用普通应用 AppId 列表重建卡片 ItemsSource，只复用原生嵌套堆叠集合对象，**丢弃所有 `AllAppsSuiteTileViewModel` 直接槽位**（嵌套项在卡片上消失），且槽位数只按普通应用数量计算；
   - 原生嵌套堆叠对象的内容从未更新，移动应用后堆叠内仍是旧项目（可能重复显示已升为直接槽位的应用，或缺失新移入项目）；
   - 结果：含嵌套项的脏卡片有效显示项减少、槽位不紧凑 → 出现空白槽位；堆叠/嵌套显示与实际期望不一致。
4. 非根因：
   - 并非 AppRegistry 身份或 CategoryModel 计算错误（快照/期望日志与应用归属正确）；
   - 并非图标加载失败：旧实现把嵌套项整项过滤，剩余普通应用图标正常；`Documentation for Desktop Apps` 的白色文档图标是真实套件磁贴图标；
   - 并非 overflow stack 完全失效：>4 的未改动原生卡片堆叠正常；问题在脏卡片重建时未把嵌套项计入有效项、未更新堆叠内容。

### 1.3 涉及对象类型与数据链路

- 数据采集：`ApplyPass` 遍历原生分类 `get_Apps` → 原始项 = `AllAppsTileViewModel`（普通，进入 AppRegistry）+ `AllAppsSuiteViewModel`（嵌套，保留为不透明项，不进入 AppRegistry/配置名称键）。
- 分组同步：`SetGroupApps` 读取原分组项（普通 → AppId；嵌套 → 不透明句柄），用共享纯规则合并期望 AppId 与嵌套项位置，再增量 diff 写回 `group.Apps`（不整体清空，避免展开分类被收起）。
- 卡片预览：`SyncCardItems` 展开当前卡片 ItemsSource 顶层项与原生堆叠内部项为有效序列（普通 → AppId，SuiteTile/嵌套 → 不透明项），按共享纯规则生成紧凑槽位与堆叠内容，复用原生堆叠对象身份并重写其内部项，再 diff 更新顶层 ItemsSource（无变化不重写）。
- 未改动分类（`g_dirtyKeys` 不含）仍完全不碰 ItemsSource，原生行为保留。

### 1.4 修复方案与槽位计算

新增纯模型模块 `src/w11cat/model/card_layout.{h,cpp}`（WinRT-free，可离线单测）：

- `MergeDesiredItems(current, desiredTiles)`：
  - 普通磁贴按期望 AppId 顺序输出（去重、忽略 0）；
  - 当前序列中不再期望的普通磁贴移除（应用移出）；
  - 嵌套项（Suite/文件夹等不透明项）按原序列中「位于它之前的保留磁贴数量」为间隔保留，保持相对顺序与位置，不拆散、不扁平化；
  - 新移入的普通磁贴按期望顺序补入。
- `PlanCardLayout(current, desiredTiles, hasOverflowStack)`：
  - 有效项数 N = 普通磁贴（期望）+ 嵌套项的合并结果；
  - N ≤ 4：顶层槽位 = N 项，不使用堆叠；
  - N > 4 且有可复用原生堆叠对象：顶层 = 前 3 项 + 堆叠对象（第 4 槽）；堆叠内部 = 第 4..7 项（最多 4 项）；
  - N > 4 但无可用堆叠对象：退化为前 4 项（不伪造堆叠集合；自建集合原生模板不认，历史已验证会崩溃）。
- `w11cat.cpp` 接入：
  - `SetGroupApps` 不再把嵌套项挪到最前，改用 `MergeDesiredItems` 保持嵌套项相对位置；未登记的磁贴对象保留为不透明项而不是静默丢弃；增量 diff 算法保持不变。
  - `SyncCardItems` 使用 `PlanCardLayout`；新增原生堆叠对象按卡片键缓存（`g_cardStackCache`，`ResetRuntimeStateForInit` 清空），N 降到 ≤4 后再次增长时仍可复用同一原生堆叠对象；通过原生堆叠对象自身的 `IVector<IInspectable>` 接口同步重写内部项，失败时记录日志并保留旧内容；普通磁贴若无法映射 AppId 则明确计数并丢弃（不占空白槽）。
  - 诊断日志（变化时才输出，不刷屏、无隐私信息）：
    - `[apply] native cat=%d '%ls' items=%u apps=%u nested=%u`
    - `[apply] group %p synced -> %d items (%u apps, %u nested) (diff)`
    - `[card] sync key=%ls top=%u nested=%u overflow=%d overflowItems=%u (desired=%u...)`
- 普通应用与嵌套项目处理差异：普通应用由 AppRegistry/配置决定归属与顺序；嵌套项目（SuiteViewModel / SuiteTileViewModel）保持原生语义与对象身份，不映射为 AppId、不参与配置移动、不改变内部成员。
- overflow stack 兼容：继续复用原生嵌套集合对象身份（不自行创建）；内部 4 个预览项随期望列表重写；顶层第 4 槽为同一对象；N≤4 时从顶层移除但保留缓存。

### 1.5 修改文件（P0）

| 文件 | 修改 |
|---|---|
| `src/w11cat/model/card_layout.h/.cpp`（新增） | 纯合并/槽位布局规则与常量 |
| `src/w11cat/w11cat.cpp` | `SetGroupApps` 顺序保持合并；`SyncCardItems` 重写 + 堆叠缓存/重写；`ApplyPass` 变化时输出原始/应用/嵌套计数；`ResetRuntimeStateForInit` 清理缓存；移除临时诊断代码 |
| `tools/build_zig.ps1` | 正式 DLL 源列表加入 `model/card_layout.cpp` |
| `tests/run_tests.ps1` | 单测编译列表加入 `model/card_layout.cpp` |
| `tests/unit_tests.cpp` | 新增 `TestCardLayout`（24 项断言） |
| `src/w11cat/watch/expected_dll_hash.h` | 构建脚本随新 DLL 自动更新（watcher 重建，注入逻辑/ABI 未改） |

### 1.6 自动化测试

`TestCardLayout` 覆盖：仅普通应用顺序/4 槽/无堆叠；5 项与 9 项溢出堆叠及 4 项上限；无堆叠对象退化为 4 磁贴；嵌套位于首/中/尾；多嵌套项与顺序；嵌套计入槽位与进入堆叠；移除/添加嵌套项后紧凑与补位；移出/移入应用与嵌套共存；期望顺序与去重/非法 AppId；未登记磁贴丢弃；≤4 有效项取消堆叠；空输入；分组合并幂等与嵌套顺序保持。

完整套件（阶段 4 P0 提交时实跑）：

- `UNIT_TESTS pass=357 fail=0`（阶段 3 为 333，新增 24）
- `SECURITY_TESTS pass=43 fail=0`
- `WATCHER_TESTS pass=4 fail=0`
- `BOOTSTRAP_TESTS pass=6 fail=0`
- `INSTALL_TESTS pass=407 fail=0`
- `LIFECYCLE_TEST PASS cycles=3 immediate=1`
- `ALL_TESTS_PASSED`（退出码 0）

构建（P0 提交时）：

- `ZIG_BUILD_OK F:\win11cat\build\w11cat.dll (843264 bytes)`，SHA-256 `b0356e5ddc3282b8eda73e35c512b0b6a030bd53357a28e2a03227e44b9aafea`
- `WATCH_BUILD_OK F:\win11cat\build\w11cat-watch.exe (439808 bytes)`，SHA-256 由构建脚本同步更新（watcher 仅嵌入哈希变化）。
- `tools/verify_release.ps1` 仍因阶段边界未更新 `dist/` 而存在 1 项预期失败（watcher 内嵌新哈希 vs 旧 dist），未伪造旧发布哈希。

### 1.7 Windows 11 实机验证（P0）

环境：Windows 11 build 26300，StartMenu.dll 2610.22004.400.0，非管理员会话；使用本地临时包（新 DLL/watcher 哈希匹配，位于忽略的 `build/`），安装前备份配置，配置副本保存在 `build/s4_config_json_backup.json`。

保存的实机证据（未提交，位于忽略的本地 `build/`，避免提交含桌面/会话内容的截图）：

- 修复前同一配置卡片截图：`build/s4_base_stage3_wait.png`（及初次加载过渡态 `build/s4_base_stage3.png`）
- 修复后卡片截图：`build/s4_fixed3.png`（放大 `build/s4_fixed3_zoom.png`）
- 打开「娱乐」分类内部展示：`build/s4_ent_expanded2.png`（放大 `build/s4_ent_expanded_zoom.png`）
- 点击内部 Steam 嵌套文件夹：`build/s4_steam_click.png`（显示 Steam / Steam Support Center 子项）
- 移动 DeepSeek 出 ai 后卡片：`build/s4_after_move.png`（日志见 `%LOCALAPPDATA%\w11cat\logs\w11cat.log`）
- 修复前/后对比（同一分类）：

| 分类 | 修复前 | 修复后 |
|---|---|---|
| 开发人员工具 | 2 个普通磁贴 + 下方大片空白（3 个 Suite 嵌套项被丢弃） | 4 槽紧凑：PyCharm 套件磁贴、VS Code、Documentation 文档套件磁贴、堆叠（WebStorm/屏幕键盘/终端等 3 项），无空白 |
| 其他 | 3 磁贴 + 第 4 槽堆叠缺失/空（且堆叠内容为旧列表） | 4 槽紧凑：A、计算器、FlClash、堆叠（4 项）；移入 DeepSeek 后第 4 槽显示堆叠更新，无重复/空白 |
| 娱乐（原生） | 3 磁贴 + 空白第 4 槽（Steam 嵌套项被丢弃） | 4 槽紧凑：Game Bar、Steam 文件夹板（2 图标）、UU远程、堆叠（媒体播放器等）；堆叠/嵌套项完整 |
| ai（自定义，6 应用） | 前 3 磁贴 + 空白第 4 槽 | 3 磁贴 + 原生堆叠（3 项），4 槽完整 |
| 自定义「娱乐」（1 应用） | 1 磁贴 + 空白（Windows 原生 2×2 模板） | 仍为 1 磁贴（有效项仅 1 个，无隐藏/无效对象占槽；未伪造磁贴） |
| 高效工作 / 实用程序与工具 | 正常 | 正常（未改动卡片不触碰） |

- **分类打开后的内部展示与嵌套交互**：右侧「打开分类」打开原生「娱乐」，内部项目为 `Game Bar(系统)`、`Steam`（文件夹板，2 小图标）、`UU远程`、`媒体播放器`，顺序与嵌套语义正常；点击 `Steam` 进入其内部，显示 `Steam`、`Steam Support Center` 两个子项，交互正常。
- **移入/移出与多轮刷新**：通过右键菜单将 `DeepSeek Harness` 由 ai 移到「其他」；日志 `[apply] native cat=0 '其他' apps 18 -> 19`、`group synced -> 23 items (19 apps, 4 nested)`、`[card] sync key=cat:0 top=3 nested=0 overflow=1 overflowItems=4 (desired=19)`、`[card] sync key=custom:... top=3 ... overflowItems=2 (desired=5)`；随后 `[plan] nativeChanges=0`；卡片 4 槽保持紧凑、堆叠内部同步更新，无空白/重复。
- **未改动的原生日志**：`[apply] native cat=13 ... items=10 apps=9 nested=1` 等计数稳定，变化时才输出。

### 1.8 未覆盖 / 已知限制（P0）

- 自定义分类仅 1 个（或 ≤2 个）应用时，原生卡片模板固定 2×2 槽位会留下自然空位；这不是无效对象映射或槽位计算产生，未伪造/复制磁贴填充。
- 未在实机动态执行「新增/移除嵌套套件」（套件由 Windows 根据应用包/组合生成，无法用现有配置操作直接增删）；该矩阵由 `TestCardLayout` 纯逻辑测试覆盖（新增/移除/移位/混合/溢出）。
- 未做长时间浸泡；start menu 多次打开/关闭、宿主重启、迁移移动操作期间无崩溃/无 `stack rewrite failed`。
- 未覆盖多显示器/不同 DPI/其他 Windows build 的 Suite 对象布局差异；代码对 Suite/嵌套项按不透明对象保留，不依赖固定展开数量。

## 二、核心 DLL 分层（子阶段 1）：Platform 类型辅助与纯类分类

### 2.1 拆分前调用链与依赖

`w11cat.cpp` 内联定义并直接调用：
- `ClassOfAbi(void*)` / `ClassOfObj(wf::IInspectable const&)`：读取 WinRT 运行时类名（`winrt::get_class_name`），被 Hook 回调、数据采集、卡片同步、菜单/对话框命中判断等约 60 处调用；
- `IsTileClass(wstring const&)`：纯字符串判断普通磁贴/套件磁贴类名；
- `SyncCardItems` 内局部 `isOverflowClass` lambda：用 `IsTileClass` + 字符串包含 `IObservableVector` 判断原生堆叠对象。

这些函数不持有状态、不依赖全局变量，但分别属于平台 WinRT 适配与纯规则，混在 UI 集成主文件中无法独立测试或被新模块复用。

### 2.2 模块边界与接口

新增两个小模块（不改变行为）：

1. **Platform 层** `src/w11cat/platform/winrt_class.h/.cpp`
   - `w11platform::ClassOfAbi(void*) -> std::wstring`
   - `w11platform::ClassOfObj(wf::IInspectable const&) -> std::wstring`
   - 职责：仅做 WinRT 运行时类名读取，null/异常返回空串，不持有状态；依赖 `winrt/base.h` + `Windows.Foundation`。
   - 线程安全：无共享状态，任意线程可调用（内部 WinRT 调用由现有调用方保证上下文）。
2. **Model 层纯规则** `src/w11cat/model/startmenu_classes.h`
   - `w11sm::IsTileClass(cls)`（普通磁贴与套件磁贴类名）
   - `w11sm::IsOverflowStackClass(cls)`（非磁贴且含 `IObservableVector`）
   - 头文件内联纯函数，零 WinRT 依赖，可被离线单测直接覆盖。

`w11cat.cpp` 以 `using w11platform::ClassOfAbi/ClassOfObj; using w11sm::IsTileClass;` 接入；`SyncCardItems` 使用 `w11sm::IsOverflowStackClass`，移除局部 lambda。

### 2.3 拆分后依赖方向

`w11cat.cpp`（UI/Integration） → `platform/winrt_class`（Platform，仅依赖 WinRT Foundation） 与 `model/startmenu_classes.h`（Model，纯字符串）；反向无依赖，无环。未修改 Hook/RVA/ABI/MinHook/watcher/安装卸载/配置。

### 2.4 改动文件与测试

- 新增 `src/w11cat/platform/winrt_class.h/.cpp`、`src/w11cat/model/startmenu_classes.h`；
- `src/w11cat/w11cat.cpp` 删除重复定义并接入新模块；
- `tools/build_zig.ps1` DLL 源加入 `platform/winrt_class.cpp`；
- `tests/unit_tests.cpp` 新增 `TestStartMenuClasses` 8 项断言（普通磁贴/套件磁贴/原始 Suite 容器/嵌套堆叠对象识别与互斥）；
- 构建：DLL `844288` 字节，SHA-256 `b38b58e656d1e0be805d69b9f5494812649bbb4913cd1344f7cf188ebcb930f0`；watcher 随内嵌哈希重建（逻辑/ABI 未改）。
- 完整测试：`UNIT_TESTS pass=365 fail=0`（+8）、`SECURITY_TESTS pass=43`、`WATCHER_TESTS pass=4`、`BOOTSTRAP_TESTS pass=6`、`INSTALL_TESTS pass=407`、`LIFECYCLE_TEST PASS`、`ALL_TESTS_PASSED`；`verify_release.ps1` 仍 1 项阶段边界预期失败（dist 未更新）。
- 实机冒烟（Win11 26300，临时包）：重新安装新 DLL/watcher 后打开开始菜单，卡片布局与 P0 修复一致（`开发人员工具`/`其他`/`娱乐`/`ai` 4 槽紧凑、嵌套项正常），日志无 `stack rewrite failed` / 异常，未出现崩溃或回归（截图 `build/s4_split1_smoke.png` / `s4_split1_zoom.png`，未提交）。

### 2.5 提交记录

- P0：`732b0a73b5545b480c2e4ffd1d8cd47358a5661e`
- 本子阶段（分层 1）提交见下方 Git 记录（独立 commit，仅本模块拆分与测试/文档）。

## 三、核心 DLL 分层（子阶段 2）：卡片同步 UI/Integration 模块抽取

### 3.1 拆分前调用链

`w11cat.cpp` 在配置读写的同一临界区内定义 `ClearVector`、`RewriteVectorItems`、`SyncCardItems` 及全局 `g_cardStackCache`：
`UpdateCard(ui 线程) → SyncCardItems（锁内取 dirtyKeys/desired/VM 映射 → WinRT 读写 ItemsSource/堆叠）`。
卡片同步是 UI/Integration 层职责（操作 WinRT ItemsSource、原生堆叠对象），与主文件中的 Hook/菜单/数据引擎混在一起，无法独立审查，也没有清晰的数据快照边界。

### 3.2 模块边界与接口

新增 `src/w11cat/ui/category_card_sync.h/.cpp`：

- `w11ui::CardSyncSnapshot { dirty, desiredIds, desiredVms, abiToId }`：调用方在自身锁内采集的数据快照；
- `w11ui::CardSnapshotProvider = std::function<CardSyncSnapshot(std::wstring const& key)>`：由 `w11cat.cpp` 提供；
- `w11ui::SyncCardItems(ItemsControl, key, provider)`：展开当前卡片预览（含原生堆叠内部项）→ `w11card::PlanCardLayout` → 复用并重写原生堆叠内容 → diff 更新顶层 ItemsSource；必须在 UI 线程调用；
- `w11ui::ResetCardSyncState()`：清理模块内部缓存的原生堆叠对象；
- 模块内部拥有 `g_stackCache`（`std::mutex` 保护），不再由 `w11cat.cpp` 持有该缓存。

`w11cat.cpp` 保留：
- `CollectCardSyncSnapshot(key)`：在 `g_cfgMu` 内读取 `g_dirtyKeys`、`DesiredAppIdsFor`、`g_appVms` 并填充快照；
- `UpdateCard` 调用 `w11ui::SyncCardItems`；`ResetRuntimeStateForInit` 调用 `w11ui::ResetCardSyncState()`；
- 数据所有权仍为：`g_cfg`/`g_appRegistry`/`g_appVms`/`g_dirtyKeys` 在 `w11cat.cpp` 并由 `g_cfgMu` 保护；卡片同步模块不缓存应用/分类状态，只缓存原生堆叠对象。

### 3.3 依赖方向与线程安全

- 依赖：`w11cat.cpp` → `ui/category_card_sync` → `model/card_layout`、`model/startmenu_classes`、`platform/winrt_class`、`core/log`、`model/app_registry`；无反向依赖、无环，纯模型仍不依赖 WinRT。
- 线程：快照采集在 UI 线程调用并获取 `g_cfgMu`，释放锁后进行 WinRT ItemsSource 操作（与拆分前相同）；堆叠缓存仅模块内 `std::mutex` 保护；`ResetCardSyncState` 可在重置时安全清空。未改变 Lock 顺序（未在持 `g_cfgMu` 时获取模块锁，模块也不回调 `g_cfgMu`）。

### 3.4 改动文件、测试与构建

- 新增 `src/w11cat/ui/category_card_sync.h/.cpp`；
- `src/w11cat/w11cat.cpp` 移除 `ClearVector`/`RewriteVectorItems`/`SyncCardItems` 与 `g_cardStackCache`，新增 `CollectCardSyncSnapshot` 并接入新模块；
- `tools/build_zig.ps1` DLL 源加入 `ui/category_card_sync.cpp`；
- `src/w11cat/watch/expected_dll_hash.h` 随新 DLL 自动更新（watcher 仅内嵌哈希重建，注入/ABI 未改）。
- 完整测试：`UNIT_TESTS pass=365 fail=0`、`SECURITY_TESTS pass=43`、`WATCHER_TESTS pass=4`、`BOOTSTRAP_TESTS pass=6`、`INSTALL_TESTS pass=407`、`LIFECYCLE_TEST PASS`、`ALL_TESTS_PASSED`（本阶段无新增单测；纯槽位/规则测试沿用 P0 的 24 项与分层 1 的 8 项）；`verify_release.ps1` 仍 1 项阶段边界预期失败（dist 未更新）。
- 最终构建：DLL `846336` 字节，SHA-256 `05a593acc524fd6f955612af1ad808e2b523625d9df6f793593edc3faa7c8022`；watcher `439808` 字节，SHA-256 `2b77cce2b99c0dd8cd95edc37c1eeaf02e0e885dc910fd46334466d4ae3c9883`；`expected_dll_hash.h` 与 DLL 一致。
- 实机冒烟（Win11 26300，临时包，原始配置）：新 DLL 注入、开始菜单打开、原生卡片同步日志 `[card] sync key=cat:15/0/16 ...` 与 P0 一致，布局紧凑；自定义 ai 卡片堆叠板由原生异步渲染，重新打开开始菜单后完整显示（`build/cmp_reopen_ai.png` 证据），无 `stack rewrite failed`/崩溃/异常；未改动分类未触碰。分层 1 冒烟截图 `build/s4_split1_smoke.png`、最终构建截图 `build/s4_evidence_final2.png`、P0 前后/展开/Steam 证据均在本地 `build/s4-evidence/`（未提交）。
- 未覆盖：本拆分仅搬迁 UI 同步代码与缓存所有权，无行为变更；实机未做长时间浸泡/多显示器；右键菜单、管理员运行项、应用自带选项在 P0 实机中已验证菜单显示正常且未改实现（分层未触碰这些路径）。

### 3.5 提交记录

- P0 卡片槽位修复：`732b0a73b5545b480c2e4ffd1d8cd47358a5661e`
- 核心 DLL 分层 1（platform/winrt_class + model/startmenu_classes）：`7e83e675756212caa0b2555043e54491aed36660`
- 核心 DLL 分层 2（ui/category_card_sync）：本轮独立 commit（HEAD），基线 `7e83e675756212caa0b2555043e54491aed36660`。

## 四、阶段 4 验收核对

- P0：真实根因确认（Suite 嵌套项被 `IsTileClass` 排除、卡片重建丢弃 SuiteTile、堆叠内容陈旧、槽位按普通应用数计算）；纯模块 `card_layout` + 24 项单测；实机同类分类修复前后对比与嵌套交互验证通过。
- 分层：模块职责（Core/Model/Platform/Storage/UI-Integration）明确；新增 platform `winrt_class`、model `startmenu_classes`/`card_layout`、ui `category_card_sync`；依赖单向无环；无重复状态所有权；未整体重写 `w11cat.cpp`（仍保留 Hook/菜单/对话框/数据引擎协调入口）。
- 工程：完整测试通过（unit 365 + security 43 + watcher 4 + bootstrap 6 + install 407 + lifecycle）；正式 DLL 构建通过；watcher 内嵌哈希同步；实机冒烟通过；`dist/`/`release/`/README 未改，`verify_release.ps1` 1 项预期失败未伪造；未宣称 CI 通过。
