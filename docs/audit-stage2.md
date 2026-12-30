# w11cat 阶段 2 审查与验证报告：AppRegistry 生产接入

- 基线：`539b95a359f7a0d286287a3f42fe989fbfcc353e`
- 范围：`src/w11cat/w11cat.cpp`、`tools/build_zig.ps1`、`tests/unit_tests.cpp`、`src/w11cat/watch/expected_dll_hash.h`（构建生成）与阶段文档
- 未修改：`category_model.cpp`（未编入 DLL）、`w11cat.cpp` 的 Hook/RVA/ABI 架构、配置 schema/序列化/路径、watcher 注入策略/生命周期/权限模型、安装器/卸载器/下载体系/Release 策略/GitHub Actions

## 1. 审查发现与修复

### 1.1 旧双轨注册表按名称合并同名应用

- 问题：`w11cat.cpp` 原用 `std::map<std::wstring, AppReg> g_apps` 与 `std::vector<std::wstring> g_appOrder`，`ApplyPass` 对同名应用只保留第一条记录；分类期望列表、`SetGroupApps`、`CreateGroup`、`SyncCardItems` 等均按显示名称查 VM，同名应用身份被合并。
- 修复：引入 `#include "model/app_registry.h"`，使用 `AppRegistry g_appRegistry` + `std::map<AppId, wf::IInspectable> g_appVms`；删除 `AppReg/g_apps/g_appOrder`；所有生产调用点改为 AppId 或本地 present-only 名称兼容辅助函数；`ApplyPass` 用 `vmKey`（当前 VM ABI 地址）作当轮观察匹配键，但内部身份只使用 `RegistryUpdate.observationIds` 分配的 AppId，不使用指针或数组下标当 AppId。

### 1.2 自定义分类中的应用从原生分组移出，完整快照必须包含它们

- 问题：`ApplyPass` 的 `SetGroupApps` 会把移动到自定义分类/隐藏的应用从原生分类 Apps 集合中移除（`keepFolders=true` 仅保留非磁贴元素）。如果新注册表只枚举原生分组，这些应用会在下一轮完整快照中被判定缺席，连续 3 轮后误剪枝，导致自定义分类应用消失、关闭重开后归属丢失。
- 修复：完整快照在严格枚举原生分类后，额外枚举当前 `g_customGroups` 中各自定义分组的磁贴；已由原生分类观察到的 VM 按 ABI 去重，仅存在于自定义分组的应用用 `PreserveNativeCatLocked` 保留既有 `nativeCat`（按 vmKey 优先、名称回退），使 AppRegistry 保持其身份、存在状态与原生分类回退值。自定义分组应用集合读取失败/转换失败/身份不可读也视为不完整快照并中止本轮更新。

### 1.3 部分快照不得推进缺席计数

- 问题：原 `ApplyPass` 在分类 ID 读取失败、`g_getApps` 失败、Apps 集合无法转换、磁贴名称为空时静默跳过，可能把部分结果当作完整快照。
- 修复：`ApplyPass` 采集阶段改为显式失败标记 + 清晰日志 `[apply] incomplete snapshot (...)`：
  - `CategorizedGroups` 读取/转换失败、全局 AllApps 指针不可用、任一非自定义分组 `get_CategoryId` 失败、`get_Apps` 失败或非 `IVector<IInspectable>`、磁贴为空/无 VM ABI/显示名不可读、任一枚举异常、无可确认原生分类、观察列表为空，均视为不完整；
  - 不完整时直接返回：不调用 `AppRegistry::Update`，不推进缺席计数，不替换 `g_appVms`，不执行本轮分类同步。
- 修复：Update 后校验 `observationIds.size()` 与输入观察/VM 数组长度一致；构建新 `AppId -> VM` 映射时验证 AppId 非 0、存在且 present、无重复 AppId、VM 非空且 ABI 与观察 `vmKey` 一致；校验通过后才 `g_appVms.swap(newVms)`；随后才将原生分类观察索引转换为 AppId 并进入分组同步。

