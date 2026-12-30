# 阶段 1 补充审查与修复记录

- 基线：`master` 提交 `a02ce12075bb8b586e016e1da2bdaa9991603a03`（阶段 1 完成态）
- 范围：仅修复阶段 1 的 7 个边界问题；未改动 AppRegistry / CategoryModel / `w11cat.cpp` / 安装下载体系 / 现有事务阶段模型与 watcher 状态文件方案。
- 环境：Windows 11 26H2 Build 26300，zig 0.15.2，Windows SDK 10.0.22621.0，Windows PowerShell 5.1 / PowerShell 7。

## 1. 卸载事务保护

**问题**：`tools/uninstall.ps1` 在第 5 步无条件 `Remove-Item .txn -Recurse -Force`，可能销毁未完成升级/回滚所需的唯一备份；未核对 Committed 事务对应的已部署文件。

**修改**
- `tools/security-common.ps1`：新增 `Invoke-W11CatUninstallTxnGuard -InstallDir`：
  - `Committed`：逐个复核事务记录中的文件是否存在于安装目录且 SHA-256 等于 `newSha`；全部一致才允许清理该事务备份（若备份被占用则保留并记 warning）；不一致/缺失时不删除备份、记为错误（见第 5 节的 superseded / orphaned 判定）；
  - `Preparing/Staging`：`old/` 为空才丢弃（未触碰安装文件），否则保留并报错；
  - `BackingUp/Deploying/Verifying/RolledBack/Failed`：先 `Invoke-W11CatTxRollback` 回滚到旧版本；回滚成功才清理事务目录；回滚失败保留备份并把失败文件列表记入 `Errors`；
  - 状态缺失/不可读、未知阶段：保留并报错。
- `tools/uninstall.ps1`：
  - 第 5 步开始处先运行事务守卫；`Ok=false` 时**跳过全部程序文件删除**、保留安装目录与备份、最终 `exit 1` 并在卸载日志记录 `uninstall aborted: unresolved transaction state, files kept`；
  - 删除原有无条件清理 `.txn` 的代码；旧版 `.backup-*`/`.stage-*` 改用带 `-InstallDir` 的归属证明（见第 4 节），未证明归属的一律保留并记录；
  - 守卫的 Actions/Warnings/Errors 全部写入控制台与 `%LOCALAPPDATA%\w11cat-uninstall.log`。

**测试**（`tests/test_install.ps1` 第 11 节，`Invoke-W11CatUninstallTxnGuard`）
- Committed + 已部署文件与 `newSha` 一致 → `Ok`，备份已清理，已部署文件未被守卫改动；
- Committed + 哈希不符（当前安装不再自洽）→ `Ok=false`，备份保留，错误含 `hash mismatch`；
- Deploying 未完成（旧文件已备份、新文件已写入）→ 先回滚：旧内容恢复、事务目录清理、`Ok=true`；
- Deploying 回滚失败（备份缺失且目标缺失）→ `Ok=false`，事务目录与备份保留，错误含 `backup missing`；
- 事务 `state.json` 损坏 → `Ok=false`，`old/` 内备份保留；
- Committed mismatch 但当前安装自洽 / 无已安装状态（superseded / orphaned）→ 非致命 warning，备份保留（见第 5 节）。

**实机**（2026-12-30 14:37，非管理员）：卸载输出
`安装事务：…: older committed transaction superseded by a newer verified install (…); backup kept, not deleted`（warning，非错误）→ `已删除 w11cat 文件，但目录中还有其它文件，已保留目录：…\w11cat`（仅剩 `.txn`），退出码 0；随后用新的安装器从仓库重新安装成功。

## 2. watcher 停止确认

**问题**：`Stop-W11CatWatchers` 仅 `Stop-Process` 后等待 3 秒，不把“仍存活”归入 `Failed`；停止前只凭先前枚举结果，未复核进程实例（PID 复用风险）；安装器在 watcher 未退出时仍继续部署。

