# w11cat 阶段 3：CategoryModel 模型审查与生产调用链接入

- 基线提交：`a9f3f5079ee871b08b66f438fcf69f6b287b8e8f`（阶段 2 完成）
- 目标分支：`master`
- 范围：审查 `src/w11cat/model/category_model.{h,cpp}`，将适合的能力接入正式 DLL 与 `w11cat.cpp` 生产调用链；**未**接入配置迁移/清理，**未**触碰右键菜单实现、应用启动/管理员运行、Hook/RVA/ABI/MinHook、watcher 逻辑、安装卸载、下载/Release 策略、配置 schema。

## 1. CategoryModel 现状审查

### 1.1 已实现的数据结构与操作

`src/w11cat/model/category_model.h/.cpp` 是 WinRT-free 的纯数据模型，现有接口：

| 接口 | 职责 |
|---|---|
| `NativeGroupSnapshot { catId, name, appIds }` | 调用方采集的一个原生分类及其当前 AppId 列表 |
| `GroupPlan { key, name, isCustom, existsInNative, nativeCat, appIds }` | 单个分组（原生或自定义）的期望内容与显示名 |
| `DesiredState { nativeGroups, customGroups, dirtyKeys, nativeChanges }` | 一次完整期望状态：原生/自定义分组计划、需同步卡片预览的分组键、原生分组是否与当前不同 |
| `EffectiveDestKey(cfg, AppEntry)` | 单应用目的地：显式 `appDest` → 自定义成员 → `AppEntry.nativeCat`（带配置值规范化） |
| `EffectiveDestByName(cfg, reg, name)` | 仅知名称的兼容路径（首 present 同名实例，回退显式配置） |
| `DisplayNameForGroup(cfg, key, nativeFallback)` | 分组显示名：自定义名 → 原生重命名 → 原生回退名 |
| `BuildDesiredState(cfg, reg, nativeGroups)` | 纯函数计算全套期望状态，无副作用 |
| `AppListsEqual(current, desired)` | 比较当前/期望 AppId 列表（含顺序） |
| `ConfigAddAppToCategory` / `ConfigRemoveAppFromCategory` | 名称键的配置变更（自定义成员与 `appDest`，与生产菜单操作一致） |
| `ConfigCreateCustom` / `ConfigDeleteCustom` | 新建/删除自定义分类及其引用清理（含 `icons`） |
| `ConfigMigrateAppRename` / `PruneConfigReferences` | 应用改名迁移与失效名称清理（仅模型/单测，未接入生产） |

### 1.2 输入数据与 AppRegistry 依赖

- 依赖 `model/app_registry.h` 的 `AppRegistry`、`AppEntry`、`AppId`；不依赖 WinRT。
- 身份完全使用 `AppId`（分类成员/排序/比较），显示名称只在读取配置键（`appDest` / `customs[].apps` 为 schema v2 名称键）和生成界面显示名时使用。
- 没有自己的可变状态，不缓存 AppRegistry 或 Config 副本；每次调用由调用方传入 `Config const&` 与 `AppRegistry const&`。

### 1.3 计算/成员/顺序职责

- 分类计算（目的地解析、原生/自定义期望列表、dirtyKeys）：`EffectiveDestKey` + `BuildDesiredState`。
- 分类成员维护：配置变更函数（纯 `Config` 变更）；WinRT 分组对象应用由生产 `SetGroupApps` 按模型产出的 AppId 列表增量同步。
- 顺序维护：原生分组期望顺序严格取 `AppRegistry::PresentOrder()`；自定义分组先按配置 `apps` 名称顺序收集全部同名 present AppId，再按 `PresentOrder()` 补齐，且每个 AppId 只出现一次；自定义分组顺序与 `cfg.customs` 一致；原生分组计划与传入 `NativeGroupSnapshot` 顺序一致。

### 1.4 与 `w11cat.cpp` 原有逻辑的重复

阶段 2 后 `w11cat.cpp` 仍内联保留了以下与模型重复的实现（阶段 0 报告 §1.4 已列出）：

- `EffectiveDestForEntryLocked`（目的地解析，无配置值规范化）
- `EffectiveDestByNameLocked`（名称回退，present-first）
- `DesiredAppIdsForCustomLocked` / `DesiredAppIdsForNativeLocked`（期望列表）
- `ApplyPass` 内的 dirtyKeys 计算
- `CurrentDisplayNameFor` 与 `UpdateCard` 内的分组显示名解析
- `AddAppToCategory` / `RemoveAppFromCategory` / `CreateCustomCategory` / `DeleteCustomCategory` 的配置变更
- 本地 `FindPresentAppByNameFirstLocked` / `FindPresentAppsByNameLocked`

