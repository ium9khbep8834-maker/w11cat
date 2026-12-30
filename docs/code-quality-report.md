# w11cat 代码治理报告（进行中）

> 本文件按任务书「实施顺序与每阶段交付」逐阶段记录：源码盘点 → 安装/进程治理 → 模型接入 → 分层 → 性能 → 安装产品化。每个阶段的代码改动与其文档在同一批提交里更新；未完成的阶段不会写成已完成。

## 0. 基线

- 起点提交：`28c6b63`（tag `v1.0.1`，与 GitHub `origin/master` 一致）
- 构建：zig 0.15.2 + Windows SDK 10.0.22621.0（`tools/build_zig.ps1`；`tools/build.ps1` 为可选 MSVC 备用脚本）
- 阶段 0 时的测试基线：unit 245 / security 43 / watcher 4 / bootstrap 6 + lifecycle PASS（`tests/run_tests.ps1` → `ALL_TESTS_PASSED`）

## 1. 阶段 0：源码盘点（2026-12-30）

### 1.1 正式构建实际使用的文件

DLL（`tools/build_zig.ps1` 的 `$dllSources` + MinHook 目标文件）：

| 文件 | 职责 |
|---|---|
| `src/w11cat/w11cat.cpp`（~2900 行） | Hook 安装/回调、数据引擎（扫描/应用分类）、视觉层、配置变更操作、对话框、右键菜单、UI 线程调度、worker 生命周期 |
| `src/w11cat/core/log.cpp` | 限频日志文件（SRWLOCK、轮转） |
| `src/w11cat/platform/file_utils.cpp` | 路径规范化 `SafeLocalPath`、UTF-8/16 转换、`IsValidUtf8`、原子写/分块读 |
| `src/w11cat/model/json.cpp` | 有界严格 JSON 解析与转义 |
| `src/w11cat/storage/config_store.cpp` | 配置 schema v2、版本迁移、只读保护、损坏备份、序列化 |
| `src/w11cat/ui/image_loader.cpp` | WIC 图标解码（大小/尺寸/像素上限 + 缓存） |
| `src/w11cat/rva_table.h`、`image_limits.h`、`runtime/lifecycle_core.h` | 头文件：RVA 与机器码签名、图像限制、生命周期纯决策 |
| `third_party/minhook/src/*` | 静态编译的 MinHook（BSD-2） |

watcher（`w11cat-watch.exe`）：`watch/w11cat_watch.cpp` + `sha256.h`、`inject_policy.h`、`expected_dll_hash.h`（由构建生成内嵌哈希）。

**存在但阶段 0 时未进入生产 DLL 的模块**：`model/app_registry.cpp`、`model/category_model.cpp` —— 仅被 `tests/run_tests.ps1` 编译进 `unit_tests.exe`；`w11cat.cpp` 不引用它们。这是阶段 2/3 要解决的核心问题。

### 1.2 正式构建不使用的工具分类

| 类别 | 文件 |
|---|---|
| 正式构建/发布 | `build_zig.ps1`、`make_release.ps1`、`verify_release.ps1`、`install.ps1`、`uninstall.ps1`、`security-common.ps1`（公共库） |
| 开发辅助（随安装包部署但仅作旧版回退） | `watch.ps1`（旧 PowerShell watcher；1.0.1 起仅旧快捷方式使用）、`ui.ps1`（SendInput 自动化，安装脚本不再调用） |
| 开发辅助（仓库内） | `inject.ps1`、`cycle.ps1`、`shot.ps1`、`shotstart.ps1`、`startstate.ps1`、`cropshot.ps1`、`watch.ps1` |
| 研究/反汇编辅助 | `disasm.py`、`pdb_dl.py`、`pdb_symbols.py`、`symdb.py`、`syms.py` |
| 备选构建 | `build.ps1`（MSVC，需 `-MsvcDir` 或 `W11CAT_MSVC_DIR`） |
| 测试 | `tests/run_tests.ps1`、`unit_tests.cpp`、`lifecycle_test.cpp`、`test_security.ps1`、`test_watcher.ps1`、`test_bootstrap.ps1`、`test_install.ps1` |