**修改**
- `tools/security-common.ps1`：
  - `Get-W11CatWatcherInfo` 的 Confirmed 条目新增 `CreationUtc`（`Win32_Process.CreationDate` 转 UTC）；
  - 新增 `Test-W11CatProcessInstance -ProcessId -CreationUtc -ExpectedExe`：重新查询进程，名称必须为 `w11cat-watch.exe`、创建时间与记录相差 ≤1 秒、可读的可执行路径与记录一致，返回 `same` / `gone` / `reused`；
  - `Stop-W11CatWatchers` 新增可选 `-TimeoutMs`（默认 3000）与 `-StopAction`（默认 `Stop-Process -Id … -Force`，仅供测试注入失败）；对每个 Confirmed 条目先做实例复核：`gone` 记为已退出；`reused` 不结束、进入 `Unknown` 并记录原因；确认 `same` 才调用停止；停止后轮询确认退出，超时仍存活 → `Failed`（`pid: still alive after <ms>ms wait`）；停止请求抛错 → `Failed`。
  - 无法确认归属的进程（`Get-W11CatWatcherInfo().Unknown`）仍一律不结束。
- `tools/install.ps1`：`Stop-W11CatWatchers` 返回的 `Failed` 非空时记录日志并 `throw`，在**文件部署之前**终止安装（不替换旧注入器仍在使用的文件）。

**测试**
- 真实 watcher（`dist` 二进制，临时目录）启动 → `watch.state` 写入 → 确认；对**另一个安装目录**调用 `Stop-W11CatWatchers` → `Stopped=0`、进程仍存活（不误杀）；
- `-StopAction { param($id) }`（不真正停止）+ `-TimeoutMs 300` → `Failed` 含 `pid: still alive after 300ms wait`、进程仍存活；
- PID 复用模拟：`Test-W11CatProcessInstance` 同 pid + 相同创建时间 + 相同路径 → `same`；同 pid + 创建时间相差 30 秒 → `reused`；同 pid + 期望可执行路径不同 → `reused`；
- 正常 `Stop-W11CatWatchers` → `Stopped` 含该 pid，进程消失。

## 3. watcher 互斥体错误处理

**问题**：`CreateMutexW` 失败（返回 NULL）时原实现继续运行；`ERROR_ALREADY_EXISTS` 分支未关闭句柄；正常运行期间及退出路径未显式管理句柄。

**修改**
- `src/w11cat/watch/inject_policy.h`：新增 `WatcherStartup { Run, ExitAlreadyRunning, ExitMutexError }` 与纯决策函数 `DecideWatcherStartup(void* mutexHandle, unsigned long lastError)`。
- `src/w11cat/watch/w11cat_watch.cpp`：`SetLastError(0)` 后 `CreateMutexW`，按 `DecideWatcherStartup` 分支：
  - NULL → `LogLine("watcher start FAILED: CreateMutexW err=… name=…; exit pid=…")` 并 `return 1`（不再继续运行）；
  - `ERROR_ALREADY_EXISTS` → 记录 `watcher already running for this install dir (…)` → `CloseHandle(mtx)` → `return 0`；
  - 创建成功 → 持有互斥体句柄直到进程结束；循环退出路径补 `CloseHandle(mtx)`。按安装目录派生的互斥体命名方案保持不变。
- 重新构建：`dist/w11cat-watch.exe` 更新为 `b571cb1a…`（`dist/SHA256SUMS.txt` 同步）。

**测试**
- `tests/unit_tests.cpp`：`DecideWatcherStartup` 5 项断言（NULL 句柄 + 任意 lastError → error exit；`ERROR_ALREADY_EXISTS` → 正常退出；成功/其它错误码 + 有效句柄 → Run）。
- `tests/test_install.ps1`：真实 watcher 在**同一目录**第二次启动 → 进程在 5 秒内退出且退出码 0、`watch.state` 仍为第一个实例的 pid（已存在互斥体正常退出路径）；不同目录各自运行（既有生产路径一致）。

**未能在当前环境直接验证**：`CreateMutexW` 自身返回 NULL（需要内核资源耗尽等真实故障）。该分支通过纯决策函数单测覆盖，运行路径只做代码审查，未在二进制中埋故障注入开关。

## 4. 遗留目录归属

**问题**：`Test-W11CatOwnedResidueDir` 原实现仅检查“目录内所有文件名均为 w11cat 文件名且非空”，同名不同内容、混入未知文件、嵌套子目录都可能被误删。