### 1.5 状态与双重来源

模型本身无状态；只要生产不另存分类成员，就不存在第二套状态。生产上 `g_appRegistry`（AppId/名称/nativeCat/present/顺序）与 `g_cfg`（分类配置）仍是唯一来源，`g_appVms` 仅是 AppId→VM 引用映射，`g_dirtyKeys` 仅是一次期望状态的派生缓存。

### 1.6 现有测试覆盖与缺口

阶段 2 后 `TestCategoryModel` 已覆盖：目的地优先级（appDest/custom/native/none/空）、名称回退、显示名、BuildDesiredState 分组计划/排序/dirtyKeys/nativeChanges/幂等、Config 变更辅助（增删移动/删除/改名迁移/剪枝）。缺口：

- 与 AppRegistry 的集成场景（VM 重建、暂时缺席/恢复、同名跨原生分类、AppId 顺序、重复/非法 AppId、空输入、无效/过期配置引用规范化）；
- 同名配置语义与名称回退必须只取 present 实例；
- 重复添加/移除、重复计算稳定性、移动后 dirtyKeys 覆盖。

### 1.7 接入生产需修改的调用点

- `ApplyPass`（唯一快照→期望状态计算与同步入口）
- `DesiredAppIdsFor` / `SyncCardItems`
- `CurrentDisplayNameFor` / `UpdateCard`
- `AddAppToCategory` / `RemoveAppFromCategory` / `CreateCustomCategory` / `DeleteCustomCategory`
- `ShowAddAppsDialog` / `ShowRemoveAppsDialog` / `HandleGridCtx` 中的名称目的地查询
- `tools/build_zig.ps1` 正式 DLL 源列表

## 2. 模型最小修复（生产接入暴露的问题）

- `category_model.cpp`：新增本地 `FindPresentByNameFirst`，修正 `EffectiveDestByName` 与 `ConfigAddAppToCategory` 原先直接调用 `AppRegistry::FindByNameFirst` 会选中已缺席旧记录的问题（阶段 2 已确定的“名称兼容路径只选 present 实例”规则）。这是与阶段 2 生产行为对齐的必要修复，未重写算法。
- `EffectiveDestByName` 回退分支：无效 `appDest`（如已删除的自定义键/非法 cat 键）规范化失败时不再直接返回空串，而是继续检查自定义成员归属，与 `EffectiveDestKey` 一致。
- 无新增模型接口、无状态设计变更。

## 3. 原生产分类逻辑与模型的差异及处理

| 行为 | 原生产 | CategoryModel | 采用与处理 |
|---|---|---|---|
| 目的地优先级 | `appDest` → 自定义成员 → nativeCat | 相同 | 一致；改用模型 |
| 配置值规范化 | `appDest` 原值直接使用（过期 `custom:xxx`/非法 cat 键会让应用离开原生分组） | 过期 custom/非法 cat 键规范化为空并回退下一优先级；`none` 保留 | 采用模型；对人工编辑遗留的无效引用更安全，属于行为收紧并在测试中固定 |
| 原生分组顺序 | `PresentOrder()` | `PresentOrder()` | 一致 |
| 自定义顺序 | 配置名称顺序收集同名 present 实例，再 `PresentOrder()` 补齐、去重 | 相同 | 模型测试固定 |
| 自定义分组顺序 | `cfg.customs` 顺序 | 相同 | 一致 |
| `dirtyKeys` | 移动应用涉及的自定义/原生键 + 全部自定义键 | 相同（但使用规范化后的目的地） | 采用模型；无效配置键不再产生无意义的 dirty key |
| 分组显示名 | 自定义名 → renames → 原生命名缓存/key | 自定义名 → renames → 调用方传入原生回退 | 生产传入 `g_nativeNames`/`GetGroupNativeName` 回退；`CurrentDisplayNameFor`/`UpdateCard` 改用模型 |
| 名称回退 | 首个 present 同名实例；无实例时用显式配置 | 修复前为 `FindByNameFirst`（可能缺席），修复后 present-first | 修复模型后一致；测试固定 |
| 配置变更 | 生产内联 | 同逻辑纯函数 | 改用模型；`ApplyIcon` 仍在生产（icons 属界面图标），`ApplyRename` 保留在生产（模型只读显示名） |
| 空/部分原生快照 | `ApplyPass` 不完整快照直接返回，不调用模型/不改分组 | 模型本身只按传入 nativeGroups 生成计划 | 完整快照保护保留在采集层；模型纯函数不清理任何状态 |