### 1.4 目的地计算、顺序与重名兼容

- `EffectiveDestForEntryLocked(AppEntry const&)` 以 `AppEntry.name` 查 `appDest` 与自定义成员，原生回退使用该实例自己的 `nativeCat`；保留优先级：显式 `appDest` → 自定义成员 → 原生分类 → 空。
- 名称兼容路径 `EffectiveDestByNameLocked` 仅在 `PresentOrder()` 且 `present` 的记录中选第一个同名实例；无 present 实例时仍尊重显式配置（兼容旧菜单行为）。未直接使用 `FindByNameFirst`。
- 自定义期望列表 `DesiredAppIdsForCustomLocked`：按 `c.apps` 配置名称顺序处理，每个名称收集所有 present 同名 AppId，按 AppId 去重，再按 `PresentOrder()` 补齐匹配项。
- 原生期望列表 `DesiredAppIdsForNativeLocked`：严格按 `PresentOrder()`，并按每个 `AppEntry` 的目的地过滤。
- `SetGroupApps`/`CreateGroup`/`SyncCardItems`/`ReadGroupApps` 全部按 AppId 从 `g_appVms` 查当前 VM；`ReadGroupApps` 返回 `(AppId, vmAbi)`，自定义分组同步比较同时比较 AppId 与 VM ABI 身份，保留原增量同步算法与 `keepFolders` 行为；`SyncCardItems` 保留原生 overflow stack 对象身份。
- 对话框 `添加应用/移除应用` 通过 `PresentUniqueNamesLocked` 按显示名称去重展示，仍然提交显示名称配置；`AddAppToCategory` 的原生分类判断使用首个 present 同名实例，保持配置 v2 名称兼容语义。
- `RegistryUpdate` 事件处理：仅日志诊断 `renamed`、`pruned`、新增/当前/总数，稳态仅在有变化时记录；不调用 `ConfigMigrateAppRename` / `PruneConfigReferences`，不修改配置；`ResetRuntimeStateForInit` 清空 `g_appRegistry` 与 `g_appVms`。

## 2. 构建接入

- `tools/build_zig.ps1` `$dllSources` 新增 `src\w11cat\model\app_registry.cpp`（位于 `w11cat.cpp` 之前）；列表不包含 `category_model.cpp`。
- 两阶段构建输出：
  - `ZIG_BUILD_OK F:\win11cat\build\w11cat.dll (812544 bytes)`
  - `DLL_SHA256 981fab6555d31a93312d7b24fd028216a9bb8323b593e8abde57aa38341990f5`
  - `WATCH_BUILD_OK F:\win11cat\build\w11cat-watch.exe (439808 bytes)`
  - watcher SHA-256 `e7b48614b77f57d06fab2be40440b87f2c8d1c699572c1ddc1a57654a1ee6032`
- `src/w11cat/watch/expected_dll_hash.h` 已由脚本更新为上述新 DLL 哈希；watcher 仅因嵌入哈希变化重建（生成物大小不变，注入逻辑/ABI 未改）。
- 按要求未更新 `dist/`、`release/release.json`、README 或 Release；因此旧 `dist/` 与旧发布包仍对应上一版二进制，不以其校验通过作为阶段 2 条件，也未伪造旧哈希。

## 3. 测试结果

- `tests/run_tests.ps1`：
  - `UNIT_TESTS pass=271 fail=0`（原 250，新增 21 项 AppRegistry 场景断言）
  - `SECURITY_TESTS pass=43 fail=0`
  - `WATCHER_TESTS pass=4 fail=0`
  - `BOOTSTRAP_TESTS pass=6 fail=0`
  - `INSTALL_TESTS pass=407 fail=0`
  - `LIFECYCLE_TEST PASS cycles=3 immediate=1`
  - `ALL_TESTS_PASSED`，退出码 0