**修改**（`tools/security-common.ps1`）
- `Test-W11CatOwnedResidueDir -Dir <dir> -InstallDir <installDir>` 改为同时满足以下条件才返回 `$true`：
  1. `-Dir` 是给定 `-InstallDir` 的直接子目录，名称匹配 `.backup-*` 或 `.stage-*`；
  2. 目录内**只有普通文件**（任何子目录或重解析点条目 → 拒绝），且非空；
  3. 所有文件名都属于已知 w11cat 制品名（混入任意未知文件 → 拒绝）；
  4. 归属被**证明**（二选一）：
     - 证据 A：目录自洽快照 —— 含 `install.json`，`product=w11cat`、`installDir` 等于当前安装目录，且目录中存在的 `w11cat.dll`/`w11cat-watch.exe` 的 SHA-256 与该标记记录的 artifacts 哈希一致（至少一个二进制文件存在）；
     - 证据 B：目录内每个文件均为二进制（`w11cat.dll`/`w11cat-watch.exe`），且其 SHA-256 属于当前安装的可信哈希集合（新增 `Get-W11CatTrustedArtifactHashes`：从当前 `install.json`、`SHA256SUMS.txt`、`release.json` 汇总）。
  5. 其余情况（含仅脚本文件且无标记等无法确认归属者）一律返回 `$false`。
- `Remove-W11CatLegacyResidue`、`install.ps1` 第 2 步目录判定、`uninstall.ps1` 第 5 步旧残留清理均传入 `-InstallDir`。
- 关联辅助：`Test-W11CatCurrentInstallSelfConsistent`、`Test-W11CatNoInstalledState`（第 1/5 节使用）。

**测试**（`tests/test_install.ps1` 第 8 节）
- 自洽快照（install.json + 匹配 dll 哈希）→ 认定归属并删除；
- 与当前安装可信哈希一致的二进制残留 → 认定归属并删除；
- 混入 `notes.txt` → 拒绝并保留原文件；
- 同名 `w11cat.dll` 但哈希不符（附带安装器标记也校验不上）→ 拒绝并保留；
- 含嵌套子目录（即使里面是合法 dll）→ 拒绝并保留；
- 仅外来文件 → 拒绝并保留；
- 仅脚本文件（无可验证哈希/无标记）→ 拒绝并保留；
- 目录不在给定安装目录之下 → 拒绝；
- 汇总：`Removed=2`、`Kept=5` 且被保留目录内原文件仍在。

## 5. Committed 恢复验证

**问题**：`Invoke-W11CatTransactionRecovery` 对 `Committed` 事务只尝试删除事务目录，不复核当前部署文件是否仍符合事务记录中的 `newSha`。

**修改**（`tools/security-common.ps1`，`Invoke-W11CatTransactionRecovery` 的 `Committed` 分支）
- 记录为空 → 记错误 `committed transaction has no file records, backup kept`，保留事务目录并计入 `PendingDirs`；
- 逐个记录复核：目标文件缺失 → `deployed file missing`；SHA-256 ≠ `newSha` → `deployed hash mismatch`；路径非法 → `invalid manifest name`；
- 全部匹配 → 视为正常提交，删除过期备份（被占用则延后清理、不阻塞）；
- 存在不匹配时：**绝不删除备份**。分三种情况处理：
  1. 当前安装自洽（`Test-W11CatCurrentInstallSelfConsistent`：`install.json` 合法且当前 dll/watcher 哈希与标记 artifacts 一致）→ 说明这是更早的已提交事务、已被后续一次已验证安装取代（superseded）：记入 `Actions`（提示保留备份、不删除），不计错误；
  2. 当前目录无任何已安装标记/二进制（`Test-W11CatNoInstalledState`，如卸载后仅剩被占用的 `.txn`）→ orphaned：备份保留，记入 `Actions`，不计错误；
  3. 其余情况（目录内有安装标记或二进制，但既不与事务一致也不自洽）→ 记为 `Errors` 并保留在 `PendingDirs` → 安装器 `Invoke-W11CatTransactionRecovery` 结果 `Ok=false`，停止部署并报错（不得把无法确认的部署状态当作正常提交）。
- 卸载守卫 `Invoke-W11CatUninstallTxnGuard` 对 Committed 采用同一判定：1/2 记入 `Warnings`（保留备份、不阻断卸载），3 记入 `Errors`（阻断文件删除，见第 1 节）。
- 说明：判定 1/2 的加入是在实测中发现的问题：旧提交备份因旧进程占用而无法清理时，后续任何一次安装都会改写 `install.json`（含时间戳），导致严格逐文件比对必然不匹配；若一律阻断，安装与卸载都会被一个仅剩过期备份的事务永久卡住。判定 1/2 下仍**从不删除**该备份，只是不再把它当作新的部署事务。