空分类行为不变：自定义分类即使没有应用也保留并在开始菜单建卡（`BuildDesiredState` 为每个 `cfg.customs` 生成计划；生产 `CreateGroup` 建空组）。应用暂时缺席：注册表保留条目（`present=false`），模型只对 `PresentOrder()` 计算，缺席期间不出现在任何分组，恢复后因 AppId 保留回到原配置分组；不清理配置。

## 4. 最终生产调用链

1. `ApplyPass` 采集完整快照（阶段 2 逻辑不变）：
   - 原生 `CategorizedGroups` + 各原生分类 Apps + 自定义分组内磁贴 → `AppSnapshot` + 平行 `obsVms`。
   - 不完整快照（任一读取失败/异常/磁贴不可读/无原生分类/零应用）记录 `[apply] incomplete snapshot (...)` 并返回：不 Update、不推进缺席、不换 VM、不调用 CategoryModel、不同步分组。
2. **临时注册表副本**：`AppRegistry trial = g_appRegistry; ru = trial.Update(snapshot);` 再校验 `ru.observationIds` 长度与 `AppId→VM` 映射（基于 `trial` 的 `present` 记录）。校验失败时记录错误并返回，**不提交注册表、不替换 VM 映射、不调用 CategoryModel**（修复阶段 2 遗留的“先 Update 后校验”边界，直接关系到模型读取状态一致性）。
3. 校验通过：一次性提交 `g_appRegistry = trial; g_appVms.swap(newVms);`，将原生分组观察索引转换为 AppId，更新 `g_nativeNames`。
4. 构造 `std::vector<NativeGroupSnapshot>`，调用一次 **`BuildDesiredState(g_cfg, g_appRegistry, nativeSnaps)`**：
   - `g_dirtyKeys = desiredState.dirtyKeys`（替代生产手工计算）；
   - 原生分组：按 `KeyForCat(catId)` 取对应 `GroupPlan`，`AppListsEqual(s.appIds, plan.appIds)` 不等时 `SetGroupApps(s.abi, plan.appIds, true)`（保留文件夹槽位）；
   - 已删除自定义分组：从 `CategorizedGroups` 向量移除并清映射；
   - 自定义分组：按 `desiredState.customGroups`（与 `cfg.customs` 同序）取 `plan.key/name/appIds`；缺失则 `CreateGroup(plan.name, plan.appIds)`；存在则 `ReadGroupApps` 比较 `(AppId, VM ABI)`，不一致才 `SetGroupApps(..., false)`（保持增量同步，不整体清空）。
5. 视觉层：`SyncCardItems` → `DesiredAppIdsFor(key)` → `DesiredAppIdsForLocked(key)`，内部仍调用 `BuildDesiredState` 构造单分组计划（自定义键用空原生列表；原生键用单条 `NativeGroupSnapshot`），再按 `g_dirtyKeys` 与现有 overflow stack 复用逻辑同步卡片。
6. 分组显示名：`CurrentDisplayNameFor` 与 `UpdateCard` 调用 `DisplayNameForGroup`（原生回退名由 `g_nativeNames` 或 `GetGroupNativeName` 提供）。
7. 配置操作：`AddAppToCategory` / `RemoveAppFromCategory` / `CreateCustomCategory` / `DeleteCustomCategory` 调用对应 `Config*` 纯函数；`CommitChange` 保存后重跑 `ApplyPass`+`VisualPass`；`ApplyRename`/`ApplyIcon` 保持原实现。
8. `CategoryModel` 无独立实例/生命周期；所有模型调用都在现有 `g_cfgMu` 递归锁内（`ApplyPass`、UI 线程操作、`SyncCardItems`、对话框数据收集），与配置/注册表同一临界区，不存在模型更新中途被读取的中间状态；注册表/VM 提交在模型计算之前完成，失败分支不触碰任何状态。

## 5. 配置兼容性审查结论

- 配置 schema 仍为 v2：`appDest`（应用显示名 → 分类键/`none`）、`customs[]`（id/name/apps 名称列表）、`renames`、`icons`；文件名、路径、序列化均未改。
- 模型已具备 `ConfigMigrateAppRename` / `PruneConfigReferences`，但**本阶段不接入生产**：
  - 自动改名迁移在同名应用/多条改名链下存在语义歧义，且用户配置是名称键，静默改写有覆盖风险；
  - 自动清理会因应用临时消失（如快照缺项或应用卸载重装）删除用户归属配置，风险大于收益；
  - 阶段 3 生产接入不需要它们即可保持分类功能一致；是否消费 `RegistryUpdate.renamed/removedNames` 留待后续单独设计（需先明确冲突处理与备份/回滚策略）。当前二者仅写诊断日志。