### 1.3 `w11cat.cpp` 全局状态与访问线程（阶段 0 现状）

| 状态 | 所属 | 访问线程 | 保护 |
|---|---|---|---|
| `g_cfg`、`g_cfgPath`、`g_configReadOnly` | 配置 | UI 线程写、Hook 回调读 | `g_cfgMu`（recursive_mutex） |
| `g_apps` `map<wstring, AppReg{name, nativeCat, vm}>`、`g_appOrder` | 旧应用注册表 | UI 线程（`ApplyPass` 写） | 实际在 `g_cfgMu` 下访问（ApplyPass / SyncCardItems / 菜单点击） |
| `g_nativeNames` | 原生分类名缓存 | UI 线程 | `g_cfgMu` |
| `g_customGroups`、`g_customPtrToKey`、`g_ccImplByKey`、`g_implByInner` | 自定义分组 WinRT 对象/ABI 映射 | UI 线程 | `g_cfgMu` |
| `g_dirtyKeys` | 视觉层需要接管的卡片键集合 | UI 线程 | `g_cfgMu` |
| `g_uiTask` + `g_taskMu` + `g_uiSeq` | UI 任务单槽 | worker 投递、UI 线程执行 | `g_taskMu`，`g_uiSeq` 串行化投递 |
| `g_state`、`g_hookActive`、`g_stopEvent`、`g_workerThread`、`g_lifeMu`、`g_mhInitialized` | DLL 生命周期 | DllMain/worker/卸载线程 | atomic + `g_lifeMu` |
| `g_menuVisible`、`g_coreHwnd`、`g_pendingDialogOp`、`g_pendingPickOp`、`g_dialogHiding`、`g_pickerBusy`、`g_smokeApplied`、`g_nativeMenuMu` | UI/菜单/对话框 | UI 线程（`g_nativeMenuMu` 串行化原生菜单） | 部分 atomic |
| `g_supportedVersion`、`g_base`、`g_startMenuSize`、RVA 函数指针 | 运行时地址 | 初始化一次后只读 | 无 |
| `g_dirty`、`g_lastApplyMs`、`g_lastSummary` | 调度/日志 | 多线程 | atomic |

### 1.4 重复实现与旧逻辑清单（阶段 0 确认仍在生产路径运行）

| 重复/旧实现（位置） | 新模型中的对应物 | 状态 |
|---|---|---|
| `EffectiveDest(appName)`（w11cat.cpp:443） | `category_model::EffectiveDestByName` / `EffectiveDestKey` | 并存，旧实现被 ApplyPass/DesiredAppsForCustom/菜单/对话框调用 |
| `DesiredAppsForCustom(c)`、`DesiredNamesFor(key)`、dirtyKeys 计算（ApplyPass:663-687） | `category_model::BuildDesiredState`（输出 `customGroups/nativeGroups/dirtyKeys/nativeChanges`） | 并存 |
| `CurrentDisplayNameFor(key)`（746） | `category_model::DisplayNameForGroup` | 并存（UpdateCard 里还有一份内联等价逻辑） |
| `AddAppToCategory` / `RemoveAppFromCategory` / `CreateCustomCategory` / `DeleteCustomCategory`（1028-1095） | `category_model::ConfigAddAppToCategory` / `ConfigRemoveAppFromCategory` / `ConfigCreateCustom` / `ConfigDeleteCustom`（另有 `ConfigMigrateAppRename`、`PruneConfigReferences` 尚无调用点） | 并存 |
| `g_apps`/`g_appOrder` 的手工注册/改名跟随/剪枝（ApplyPass:630-641） | `model/app_registry.h` 的 `AppRegistry::Update`（vmKey→名称+原生分类→名称 三级匹配、同名不合并、连续 3 轮缺席剪枝） | 并存；新模型只被单测调用 |
| `GetDisplayName_Hook` 与 `GetZoomedName_Hook`（362 起） | 共用 `DisplayNameFor` 回调逻辑 | 待阶段 5 合并 |
| 文本日志 `[scan]`/`[state]` 计数引用 `g_apps.size()`/`g_appOrder.size()` | `AppRegistry::PresentCount()/PresentOrder()` | 随阶段 2 迁移 |

