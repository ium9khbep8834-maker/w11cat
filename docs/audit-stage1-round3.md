# w11cat 阶段 1 第三轮边界修复报告

- 基线提交：`76cf5d5cb5a441c89d72827f080571ae8149bc68`（工作分支实际 HEAD 为仅刷新元数据的 `b0ae9b2`，代码基线等同于 `76cf5d5`）
- 目标分支：`master`
- 范围：阶段 1 安装/卸载/事务辅助函数与测试；**未修改** AppRegistry、CategoryModel、`w11cat.cpp`、Windows 注入 ABI、下载体系、Release 策略或 `release/release.json`
- 构建产物：DLL 仍为 `56d30945d61b6f08e6857af2f6ac79c5c9596b49522b954222ab1de14a607e92`，watcher 仍为 `b571cb1adef57a344c530f71758cc34113374cdeb706058d118abf47f6079ff8`（本轮无 C++ 改动）

## 1. 事务清单缺失/损坏导致备份误删

### 修改文件与内容

- `tools/security-common.ps1`
  - `Read-W11CatTxState`：不再把缺失的 `files` 属性补齐为 `@()`；缺失属性保留为缺失，交由清单校验拒绝。
  - 新增 `Get-W11CatTxManifestProblems -State -TxDir`：统一校验
    - `files` 属性是否存在、是否为数组；
    - 每条记录必需字段 `name/existed/preSha/newSha`、`existed` 是否为布尔；
    - 文件名是否合法（禁止路径分隔符、`.`、`..`、空名）、是否重复；
    - `newSha` 是否 64 位十六进制；`existed=true` 时 `preSha` 是否 64 位十六进制；
    - `old/` 目录是否存在、是否为目录，递归扫描其中是否存在子目录、重解析点，以及**未登记备份文件**（文件名不在 `existed=true` 记录集合中）。
  - `Invoke-W11CatTxRollback`：入口先执行清单校验；不通过时直接返回 `Ok=$false`，不触碰安装目标文件、不删除任何备份。
  - `Invoke-W11CatTransactionRecovery` / `Invoke-W11CatUninstallTxnGuard`：
    - `BackingUp/Deploying/Verifying/RolledBack/Failed` 阶段先做清单校验，失败则保留整个事务目录并报错（安装器中止部署，卸载器跳过程序文件删除）；
    - 正常早期失败（`files` 属性存在且为空数组、`old/` 为空、目标文件未被触碰）仍可安全清理，不被一律阻断；
    - 新增共享判定 `Test-W11CatCommittedTransaction`，供安装恢复与卸载守卫共用：
      - 清单缺失/为空/结构错误/存在未登记备份 -> `invalid`，保留备份并报错，绝不递归删除事务目录；
      - 已部署文件逐项匹配 `newSha` 且清单/备份一致 -> `verified` 才允许清理；
      - 部署文件缺失或哈希不符 -> 再按 `superseded` / `orphaned` / `unknown` 分类，均保留备份（`unknown` 报错）。

### 新增测试（`tests/test_install.ps1` §12）

| 用例 | 输入 | 断言 |
|---|---|---|
| `m-nofiles` | 可解析 JSON 但缺 `files` 属性，`phase=Failed`，`old/w11cat.dll` 存在 | Recovery 与 Guard 均失败；事务目录存在；备份字节不变；目标 DLL 未变 |
| `m-emptybackup` | `files=[]`，`phase=Deploying`，`old/w11cat.dll` 存在 | 同上 |
| `m-partial` | 清单仅登记 DLL，但 `old/` 另有未登记 `watch.ps1` | 同上，错误含 `unregistered backup` |
| `m-duplicate` | 两条同名记录 | 同上，错误含 `duplicate` |
| `m-badsha` | `newSha="zz"` | 同上，错误含 `invalid newSha` |
| `m-badname` | `name="../evil.txt"` | 同上，错误含 `invalid manifest name` |
| `m-missingfield` | 缺 `preSha` 字段 | 同上，错误含 `missing field preSha` |
| `m-phase *` | 缺 `files` 属性分别覆盖 `BackingUp/Deploying/Verifying/RolledBack/Failed` | 均失败并保留备份 |
| `m-early` | `files=[]`、`old/` 为空、`phase=Failed` | Recovery 与 Guard 均成功清理（正常早期失败不被阻断） |
| `m-comm-extra` | `Committed` 已部署文件匹配 `newSha`，但 `old/` 含未登记 `watch.ps1` | Recovery 与 Guard 均报错，事务目录与未登记备份保留 |