- 应用临时缺席不删除配置；现有配置副本在实机测试前备份、测试后原样恢复，无破坏性测试。

## 6. 修改文件清单

| 文件 | 修改原因 |
|---|---|
| `src/w11cat/model/category_model.cpp` | 名称兼容路径（`EffectiveDestByName`、`ConfigAddAppToCategory`）改为只选 present 同名实例；无效 `appDest` 回退继续检查自定义成员 |
| `src/w11cat/w11cat.cpp` | 引入 `model/category_model.h`；`ApplyPass` 改用临时注册表副本提交 + `BuildDesiredState` 产出全部计划与 `dirtyKeys`；`DesiredAppIdsFor`/`SyncCardItems`、`CurrentDisplayNameFor`/`UpdateCard`、四个配置变更操作与三处名称目的地查询改用模型；删除与模型重复的本地实现（`EffectiveDestForEntryLocked`、`EffectiveDestByNameLocked`、`DesiredAppIdsForCustomLocked`、`DesiredAppIdsForNativeLocked`、`FindPresentAppByNameFirstLocked`、`FindPresentAppsByNameLocked`）；保留/完善不完整快照保护 |
| `tools/build_zig.ps1` | 正式 `$dllSources` 增加 `src\w11cat\model\category_model.cpp`；未增加其他模型文件 |
| `src/w11cat/watch/expected_dll_hash.h` | 两阶段构建脚本自动更新为新 DLL SHA-256；watcher 因此重新构建（注入逻辑/ABI 未改） |
| `tests/unit_tests.cpp` | 新增 `TestCategoryModelIntegration`（62 项断言），并纳入 `main` |
| `docs/audit-stage3.md` | 本审查与验证记录 |
| `docs/code-quality-report.md` | 增加阶段 3 记录 |

## 7. 正式 DLL 编译源文件

`tools/build_zig.ps1` 的 `$dllSources`：`core/log.cpp`、`platform/file_utils.cpp`、`model/json.cpp`、`model/app_registry.cpp`、**`model/category_model.cpp`**、`storage/config_store.cpp`、`ui/image_loader.cpp`、`w11cat.cpp`。不含其他未验证模型。

静态核对：

- `w11cat.cpp` 不再存在 `EffectiveDestForEntryLocked`、`EffectiveDestByNameLocked`、`DesiredAppIdsForCustomLocked`、`DesiredAppIdsForNativeLocked`、`FindPresentAppByNameFirstLocked`、`FindPresentAppsByNameLocked`；旧 `g_apps`/`g_appOrder`/`AppReg` 仍无残留。
- 生产调用点全部为模型函数：`BuildDesiredState`（`ApplyPass`、`DesiredAppIdsForLocked`）、`AppListsEqual`、`DisplayNameForGroup`、`EffectiveDestByName`、`ConfigAddAppToCategory`、`ConfigRemoveAppFromCategory`、`ConfigCreateCustom`、`ConfigDeleteCustom`；未调用 `ConfigMigrateAppRename`/`PruneConfigReferences`。
- 未用数组下标或 `vmKey` 指针数值充当 `AppId`；`g_appVms` 仍只以 `AppId` 为键。

## 8. 测试结果

新增 `TestCategoryModelIntegration` 覆盖（每条均断言实际数据，不只返回成功）：

- 模型基础：创建/重命名显示/删除/重复添加与移除幂等/删除自定义清理 `appDest` 与 `icons`/保持剩余顺序/未知或非法删除键无操作。
- AppRegistry 集成：AppId 成员与顺序、VM 重建保持身份与分类、缺席 1 轮后排除且恢复后同 AppId 回原分组、重名实例 distinct AppId/各自原生计划/名称键配置作用于全部同名/显式 native 覆盖收集全部同名实例、名称兼容只取 present 实例、`ConfigAddAppToCategory` 对 present 实例的 nativeCat 判断。
- 状态与异常：空输入、空原生快照不破坏自定义计划且不修改输入、重复 AppId 不重复计划项、未知 AppId 忽略、缺失/过期/非法配置引用规范化（`custom:missing`、`cat:-1`、`cat:01`、空 appDest、`none`）、重复计算确定性。
- 移动与顺序：自定义分组顺序跟随配置、成员只在目标分组、移回原生清空配置覆盖、dirtyKeys 覆盖移动涉及的原生与自定义分组。