### 1.5 主要风险（对应任务书）

1. 安装器在阶段 0（v1.0.1）会在开始时无条件清理 `.backup-*`/`.stage-*`，没有事务状态与中断恢复；无法确认归属的 watcher 会被当作本项目进程结束（按名称推断）。
2. 模型层（AppRegistry / CategoryModel）未进入生产 DLL；分类归属存在两套逻辑。
3. `ApplyPass` 在一个 `g_cfgMu` 递归锁内完成原生读取、注册表更新、期望计算与 WinRT 集合修改。
4. `g_uiTask` 为单任务槽，依赖 `g_uiSeq` 串行化；超时后的任务与卸载之间的所有权关系未形式化。
5. `image_loader` 缓存到上限后整体清空（非 LRU）。
6. 安装入口依赖 GitHub Release 资产 + 同源 SHA256SUMS（无独立信任锚），无镜像/备用源机制。
7. 版本号散落在 README、install.ps1、make_release.ps1、tests、release.json。

## 2. 阶段 1：安装升级与进程管理（2026-12-30）

### 2.1 修改文件清单

- `tools/security-common.ps1`：新增安装事务与进程身份库
  - `New-W11CatTransaction` / `Read-W11CatTxState` / `Write-W11CatTxState` / `Set-W11CatTxPhase` / `Remove-W11CatEmptyTxnRoot`
  - `Invoke-W11CatFileDeploy`：`Preparing → Staging → BackingUp → Deploying → Verifying → Committed`；任一阶段失败 → `Invoke-W11CatTxRollback` 回滚到逐文件旧内容；回滚失败保留事务目录（`Failed`）供下次重试
  - `Invoke-W11CatTransactionRecovery`：下次安装开始时处理遗留事务：`Committed` 仅清理备份（被占用则延后、不阻塞）；`Preparing/Staging` 直接丢弃（未触碰安装文件）；`BackingUp/Deploying/Verifying/RolledBack/Failed` 回滚旧版本；状态不可读或回滚失败 → 停止安装并保留备份
  - `Get-W11CatWatcherInfo` / `Stop-W11CatWatchers` / `Wait-W11CatWatcherReady`：watcher 归属三要素（pid + 规范化可执行路径 + 进程创建时间）；`watch.state` 诊断文件；无法确认一律保留并记录
  - `Test-W11CatOwnedResidueDir` / `Remove-W11CatLegacyResidue`：旧版 `.backup-*`/`.stage-*` 仅在确属 w11cat 且新版本已提交后清理
- `src/w11cat/watch/w11cat_watch.cpp`
  - 单例互斥体由全局 `Local\w11cat_watch_singleton` 改为按安装目录派生的 `Local\w11cat_watch_<FNV64(规范目录)>`（同目录仍单实例，不同安装/会话互不阻塞）
  - 写入 `watch.state`（`pid/exe/dll/dll_sha256/started_utc/updated_utc/injected_pid`），启动时与注入成功后更新；安装器据此确认“本次安装的 watcher 已启动”
- `tools/install.ps1`
  - 开始安装不再删除任何 `.backup-*`/`.stage-*`；仅在“非 w11cat 目录”判断时识别自有残留
  - Step 5：按身份结束本安装 watcher（`Stop-W11CatWatchers`）；执行 `Invoke-W11CatTransactionRecovery`；`Invoke-W11CatFileDeploy` 事务部署（暂存校验、逐文件备份、部署、回读校验、ACL/身份标记/产物哈希复核）；提交后才清理旧残留
  - Step 7：`Start-Process -PassThru` 后 `Wait-W11CatWatcherReady`，记录 pid / exe / `watch.state` 中的 DLL 哈希并核对；不再用“同名进程存在”或发送 Win 键判定成功