## 2. CIM 查询失败被误判为 watcher 已退出

### 修改文件与内容

- `tools/security-common.ps1`
  - 新增 `Invoke-W11CatProcessQuery -Filter -ProcessQuery`：把“查询成功且无进程”和“查询本身抛错”拆成 `Ok/Processes/Error`；默认仍为 `Get-CimInstance Win32_Process -Filter ... -ErrorAction Stop`，测试可注入 `ProcessQuery` ScriptBlock，不改变生产默认行为。
  - `Get-W11CatWatcherInfo`：返回 `EnumerationOk/Status/Error`；查询失败时 `EnumerationOk=false, Status='query-failed'`，不再表现为空进程列表；支持 `-ProcessQuery`。
  - 新增 `Get-W11CatProcessInstanceVerdict`；`Test-W11CatProcessInstance` 查询失败返回 `'unknown'`（不是 `'gone'`），仍按进程名 + 创建时间 + 可执行路径复核 PID 复用。
  - `Stop-W11CatWatchers`：
    - 枚举失败 -> `Failed` 记录 `process enumeration failed: ...`，不结束任何进程；
    - 复核失败 -> `Failed`，不调用停止动作；
    - 停止后轮询只在**查询成功且确认实例已退出/PID 被复用**时才计为 `stopped`；轮询查询失败 -> `Failed`（`cannot confirm exit because process query failed`），不计入 `Stopped`；
    - 只有确认退出的进程才进入 `Stopped`，不再保留 `stop-requested` 中间态作为“已停止”。
  - 新增 `Invoke-W11CatPreDeployWatcherStop`：安装器部署前闸门，`Ok=$false` 表示无法确认旧 watcher 退出。
  - `Wait-W11CatWatcherReady`：查询失败记录原因并继续等待，不再误报“进程已退出”；支持 `-ProcessQuery`。
- `tools/install.ps1`
  - 第 5a 步改用 `Invoke-W11CatPreDeployWatcherStop`，`-not $wGate.Ok` 时记录日志并 `throw`，发生在任何文件部署之前；
  - 旧版 PowerShell watcher 的 `Get-CimInstance` 改为 `-ErrorAction Stop` 包裹，查询失败同样记录并 `throw`，不进入部署。

### 新增测试（§13）

- 枚举阶段 CIM 抛异常：`EnumerationOk=false`、`Status=query-failed`、`Error` 保留原因；`Stop-W11CatWatchers` 返回 `Failed`、`Stopped` 为空、未调用停止动作；预部署闸门 `Ok=false`。
- 身份复核阶段 CIM 抛异常：`Failed` 记录重核失败；未调用停止动作；`Stopped` 为空。
- 停止后退出确认查询抛异常：`Failed` 记录无法确认退出；`Stopped` 为空（不报告为已停止）；停止动作只调用一次；预部署闸门 `Ok=false`。
- 查询成功且无进程：`EnumerationOk=true`、`Status=ok`、`Confirmed=0`；`Stop` 无失败、无停止。
- 直接调用 `Test-W11CatProcessInstance -ProcessQuery { throw }` 返回 `unknown`（不是 `gone`）。
- 静态校验 `tools/install.ps1`：预部署闸门调用位于 `Invoke-W11CatFileDeploy` 之前且二者之间存在中止分支（`throw`）。
- 原有真实 watcher 测试继续验证 PID 复用（不同创建时间/不同路径）返回 `reused` 且不结束非本安装进程。

## 3. 旧残留目录归属证明收紧

### 修改文件与内容

- `tools/security-common.ps1`
  - `Get-W11CatTrustedArtifactHashes`：从**有效** `install.json` 的 `artifacts` 读取所有已知工件名（`w11cat.dll`、`w11cat-watch.exe`、`watch.ps1`、`uninstall.ps1`、`security-common.ps1`、`SHA256SUMS.txt`、`release.json`）的合法 SHA-256；`SHA256SUMS.txt` / `release.json` 补充二进制哈希。旧格式标记只记录两个二进制，脚本没有可信哈希。
  - `Test-W11CatOwnedResidueDir`：
    - 证据 A（快照）要求 `install.json` 的产品与 `installDir` 匹配给定安装目录，且**目录内除 `install.json` 外的每个文件**都在快照 `artifacts` 中有合法哈希并实际匹配；至少验证到一个二进制才算通过；旧格式标记下存在脚本等未登记文件时直接拒绝。
    - 证据 B 要求目录内**每个文件**名称均在可信哈希表中且实际哈希匹配；未知名称、无可信哈希的脚本/清单、子目录、重解析点一律拒绝。
    - 任何未证明的目录保留并报告。