实跑结果（`tests/run_tests.ps1`）：

- `UNIT_TESTS pass=333 fail=0`（阶段 2 为 271，新增 62）
- `SECURITY_TESTS pass=43 fail=0`
- `WATCHER_TESTS pass=4 fail=0`
- `BOOTSTRAP_TESTS pass=6 fail=0`
- `INSTALL_TESTS pass=407 fail=0`
- `LIFECYCLE_TEST PASS cycles=3 immediate=1`
- `ALL_TESTS_PASSED`，退出码 0

`tools/verify_release.ps1`：`VERIFY_FAIL count=1`，唯一失败项为 `watcher embedded expected DLL hash matches dist artifact`。原因：本阶段按边界要求**未更新** `dist/`、`release/release.json` 或 Release；`expected_dll_hash.h` 已按新 DLL 同步，`dist/` 仍是旧 v1.0.1 二进制。未伪造旧哈希或提前改发布策略，需在后续发布阶段统一刷新 `dist`/`release.json` 后校验才会通过。

## 9. 构建信息

- `tools/build_zig.ps1`（环境 zig 0.15.2 / Windows SDK 10.0.22621.0）：
  - `ZIG_BUILD_OK F:\win11cat\build\w11cat.dll (830976 bytes)`
  - DLL SHA-256：`23d281544559f606d33e9b02d7df93ebf5d0ad2d1f17aea5282df517252dd5cb`
  - `WATCH_BUILD_OK F:\win11cat\build\w11cat-watch.exe (439808 bytes)`
  - watcher SHA-256：`562da3ae3c0d1343fab28dafee76c926b50d5aed54b99bfd6ebdea3e2aa2ed56`
- `src/w11cat/watch/expected_dll_hash.h` 内嵌哈希已与上述 DLL 一致；watcher 仅因嵌入哈希变化重建，源码中注入/权限/生命周期逻辑未改；`category_model` 未参与 ABI/RVA/Hook 改动。

## 10. Windows 11 实机验证

环境：Windows 11 build 26300，`StartMenu.dll` 2610.22004.400.0；非管理员会话；测试用本地临时包（新 DLL/watcher 匹配哈希，仅位于被忽略的 `build/`，未提交），测试前备份用户 `config.json`/`settings.json`，测试后卸载临时包、恢复原始配置并重装官方 v1.0.1，临时文件与截图已清理。日志取自 `%LOCALAPPDATA%\w11cat\logs\w11cat.log`，交互经 UI Automation（任务栏开始按钮）+ 鼠标自动化 + 截图核对。

### 10.1 已实测通过