**测试**（`tests/test_install.ps1` 第 5 节 / 第 11 节）
- Committed 且已部署文件匹配 → `Ok=true`，事务目录删除，已部署文件不动；
- Committed 但已部署文件被改写（当前安装不自洽）→ `Ok=false`，`old/` 备份保留，错误含 `deployed hash mismatch`；
- Committed 但已部署文件缺失 → `Ok=false`，备份保留，错误含 `deployed file missing`；
- Committed 无文件记录 → `Ok=false`，事务目录保留，错误含 `no file records`；
- Committed 不匹配 + 当前安装自洽（superseded）→ `Ok=true`，备份保留，`Actions` 含 `superseded`；
- Committed 不匹配 + 无已安装状态（orphaned）→ `Ok=true`，备份保留，`Actions` 含 `orphaned`；
- 卸载守卫对应：mismatch 拒绝、superseded warning、orphaned warning。

## 6. watcher 状态文件写入

**问题**：`WriteStateFile()` 未检查写入/关闭错误；原子替换失败时先删除旧 `watch.state` 再换名，失败会丢失上一份状态；失败无日志。

**修改**（`src/w11cat/watch/w11cat_watch.cpp`）
- `WriteStateFile()` 返回 `bool`：
  - `_wfopen_s` 打开 `watch.state.tmp` 失败 → 记录 `state write FAILED: open temp failed err=… (previous state kept)`，返回 `false`；
  - `fwrite` 写入字节数不等于内容长度、`fflush` 或 `fclose` 失败 → 仅删除临时文件，记录 `state write FAILED: write/flush/close error wrote=…/… flush=… close=… (previous state kept)`，返回 `false`；
  - `MoveFileExW(tmp, state, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` 失败 → 记录 `state write FAILED: atomic replace err=… (previous state kept)`，仅删除临时文件，**不删除旧状态文件**，返回 `false`；
  - 成功返回 `true`。
- 启动阶段写入失败时记录 `watcher continues without fresh state file (diagnostic only; DLL hash verification unaffected)` 并继续运行（状态文件仅为诊断）；注入成功后写入失败原因同样进入 `watch.log`。
- 代码注释与 `tools/install.ps1` 第 7 步注释明确：`watch.state` 仅用于确认注入器进程已启动的诊断目的，**不是 DLL 完整性验证的替代品**；DLL 完整性仍由部署前清单哈希、`SHA256SUMS.txt`/`install.json` 校验与 watcher 内嵌 `expected_dll_hash.h` 校验保证（逻辑未改）。

**测试**（`tests/test_install.ps1` 第 10 节）
- 在临时安装目录预置旧 `watch.state`，并以同名**目录** `watch.state.tmp` 阻塞临时文件创建后启动真实 watcher：
  - watcher 进程持续存活（未因状态写入失败崩溃）；
  - 旧 `watch.state` 内容逐字节保持不变（未被删除或覆盖）；
  - `watch.log` 末尾出现 `state write FAILED`。
- 正常启动/注入路径的状态写入与原子替换由既有第 9 节测试继续覆盖（`watch.state` 含 pid/exe/dll/dll_sha256/started_utc）。

## 7. 测试执行结果

命令：`powershell -NoProfile -ExecutionPolicy Bypass -File tools\build_zig.ps1 -UpdateDist` 后 `powershell -NoProfile -ExecutionPolicy Bypass -File tests\run_tests.ps1`（zig 0.15.2，本机）。

| 套件 | 结果 | 说明 |
|---|---|---|
| C++ `unit_tests.exe` | `pass=250 fail=0` | 原 245 + `DecideWatcherStartup` 5 项（互斥体启动决策） |
| PowerShell `test_security.ps1` | `pass=43 fail=0` | 未改动，回归通过 |
| `test_watcher.ps1` | `pass=4 fail=0` | 未改动，回归通过 |
| `test_bootstrap.ps1` | `pass=6 fail=0` | 未改动，回归通过 |
| `test_install.ps1` | `pass=97 fail=0` | 原 40 + 57 项新增（Committed 5 类、卸载守卫 6 组、停止失败/PID 复用/重复实例/异目录 8 项、状态写入失败 3 项、残留归属 12 项等，见上） |
| `lifecycle_test.exe` | `LIFECYCLE_TEST PASS cycles=3 immediate=1` | 未改动，回归通过 |
| 运行器输出 | `ALL_TESTS_PASSED`（exit 0） | 全套通过 |