- `tools/install.ps1`
  - 生成 `install.json` 时为**全部部署文件**（dll、watcher、watch.ps1、uninstall.ps1、security-common.ps1、SHA256SUMS.txt、release.json）写入 `artifacts.<name>.sha256`，兼容旧格式（旧标记只验证二进制，含脚本的旧残留目录因缺证据被保留）；`Test-W11CatCurrentInstallSelfConsistent` 仍校验 dll/watcher，不受影响。
- `tools/uninstall.ps1` 复用同一 `Test-W11CatOwnedResidueDir` 逻辑，无需单独改动。

### 新增测试（§14）

- 合法 `install.json` + 正确 DLL + 被替换的 `watch.ps1` -> 拒绝并保留原文件。
- 合法 `install.json` + 正确 watcher + 被替换的 `uninstall.ps1` -> 拒绝并保留原文件。
- 合法 `install.json` + 正确 DLL/watcher + 被替换的 `security-common.ps1` -> 拒绝并保留原文件。
- 所有已知文件名齐全、新格式快照覆盖全部文件哈希，但其中一个文件哈希不符 -> 拒绝并保留原文件。
- 新格式完整快照（全部文件哈希匹配）-> 正确识别并在提交后删除；`Remove-W11CatLegacyResidue` 计数 `Removed=1, Kept=4`。
- 原有 §8 用例（含自洽旧格式快照、可信哈希、混入未知文件、同名异哈希、子目录、外来目录、仅脚本无证据）全部保持通过。

## 4. orphaned 状态判断收紧

### 修改文件与内容

- `tools/security-common.ps1`
  - 新增 `Get-InstallMarkerInfo -InstallDir`：区分 `absent`（`install.json` 真正不存在）、`valid`（可解析且 product=`w11cat`、installDir 匹配）、`invalid`（非普通文件/超 64KB/JSON 损坏/截断/为空/读失败）、`mismatch`（product 或 installDir 不匹配）。
  - 新增 `Get-W11CatInstalledStateKind`：返回 `none`（标记真正不存在且 DLL/watcher 不存在）、`installed`（有效标记）、`unknown`（标记损坏/不匹配，或有二进制但无标记）。
  - `Test-InstallDirOwned`、`Test-W11CatCurrentInstallSelfConsistent` 改为基于 `Get-InstallMarkerInfo`。
  - `Test-W11CatNoInstalledState` 只在 Kind=`none` 时为真；损坏/截断/身份不匹配的 `install.json` 归为 `unknown`，不再被当作无安装状态。
  - `Test-W11CatCommittedTransaction` 中部署失配时：当前安装自洽 -> `superseded`；`Test-W11CatNoInstalledState` 为真（真正无标记无二进制）-> `orphaned`；其余（含损坏标记）-> `unknown` 报错并保留备份。安装恢复与卸载守卫共用。

### 新增测试（§15）

- `install.json` 不存在且 DLL/watcher 不存在：`Get-InstallMarkerInfo=absent`、`Test-W11CatNoInstalledState=true`、Kind=`none`；Committed 失配事务在 Recovery/Guard 均非致命并记录 `orphaned`，备份保留。
- `install.json` 存在但内容不是合法 JSON -> marker=`invalid`、Kind=`unknown`、`NoInstalledState=false`；Recovery/Guard 均失败，错误含 `unknown`，备份字节完全不变。
- `install.json` 存在但内容被截断 -> 同上。
- `install.json` 存在但 `product` 不匹配 -> marker=`mismatch`、Kind=`unknown`；均失败并保留备份。
- `install.json` 存在但 `installDir` 不匹配 -> 同上。

## 5. 回归验证与实际输出

执行命令（`F:\win11cat`，PowerShell 5.1）：