1. **构建/安装/注入**：临时包通过 SHA-256 校验安装；`StartMenuExperienceHost` 加载 `...\w11cat\w11cat.dll`（阶段 3 DLL）。
2. **不完整快照保护**：安装后宿主加载初期日志 `[apply] incomplete snapshot: AllApps global pointer unavailable`，未执行 Update/未调用模型；随后完整快照 `[registry] snapshot apps=50 live=50 added=50 pruned=0`、`[plan] n=5 c=2`。
3. **原生与自定义分类显示**：开始菜单正常打开；5 个原生分类（高效工作/开发人员工具/其他/实用程序与工具/娱乐）+ 2 个自定义分类（ai、娱乐）卡片正常渲染，应用图标正常；连续扫描 `apps=50 live=50 pruned=0`，`[plan] ... nativeChanges=0` 稳态无重复同步。
4. **移出自定义分类（ConfigAddAppToCategory）**：右键 ai 中 `DeepSeek Harness` →「将「DeepSeek Harness」移动到」→「其他」；日志 `[cfg] AddApp 'DeepSeek Harness' -> cat:0`、`native cat=0 '其他' apps 18 -> 19`、`refresh custom group 'ai' -> 5 apps`；配置 `appDest` 清除、ai 6→5；关闭重开开始菜单后归属保持（DeepSeek 出现在原生「其他」卡片）。
5. **移除应用（ConfigRemoveAppFromCategory）**：右键 ai 卡片 →「移除应用…」对话框列出当前成员，勾选 `ChatGPT` 后移除；日志 `[cfg] RemoveApp 'ChatGPT' from custom:...`、`native cat=15 '开发人员工具' apps 2 -> 3`、`refresh custom group 'ai' -> 4 apps`；配置 `appDest.ChatGPT` 清除，ChatGPT 回到原生「开发人员工具」。
6. **新建/重命名/删除自定义分类（ConfigCreateCustom / 原 ApplyRename / ConfigDeleteCustom）**：通过原生磁贴菜单「w11cat 分类管理 → 新建分类…」创建 `Stage3Test`（日志 `[cfg] CreateCustom 'Stage3Test'`、`[plan] n=5 c=3`、`created custom group 'Stage3Test' apps=0`）；右键卡片「重命名分类…」改为 `Stage3Renamed`（`[cfg] Rename ...`）；「删除分类…」确认后 `[cfg] DeleteCustom ...`、`[plan] n=5 c=2`、`[apply] removed custom group ...`，配置清理正确。
7. **卡片预览与 overflow stack**：原生「其他」卡片日志 `[card] sync key=cat:0 tiles=3 overflow=1 (desired=18)`，复用原生 overflow stack 对象；卡片预览与磁贴显示正常。
8. **右键菜单**：自定义分类卡片菜单显示「分类: ai / 打开分类 / 重命名分类… / 自定义图标… / 添加应用… / 移除应用… / 删除分类… / 新建分类…」各项可用；原生磁贴右键菜单追加「将「…」移动到」与「w11cat 分类管理」子菜单（分类列表包含原生与自定义分类）且可用。
9. **关闭/重开与多轮 ApplyPass**：多次关闭重开开始菜单及操作期间，完整快照 `apps=50 live=50`，计划 `n=5 c=2`，无应用消失、无重复成员、分类归属和顺序稳定，`nativeChanges` 仅在重建时短暂为 1 后回到 0。

### 10.2 右键菜单 / 管理员运行 / 应用自带选项（仅回归，未改造）

- 右键自定义分类中的 `DeepSeek Harness` 磁贴，原生菜单正常弹出，包含系统/应用自带项：`固定到“开始”屏幕`、`以管理员身份运行`、`打开文件位置`、`固定到任务栏`、`卸载`，以及 w11cat 追加项 `将「DeepSeek Harness」移动到 ▸`、`w11cat 分类管理 ▸`。
- **以管理员身份运行**：菜单项存在且可显示，未实际点击执行提权启动（不改变系统/应用状态）；该项属系统原生实现，本阶段未修改启动/提权代码。
- 应用自带右键选项（固定/打开文件位置/卸载等）显示正常；未执行卸载等改变系统状态的动作。点击原生「卸载」项仅按系统行为打开“设置 > 应用 > 安装的应用”页面，未卸载任何应用。
- 未修改 `AppendCategoryActions`、`MakeMenuItem`、原生菜单 Hook、应用启动/提权实现。

### 10.3 未覆盖 / 无法实测项

- **同名真实应用实例**：本机开始菜单无同名不同 VM 的真实样本，未做重名实例实机验证；由模型单测（不同 AppId、按实例 nativeCat、名称键配置兼容）与阶段 2 VM 映射校验覆盖。
- **不完整快照故障注入**：无法安全制造 `get_CategoryId`/`get_Apps`/磁贴名称读取失败；仅实测了初始 AllApps 指针不可用场景，其余分支通过代码路径与离线逻辑确认。
- **展开分类视图与文件夹槽位**：本阶段未再次展开分类截图核验；`SetGroupApps`/`keepFolders` 与展开入口逻辑未改，卡片同步和自定义分组 app 列表同步日志已验证。当前分类无显式文件夹槽位样本。
- **管理员启动实际执行**：如上仅确认菜单项显示。
- **改名/剪枝配置迁移与清理**：本阶段按审查结论未接入，未实测。
- **CI**：GitHub Actions 未在本阶段运行；不宣称 CI 通过。
- **发布校验**：`verify_release.ps1` 因 `dist/` 按边界未更新而 1 项预期失败，见 §8；未伪造发布数据。

## 11. 范围与遗留

- 未修改 `category_model` 之外的模型文件，未修改右键菜单构建逻辑、菜单项规则、管理员运行、应用启动参数、Hook/RVA/ABI/MinHook、watcher、安装器/卸载器、下载体系、Release 策略、配置 schema 与文件路径。
- 未更新 `dist/`、`release/release.json`、README、Release 或创建 GitHub Release；正式发布时需重新生成 dist 与发布元数据并复跑 `verify_release.ps1`。
- 阶段 3 完成后停止，未开始后续阶段。