- `TestAppRegistry` 新增场景对应任务书 §5：
  1. 连续相同完整快照：AppId 与 `PresentOrder` 稳定。
  2. VM 重建名称/原生分类不变：保持 AppId（原有 + 新增稳定断言）。
  3. 同 VM 改名：产生正确 rename 事件（原有覆盖）。
  4. 应用跨原生分类移动：保持身份并更新 nativeCat（原有 + `vmKey=0` 路径）。
  5. 同名应用分别分配 AppId、独立映射（模型 + 新增 `FindAllByName`/观察对齐断言）。
  6. 同名应用跨原生分类：无显式配置时按实例 `nativeCat` 分别回退；显式 `appDest`/自定义成员按名称作用于所有同名实例；名称兼容路径取首个 present 实例。
  7. `vmKey == 0`：名称+分类回退匹配、跨分类按名称保持身份、同名仍分配不同 AppId。
  8. 缺席 1/2 轮后重新出现：身份保留、缺席计数清零。
  9. 连续三轮完整快照缺席：达到阈值剪枝（原有）。
  10. `Clear()` 后重新扫描：无旧 rename/absent 状态残留。
  11. `observationIds` 与输入观察数组严格一一对应（含重名与 `vmKey=0`）。

## 4. 实机冒烟验证（Windows 11 26300，StartMenu.dll 2610.22004.400.0）

测试方法：以新构建的 DLL/watcher 生成仅位于 `build/` 的临时本地测试包（匹配哈希的临时 `dist`/`release.json`，`sourceCommit=stage2-local-smoke`），通过安装器正常校验后安装；测试前备份配置，测试后卸载临时包、恢复原始配置并重装官方 v1.0.1 安装（临时包与临时元数据未提交）。交互通过 SendInput + 截图核对，日志取自 `%LOCALAPPDATA%\w11cat\logs\w11cat.log`。

### 4.1 已实测通过