- `tools/build_zig.ps1`：`ZIG_BUILD_OK`（DLL 792576 字节，SHA-256 `56d30945…607e92`）、`WATCH_BUILD_OK`（439808 字节）
- `tests/run_tests.ps1`：
  - `UNIT_TESTS pass=250 fail=0`
  - `SECURITY_TESTS pass=43 fail=0`
  - `WATCHER_TESTS pass=4 fail=0`
  - `BOOTSTRAP_TESTS pass=6 fail=0`
  - `INSTALL_TESTS pass=261 fail=0`（本轮新增 164 项，原 97 项）
  - `LIFECYCLE_TEST PASS cycles=3 immediate=1`
  - `ALL_TESTS_PASSED`，exit 0
- `tools/verify_release.ps1`：`VERIFY_OK`，exit 0

### 失败分支备份保留证据

- `tests/test_install.ps1` 的 `Test-BadTxnCase` 对每个坏事务用例（缺清单、空清单有备份、部分清单+未登记文件、重复名、非法名、无效 SHA、缺字段、五种回滚阶段）同时调用 `Invoke-W11CatTransactionRecovery` 与 `Invoke-W11CatUninstallTxnGuard`，逐项断言 `Ok=$false`、事务目录仍存在、`old/` 中备份文件 SHA-256 与调用前一致、安装目标 DLL SHA-256 未变化。
- `m-comm-extra` 断言 Committed 校验失败时未登记备份 `old/watch.ps1` 仍存在。
- `Invoke-MarkerUnknownCase` 断言未知标记场景下 Committed 事务备份存在且内容逐字节相同。

### 实机结果（本机非管理员会话）

1. **升级安装**（`tools/install.ps1`，exit 0）：识别并结束本安装 watcher `pid=7872 (evidence=path)`；旧版无法确认归属的 watcher `pid=18160` 保留并记录；上一轮遗留的 `.txn/20261230T062058Z-e7d9713e` 因部署文件已被新版覆盖判定为 `superseded`，备份保留不删；部署成功后 `install.json` 的 `artifacts` 包含全部 7 个文件；新 watcher `pid=3044` 启动确认（`dllSha=56d30945…`），宿主注入 1 个进程。
2. **卸载**（已安装目录的 `uninstall.ps1 -Unattended -KeepData`，exit 0）：守卫对遗留事务输出 `superseded` 警告并保留备份；删除全部自有程序文件与启动快捷方式/注入宿主，保留配置；安装目录因保留的 `.txn` 与更高权限遗留进程而保留；计划任务在当前非管理员会话无法删除，脚本提示需管理员重跑（既有 Windows 限制，未变）。
3. **重装**（`tools/install.ps1`，exit 0）：卸载后 `install.json`/二进制均不存在，遗留 Committed 事务被判定为 `orphaned committed transaction backup kept`，不阻塞安装且备份保留；重新写入包含全部 7 个文件哈希的 `install.json`，新 watcher `pid=16736` 确认启动并注入宿主 `pid=10580`。

### 当前环境无法实测的分支

- 真实 CIM/WMI 服务故障：通过可注入的 `ProcessQuery` ScriptBlock 在离线测试中覆盖枚举/复核/退出确认三类失败，未在生产环境停止 WMI 服务制造真实故障。
- 真实断电或进程在 `Write-W11CatTxState` 写盘中途被终止：以磁盘上构造的缺失/截断/错误清单事务目录模拟；未做物理断电测试。
- 卸载守卫在坏事务下“跳过程序文件删除并 exit 1”的完整 `uninstall.ps1` 端到端：`Invoke-W11CatUninstallTxnGuard` 的拒绝路径已由离线测试逐项断言；实机卸载验证的是非阻断的 `superseded` 路径。
- 真实磁盘权限导致的备份文件删除失败（`locked`）分支沿用上一轮逻辑，本轮未新增故障注入。

## 6. 行为变化与兼容性风险