构建产物：`w11cat.dll` 哈希未变（`56d30945…607e92`，本阶段未改 DLL 源码）；`w11cat-watch.exe` 更新为 `b571cb1adef57a344c530f71758cc34113374cdeb706058d118abf47f6079ff8`（439808 字节）；`dist/SHA256SUMS.txt` 同步；`release/release.json` 重新生成元数据后 `verify_release.ps1` 输出 `VERIFY_OK`。

实机验证（本机，非管理员会话）：
- 14:33 首次运行新恢复逻辑时，本机一个 14:20 遗留的已提交备份（因旧进程占用无法清理）因后续安装改写了脚本/`install.json` 被严格判定为 mismatch 并中止安装——这是新规则生效的直接证据，也暴露了“过期已提交备份必然失配”的边界，据此加入 superseded / orphaned 判定（备份始终保留）；
- 14:35 再运行安装：恢复阶段输出 `committed transaction superseded by a newer verified install (…); backup kept, not deleted`，随后部署成功、`注入器已启动并确认运行（pid=13724）`、`已注入开始菜单宿主（1 个进程）`；
- 14:37 卸载：守卫输出 superseded warning、备份保留、程序文件删除、目录因 `.txn` 保留，`exit=0`；随后重新安装：恢复阶段输出 `orphaned committed transaction backup kept …`，部署成功、`注入器已启动并确认运行（pid=7872）`（当时开始菜单宿主未运行，安装器如实提示“宿主启动后注入器会自动补注入”）。

## 8. 无法在当前环境验证的事项

1. `CreateMutexW` 返回 NULL 的真实内核故障路径：仅由 `DecideWatcherStartup` 纯函数单测覆盖，未在实际二进制中做故障注入；`ERROR_ALREADY_EXISTS` 路径已用真实进程验证。
2. 真实断电/强杀导致的安装中断：通过手工构造各阶段事务目录与失败回调模拟，未做真实断电测试。
3. `WriteStateFile` 中 `fwrite`/`fflush`/`fclose` 失败与 `MoveFileExW` 替换失败分支：仅以“临时文件无法创建”触发了打开失败分支，其余失败分支为代码审查（磁盘满、只读写失败未在实机模拟）。
4. 卸载守卫“跳过文件删除并 exit 1”的分支：由离线测试（mismatch/corrupt/回滚失败）覆盖逻辑；实机仅验证了 superseded 非阻断路径，未在本机故意制造不可恢复事务后运行卸载（避免破坏当前可用安装）。

## 9. 行为变化与兼容性风险

- **卸载更保守**：存在未完成/无法确认的事务时，卸载会保留全部文件与备份并返回非 0（此前会直接删除 `.txn`）；遇到 superseded/orphaned 已提交备份时只告警保留，不阻断。
- **安装停止条件**：`Stop-W11CatWatchers` 报告任一 `Failed`（超时仍存活 / 停止请求失败）时，安装器在部署前中止；此前会继续部署。
- **`Stop-W11CatWatchers` 新增可选参数** `-TimeoutMs` / `-StopAction`（默认行为与之前一致：`Stop-Process -Force`）；默认超时仍为 3 秒。
- **残留目录清理更保守**：`.backup-*`/`.stage-*` 只有在归属被证明（自洽快照或与当前可信哈希一致）时才删除；无法证明的旧残留会被保留并在安装/卸载输出中列出，需用户自行确认（不会自动删除用户文件）。
- **Committed 事务判定**：已提交备份在部署文件被改写时，如当前安装自洽或目录已无安装状态 → 视为过期/孤儿备份（保留但不阻断）；否则安装/卸载中止并报出具体文件。多次升级且旧备份被占用时会留下 `.txn` 目录（不清理、不阻断），属预期行为。
- **状态文件写入失败不致命**：`watch.state` 写失败仅记日志，watcher 继续运行；依赖 `watch.state` 的安装步骤“确认注入器启动”会因此无法确认并告警（不会误判成功）；DLL 完整性校验链路不受影响。
- 未改动的部分：AppRegistry / CategoryModel / `w11cat.cpp` / `w11cat.dll` 二进制 / 安装下载与信任链 / README 一键命令；`release/release.json` 仅按新 watcher 哈希刷新元数据（版本号仍为 1.0.1，未发布新 Release）。