1. **构建与注入**：新 DLL 通过 SHA-256 校验安装；`StartMenuExperienceHost` 加载 `C:\Users\Administrator\AppData\Local\w11cat\w11cat.dll`（最终构建 pid=1912；交互测试构建 pid=13644），日志 `[life] running`、Hook 全部成功。
2. **不完整快照保护**：宿主刚加载时出现 `[apply] incomplete snapshot: AllApps global pointer unavailable`，未调用 Update（当时 state apps=0）；后续完整快照 `[registry] snapshot apps=50 live=50 added=50 pruned=0 renamed=0 totalBefore=0 totalNow=50`。
3. **原生分类显示与初始应用列表**：改动前/后开始菜单卡片截图一致显示 5 个原生分类（高效工作、开发人员工具、其他、实用程序与工具、娱乐）与 2 个已有自定义分类（ai、娱乐）；首次完整快照枚举 9+3+23+11+4 = 50 个应用，与配置移动前原生列表一致。
4. **移出自定义分类**：右键 ai 卡片内 `DeepSeek Harness` 磁贴 →「将「DeepSeek Harness」移动到」→「其他」；配置 `appDest.DeepSeek Harness` 被清除、自定义 `ai` 成员由 6 减为 5；日志 `native cat=0 '其他' apps 23 -> 19`、`refresh custom group 'ai' -> 5 apps`；关闭并重新打开开始菜单后归属保持。
5. **移入自定义分类**：右键原生 `娱乐` 卡片内 `UU远程` 磁贴 → 移动到 `ai`；配置 `appDest.UU远程=custom:ai`，`ai` 成员变为 6，原生 `娱乐` 由 3 减为 2；关闭并重新打开开始菜单后归属保持；展开 ai 分类，磁贴顺序为 `WorkBuddy, WorkBuddy AI, Qoder CN, TRAE CN, ChatGPT, UU远程`，与配置 `c.apps` 顺序一致且全部正常显示。
6. **新建/添加/重命名/删除自定义分类**：通过分类菜单「新建分类…」创建 `SmokeTest` 卡片；通过「添加应用…」对话框勾选 `ChatGPT` 添加成功（`SmokeTest:ChatGPT`，`ai` 同步移除 ChatGPT）；通过「重命名分类…」改为 `Smoke2`；通过「删除分类…」确认删除后配置清理、ChatGPT 恢复原生 `开发人员工具`（apps 2 -> 3）；日志对应 `[cfg] CreateCustom/Rename/AddApp/DeleteCustom` 与 `[apply]` 同步记录。
7. **卡片预览与 overflow stack**：卡片预览截图正常；日志出现 `[card] sync key=cat:0 tiles=3 overflow=1 (desired=18)`，原生 overflow stack 对象复用逻辑保留；文件夹槽位通过既有 `SetGroupApps(keepFolders=true)` 保留非磁贴元素，逻辑未改（本机当前分类无显式文件夹样本可单独断言）。
8. **右键菜单**：磁贴原生菜单正常弹出并追加「将「…」移动到」与「w11cat 分类管理」；卡片菜单显示「分类: … / 打开分类 / 重命名分类… / 自定义图标… / 添加应用… / 移除应用… / 删除分类… / 新建分类…」，各项操作实测可用。
9. **关闭/重开与连续扫描剪枝**：在多次关闭/重开开始菜单和上述移动/新建/删除操作期间，每轮完整快照均记录 `apps=50 live=50 added=0 pruned=0`（间隔约 1 秒，持续数十秒、远超 3 个完整快照阈值），无应用突然消失或剪枝误删；自定义分类中的应用由自定义分组观察保持存活。
10. **稳态日志**：最终构建仅在 `RegistryUpdate.anyChange` 时记录 `[registry]` 摘要，稳态连续扫描不再刷屏。

### 4.2 未覆盖 / 无法实测项

- **同名真实应用实例**：本机开始菜单快照中未发现同名不同 VM 的真实应用样本，未能做真实重名实例的实机合并验证；该路径由 `TestAppRegistry` 模型断言（不同 AppId、分别观察、跨分类配置语义）及 `ApplyPass` 中按 vmKey/AppId 建立独立 VM 映射与重复 AppId 拒绝校验覆盖。
- **不完整快照故障注入**：无真实 StartMenu 故障源可安全制造 `get_CategoryId`/`get_Apps`/磁贴名读取失败，仅通过代码路径与初始 AllApps 指针不可用场景验证“记录并跳过 Update”；未在实机强制各分支。
- **文件夹槽位**：当前分类快照未发现可识别的套件/文件夹非磁贴元素样本，未做展开文件夹槽位的实机截图核验；`SetGroupApps` 的 `keepFolders` 路径保持原算法未改。
- **重命名/剪枝配置迁移**：按任务书阶段 2 边界未接入 `category_model`，未触发真实应用改名/卸载后的配置迁移或清理；事件仅写入诊断日志。
- **临时测试包**：实机验证后已卸载临时包并恢复原始配置与官方 v1.0.1 安装；临时包仅位于已忽略的 `build/` 并已清理，未进入版本库。

## 5. 范围确认与遗留

- 正式 DLL 构建源列表包含 `model/app_registry.cpp`，不包含 `model/category_model.cpp`；`w11cat.cpp` 中旧 `g_apps` / `g_appOrder` / `AppReg` 已无残留。
- `g_appVms` 仅包含当前完整快照中存在的 AppId；`ResetRuntimeStateForInit` 同时清空 `g_appRegistry` 与 `g_appVms`；所有访问在 `g_cfgMu` 下。
- `dist/`、`release/release.json`、README、Release/GitHub Actions 未改，也未创建任何 Release；阶段 3 CategoryModel 生产接入未开始。