- 事务回滚/卸载守卫对清单更严格：任何清单缺失、空清单或结构性错误、重复/非法记录、无效 SHA-256、未登记备份文件都会保留整个事务目录并返回失败，安装器会中止部署、卸载器会跳过文件删除；需要人工确认后处理。正常的早期失败事务（空清单且 `old/` 为空）仍可自动清理。
- 安装器在无法确认旧 watcher 已退出（查询失败、复核失败、超时仍存活）时会在文件部署前中止；此前“查询失败被当作无进程”的静默继续行为被移除。
- `Get-W11CatWatcherInfo` 新增返回字段 `EnumerationOk/Status/Error`，`Test-W11CatProcessInstance` 新增 `'unknown'` 返回值；现有调用方已适配，旧调用方若只判断 `'gone'`/`'same'` 需注意不要把 `'unknown'` 当作已退出。
- 新安装的 `install.json` 记录全部部署文件哈希（仍是 `product/version/installDir/installedAt/sourceCommit/artifacts` 结构，新增 artifacts 成员）；旧格式标记仍可被 `Test-InstallDirOwned` 与自洽校验识别，但旧格式残留目录若含脚本将因无哈希证据被保留而不自动删除。
- `install.json` 损坏/截断/身份不匹配现在归为 `unknown`，会使 Committed 失配事务的自动判定变为阻塞错误并保留备份；不会删除用户数据。
- 未修改阶段 2–6 范围：AppRegistry、CategoryModel、`w11cat.cpp`、下载体系、Release 策略与注入 ABI 均未改动。

## 7. 最后一轮补充修复（P1/P2，2026-12-30 15:12）

### 7.1 P1：回滚前验证备份文件哈希

修改文件：`tools/security-common.ps1`（`Invoke-W11CatTxRollback`）。

- 回滚改为“先全量预检、后修改”：对每条记录在触碰任何安装目标文件之前完成校验，任一预检失败即返回 `Ok=$false`，`Restored/Removed/Unchanged` 为空，安装目标文件一个都不改。
- `existed=true` 且 `old/<name>` 存在：复制前先计算备份 SHA-256，必须等于记录中的 `preSha`；不符时记录 `backup content hash mismatch ... not copied`，禁止复制，保留事务目录与备份。
- `existed=true` 且备份不存在：只有当前目标文件存在且 SHA-256 等于 `preSha` 时才记为 `Unchanged`；目标缺失记录 `backup missing and installed file missing`，目标内容不同记录 `backup missing and installed file differs from previous version`，均回滚失败并保留事务目录。
- `existed=false` 的新增文件：目标存在且哈希等于 `newSha` 才计划删除；内容不符或哈希读取失败在预检阶段失败，不修改任何文件。
- 仍保留复制后目标哈希复核作为附加校验，但复制前验证已作为强制前置步骤，不以后置校验替代。
- `Committed` 路径不经过回滚，仍由 `Test-W11CatCommittedTransaction` 校验已部署文件与清单/备份一致性后决定清理，未破坏正常提交后的清理行为。

新增测试（`tests/test_install.ps1` §16，每个场景同时跑 Recovery 与 Guard）：

- 合法清单 + 备份内容与 `preSha` 不一致（目标为任意内容 / 目标等于 `newSha` / 另一阶段 Failed）→ 失败、目标哈希不变、备份字节不变、事务目录保留、错误含 `backup content hash mismatch`。
- 备份正确 + 目标为新版本 → 回滚成功并恢复为 `preSha`，事务目录清理。
- 备份缺失 + 目标已等于 `preSha`（Verifying）→ 成功按 `Unchanged` 处理并清理事务目录。
- 备份缺失 + 目标为其他内容 / 目标不存在 → 失败、目标哈希不变、事务目录保留，错误分别匹配 `backup missing and installed file differs` / `backup missing and installed file missing`。

### 7.2 P2：旧版 PowerShell watcher 停止后确认退出

修改文件：`tools/security-common.ps1`、`tools/install.ps1`、`tests/test_install.ps1`。

- 新增 `Get-W11CatLegacyWatcherInfo`：用可注入 `ProcessQuery` 枚举 `powershell.exe`/`pwsh.exe`，仅 CommandLine 含 `watch.ps1` 且包含当前安装目录 `watch.ps1` 路径的进程被确认；记录 PID、名称、创建时间；创建时间缺失的进程列入 `Unconfirmed` 不结束；查询失败返回 `EnumerationOk=false, Status=query-failed, Error`。
- 新增 `Get-W11CatProcessInstanceVerdict`/`Test-W11CatProcessInstance` 的 `ExpectedName` 参数（默认仍为 `w11cat-watch.exe`）以复用于 PowerShell 进程；停止前按 PID + 名称 + 创建时间复核，PID 复用返回 `reused` 且不结束。
- 新增 `Stop-W11CatLegacyWatchers` 与 `Invoke-W11CatPreDeployLegacyWatcherStop`：枚举/复核失败、停止请求抛错、停止后轮询查询失败、超时仍存活均进入 `Failed`；仅停止请求成功且轮询查询确认退出/PID 复用的进程进入 `Stopped`；未匹配或无关 PowerShell 进程不触碰；PID 复用记入 `Skipped` 不计已停止。
- `tools/install.ps1` 第 5a 步删除原有 `Stop-Process` 静默忽略循环，改用 `Invoke-W11CatPreDeployLegacyWatcherStop`：`Failed`/阻断时记录日志并 `throw`，位于任何文件部署之前。