- `tools/uninstall.ps1`：结束 watcher 改用 `Stop-W11CatWatchers`（只结束已确认归属的，其余保留并记录）；清理自有 `.txn` 与确认归属的旧 `.backup-*`/`.stage-*`；`watch.state` 列入自有文件
- `tests/test_install.ps1`（新增，接入 `tests/run_tests.ps1`）：40 项断言

### 2.2 升级与恢复状态说明

- 事务目录：`<InstallDir>/.txn/<UTC 时间戳>-<随机>/`，内含 `state.json`、`new/`（暂存新文件）、`old/`（旧文件备份）。
- `state.json` 记录：`schema/stamp/version/sourceCommit/phase/error/startedUtc/updatedUtc/files[]`，每个文件记录 `name/existed/preSha/newSha`。
- 回滚判定：`existed=true` → 从 `old/` 复制回目标并校验 `preSha`；`existed=false` → 仅当目标内容等于 `newSha` 时删除（若内容异常则保留并报错）。
- 异常中断恢复矩阵（均有测试）：

| 中断时阶段 | 下次安装动作 | 结果 |
|---|---|---|
| Preparing / Staging | 丢弃事务目录 | 安装目录未改动 |
| BackingUp（部分旧文件已移入 old/） | 回滚 | 已移动的恢复，未移动的保持 |
| Deploying（旧已备份、新部分写入） | 回滚 + 删除仅新增的文件 | 恢复旧版本 |
| Committed（旧备份未清理） | 仅清理备份目录 | 已部署的新版本不动 |
| 状态文件损坏 / 回滚缺备份 | **停止安装**，保留事务目录并报出文件 | 不覆盖任何文件 |

### 2.3 测试

- `tests/test_install.ps1`：deploy 成功；校验失败回滚（逐文件哈希比对旧内容）；BackingUp/Deploying/Committed 三种中断恢复；状态损坏停止并保留备份；回滚缺备份停止并指出文件；legacy 残留只删自有；真实 watcher（dist 二进制）在临时目录启动 → `watch.state` 生成 → `Wait-W11CatWatcherReady` 确认 → 其他安装目录不认领该进程（`Unknown`）→ `Stop-W11CatWatchers` 结束并确认退出。
- 实机（本机，非管理员会话）：升级安装两次、重复安装、失败前置场景验证：
  - 安装日志：`stopped watcher pid=16584 evidence=path`；`watcher started pid=16092 exe=...\w11cat-watch.exe dllSha=56d30945...`；`install done watcherPid=16092 watcherOk=True injected=1`。
  - 旧版（1.0.1 之前）遗留的、进程路径不可读且无 `watch.state` 的 watcher（pid 18160）按规则**保留不结束**并记录 `kept unconfirmed w11cat-watch pid=18160`；它锁住的旧备份事务在后续安装中显示为 `cleanup deferred`，不阻塞安装。
  - 重复安装：恢复阶段识别既有 `Committed` 事务，已提交部署不受影响。

### 2.4 阶段 1 未覆盖/如实说明

- 真实“断电/杀进程”式中断通过手工构造事务目录与失败注入模拟，未做真实断电测试。
- 非管理员会话无法删除登录计划任务（Windows 权限限制），卸载提示以管理员身份重跑；安装器复用已指向本安装的任务。
- 旧版遗留 watcher 若进程路径不可读且无 `watch.state`，按规则不结束；新版 watcher 使用按目录互斥，不受其阻塞。

## 2.5 阶段 1 补充审查修复（评审后）

评审提出的 7 个边界问题（卸载事务保护、watcher 停止确认、互斥体错误处理、遗留目录归属、Committed 恢复验证、状态文件写入、测试交付）的修复记录、新增测试与实机结果见 [docs/audit-stage1-supplement.md](audit-stage1-supplement.md)。

- 测试计数更新：C++ 单测 245 → **250**；`tests/test_install.ps1` 40 → **97**；其余套件不变。
- 本轮未改动的模块：AppRegistry / CategoryModel / `w11cat.cpp` / 安装下载与信任链。

## 3. 阶段 2/3：模型层接入（见后续提交）

（本文件在阶段 2/3/4/5/6 完成后继续更新。）