新增测试（§17）：

- 枚举 CIM 查询抛异常：信息 `EnumerationOk=false`，Stop 报 `Failed enumeration failed`、未调用停止动作，预部署闸门 `Ok=false`。
- 正常停止并确认退出：确认 PID 与创建时间，停止动作调用 1 次，轮询后 `Stopped=1 (state=stopped)`、`Failed=0`，预部署闸门 `Ok=true`。
- 停止请求失败（抛 `access denied`）：`Failed` 含 `stop request failed`、未计入 `Stopped`，预部署闸门 `Ok=false`。
- 停止后仍存活：短超时轮询报 `still alive`，`Stopped=0`。
- 退出确认期间 CIM 查询抛异常：报 `cannot confirm exit ... query failed`，`Stopped=0`，预部署闸门 `Ok=false`。
- PID 创建时间不一致：停止动作未调用、`Stopped=0`、`Skipped=1`、`Failed=0`，不会被误杀。
- 无匹配旧版 watcher（无关 PowerShell 命令 / 空枚举）：不停止任何进程、无失败，预部署闸门允许继续。
- 静态校验 `install.ps1`：旧版 watcher 闸门调用位于 `Invoke-W11CatFileDeploy` 之前且二者之间存在中止分支（`throw`）。

### 7.3 本轮完整验证结果

- 构建：`tools/build_zig.ps1` → `ZIG_BUILD_OK`（DLL 792576 字节，SHA-256 `56d30945…607e92`）、`WATCH_BUILD_OK`（439808 字节）；DLL/watcher 二进制与注入 ABI 未变。
- `tests/run_tests.ps1`：`UNIT_TESTS pass=250 fail=0`、`SECURITY_TESTS pass=43 fail=0`、`WATCHER_TESTS pass=4 fail=0`、`BOOTSTRAP_TESTS pass=6 fail=0`、`INSTALL_TESTS pass=341 fail=0`、`LIFECYCLE_TEST PASS cycles=3 immediate=1`、`ALL_TESTS_PASSED`（exit 0）。
- `tools/verify_release.ps1`：`VERIFY_OK`（exit 0）。
- 实机（非管理员）运行新版 `tools/install.ps1`，exit 0：结束本安装 watcher `pid=16736`，旧版 PowerShell watcher 检查（无匹配进程）正常通过，事务恢复 superseded 备份保留，部署成功并启动新 watcher `pid=13572`，宿主注入 1 个进程。

### 7.4 当前环境无法实测的分支

- 真实旧版 `powershell.exe ... watch.ps1` 进程的停止/超时/查询失败：通过可注入 `ProcessQuery` 与 `StopAction` 在离线测试中逐场景模拟；本机实机只验证了“无匹配旧版 watcher 正常继续”和安装器整体流程，未真实启动旧版脚本 watcher 进行 kill/超时实机测试。
- 真实 CIM/WMI 服务故障：离线注入查询异常模拟，未停止系统 WMI 服务。
- 真实磁盘损坏/断电导致备份哈希不符：离线构造损坏备份文件模拟，未做物理损坏/断电测试。
- 真实权限拒绝停止旧版 PowerShell 进程：离线以停止动作抛异常模拟。

### 7.5 范围确认

本轮仅修改 `tools/security-common.ps1`、`tools/install.ps1`、`tests/test_install.ps1` 与本审查文档；未修改 `w11cat.cpp`、AppRegistry、CategoryModel、下载体系、Release 策略、DLL/watcher 二进制或注入 ABI。

## 8. 阶段 1 最终收尾（2026-12-30 15:25）

基线 `cebb166`。本轮仅补齐卸载器 watcher 停止闸门与事务备份目录枚举失败保护。

### 8.1 卸载器接入 watcher 停止闸门

修改文件：`tools/uninstall.ps1`。

- 删除原有直接 `Get-CimInstance ... -ErrorAction SilentlyContinue` 过滤并用 `Stop-Process ... -ErrorAction SilentlyContinue` 结束旧版 PowerShell watcher 的代码。
- 卸载流程第一步（任何破坏性清理之前）执行两类闸门：
  - `Invoke-W11CatPreDeployWatcherStop` 确认 C++ watcher 停止；
  - `Invoke-W11CatPreDeployLegacyWatcherStop` 确认旧版 PowerShell watcher 停止。
- 任一类出现进程枚举失败、身份复核失败、停止请求失败、退出确认失败或超时仍存活时：写入卸载日志 `watcher stop gate FAILED: ...`，提示未删除程序文件/事务备份/用户配置，`exit 1` 返回非零退出码并中止，不进入后续任务/快捷方式/宿主/配置/文件清理。
- 只结束经身份确认属于本安装的进程；PID 复用（名称/创建时间不匹配）返回 `reused` 不结束；无关 PowerShell 进程不会被确认或结束。
- 两类的 `Stopped` 仅在停止请求成功且轮询查询确认退出/PID 复用时计入；`Unknown`（无法确认归属）仍只警告保留。
- 新增可选测试隔离参数（默认值 `$null`/关闭即生产行为）：`-WatcherProcessQuery`、`-LegacyProcessQuery`、`-WatcherStopAction`、`-LegacyStopAction`、`-BackupEnumerator`、`-SkipSystemIntegration`；卸载事务守卫透传 `-BackupEnumerator`。
- 正常流程后续步骤保持原顺序：移除自启、停止已注入宿主、清理配置与日志（受 `-KeepData`/交互选择控制）、事务守卫 + 身份校验后删除本程序文件；计划任务失败提示中的任务名修正为 `w11cat`。

### 8.2 事务备份目录枚举失败关闭自动清理

修改文件：`tools/security-common.ps1`。

- 新增 `Get-W11CatBackupDirEntries -Path -BackupEnumerator`：默认使用严格枚举 `Get-ChildItem -LiteralPath ... -Force -Recurse -ErrorAction Stop`；任何枚举异常捕获为 `Ok=$false, Error=...`，不再用 `-ErrorAction SilentlyContinue` 把枚举失败当空目录；`BackupEnumerator` 可注入用于测试。
- `Get-W11CatTxManifestProblems` 增加 `-BackupEnumerator`：枚举失败记录 `backup directory enumeration failed: ...`，`Ok=$false`，绝不按空目录处理。
- `Invoke-W11CatTxRollback`、`Test-W11CatCommittedTransaction`、`Invoke-W11CatTransactionRecovery`、`Invoke-W11CatUninstallTxnGuard` 全部透传 `-BackupEnumerator`。
- Recovery 与 Uninstall Guard 的 `Preparing/Staging` 自动丢弃分支改用 `Get-W11CatBackupDirEntries`：枚举失败时记录错误并保留事务目录，不再删除。
- 枚举失败导致：回滚不执行、Committed 不清理、Recovery 失败并保留事务目录、Uninstall Guard 失败并跳过程序文件删除；安装器/卸载器均中止。

### 8.3 新增测试（`tests/test_install.ps1` §18、§19）

- 备份枚举失败（§18）：注入 `BackupEnumerator` 抛 `access denied enumerating backup directory`，分别对 Recovery 与 Guard 验证：
  - 回滚阶段 `Deploying`（有目标文件与备份）：`Ok=$false`，目标文件哈希不变，备份字节不变，事务目录保留，错误含 `enumeration failed`；
  - `Staging` 自动丢弃分支：`Ok=$false`，事务目录未删除，错误含 `enumeration failed`；
  - `Committed` 清理分支：`Ok=$false`，事务目录与备份保留，已部署目标哈希不变，错误含 `enumeration failed`。
- 多文件事务预检（§18）：清单两条记录（`w11cat.dll` 备份合法、`w11cat-watch.exe` 备份哈希错误），Recovery 与 Guard 均因第二条预检失败返回失败；断言第一条 `w11cat.dll` 目标哈希也未变化、两个备份字节不变、事务目录保留。
- 卸载路径端到端（§19，子进程运行真实 `tools/uninstall.ps1`，通过可选注入参数模拟，`-SkipSystemIntegration` 隔离本机计划任务/宿主/配置副作用，使用独立 `LOCALAPPDATA`）：
  - `watcher-cim-fail`（C++ watcher 枚举查询抛错）：退出码非 0，程序文件与用户配置保持原样，日志含 `watcher stop gate FAILED`。
  - `watcher-stop-fail`（确认的 C++ watcher 停止请求抛错）：退出码非 0，程序文件与配置保持原样，日志含 `stop watcher failed`。
  - `legacy-cim-fail`（旧版 watcher 枚举查询抛错）：退出码非 0，程序文件与配置保持原样，日志含 `watcher stop gate FAILED`。
  - `legacy-stop-fail`（确认的旧版 watcher 停止请求抛错）：退出码非 0，程序文件与配置保持原样，日志含 `stop legacy watcher failed`。
  - `success`（两类查询成功且无匹配进程）：退出码 0，`w11cat.dll` 与 `install.json` 被删除，`-KeepData` 下用户配置保留，日志含 `uninstall done`。
  - `unrelated`（启动真实无关 PowerShell 进程并让旧版查询返回其 PID 与无关命令行）：退出码 0，无关 PowerShell 进程仍存活，自有文件正常删除。

### 8.4 本轮完整验证结果

- 构建：`tools/build_zig.ps1` → `ZIG_BUILD_OK`（DLL 792576 字节，SHA-256 `56d30945…607e92`）、`WATCH_BUILD_OK`（439808 字节）；二进制与注入 ABI 未变。
- `tests/run_tests.ps1`：`UNIT_TESTS pass=250 fail=0`、`SECURITY_TESTS pass=43 fail=0`、`WATCHER_TESTS pass=4 fail=0`、`BOOTSTRAP_TESTS pass=6 fail=0`、`INSTALL_TESTS pass=407 fail=0`（上一轮 341 项，本轮新增 66 项）、`LIFECYCLE_TEST PASS cycles=3 immediate=1`、`ALL_TESTS_PASSED`（exit 0）。
- `tools/verify_release.ps1`：`VERIFY_OK`（exit 0）。
- 实机（非管理员）：
  1. 运行 `tools/install.ps1` 升级部署新版卸载脚本与公共库，exit 0，新 watcher `pid=10664` 注入宿主。
  2. 运行新版已安装 `uninstall.ps1 -Unattended -KeepData`，exit 0：第 1 步闸门结束本安装 watcher `pid=10664 (path)`，保留无法确认归属的旧 watcher `pid=18160`；随后输出计划任务因非管理员无法删除的提示、结束已注入宿主、第 5 步事务守卫判定遗留 Committed 事务 `superseded` 备份保留并删除自有程序文件，保留 `.txn` 与配置目录。
  3. 重新运行 `tools/install.ps1`，exit 0：遗留事务判定 `orphaned` 保留，新 watcher `pid=7964` 启动注入，宿主 `pid=10108` 加载 `w11cat.dll`。

### 8.5 当前环境无法实测的分支

- 真实访问拒绝/异常的备份目录枚举：通过可注入 `BackupEnumerator` 抛出异常在离线测试模拟，未在磁盘上制造真实 ACL 拒绝枚举。
- 真实卸载器在 C++ watcher 停止失败/旧版 watcher 停止失败/CIM 查询失败时的实机阻断：通过子进程注入 `ProcessQuery`/`StopAction` 验证完整卸载脚本退出码、日志与“不删除文件/配置”；未在实机让真实进程拒绝停止或停止 WMI 服务。
- 子进程成功卸载测试使用 `-SkipSystemIntegration` 跳过本机计划任务/启动快捷方式/宿主注入/配置清理副作用；实机卸载验证了非管理员计划任务删除失败提示、宿主停止与程序文件删除，配置在 `-KeepData` 下保留。
- 真实物理损坏磁盘/断电导致备份枚举或哈希异常未实测（以构造损坏文件/注入异常模拟）。

### 8.6 范围确认

本轮仅修改 `tools/security-common.ps1`、`tools/uninstall.ps1`、`tests/test_install.ps1` 与本审查文档；未修改 DLL、watcher 二进制、`w11cat.cpp`、AppRegistry、CategoryModel、下载体系或 Release 策略。
