# w11cat 安全审计与整改报告

- 项目：w11cat（Windows 11 原生开始菜单分类管理扩展）
- 版本：1.0.1（前一版 1.0.0 为安全基线）
- 基线提交：`pre-security-audit`（`3a86ec0d518267ce8f2153608c71d8c449f377eb` / 远端 `b382e2cf41a8fd239f3543429c4d3f57a044b167`，同树）
- 当前发布：tag `v1.0.1`；`release/release.json.sourceCommit` 记录构建对应的代码提交（发布元数据随后单独提交）；`v1.0.0` 对应代码提交 `d75f98a`（tag `f4cbe25`）
- 测试环境：Windows 11 专业版 26H2 Build 26300.10251（x64）；`StartMenu.dll 2610.22004.400.0`
- 构建工具链：zig 0.15.2（`x86_64-windows-gnu`）+ Windows SDK 10.0.22621.0（cppwinrt）
- 报告日期：2026-12-30

> 说明：状态严格区分「已修复并验证 / 已修复但未验证 / 尚未修复 / 不适用」。本报告中的哈希、测试计数、日志均来自仓库工具的真实输出；当前发布未配置受信任 Authenticode 证书，如实标注为未签名。

## 1. 风险与整改总表

| ID | 风险项 | 位置 | 状态 | 证据/说明 |
|---|---|---|---|---|
| P0-1 | 安装供应链：第三方代理镜像 + 仅查 ZIP 文件头 + 递归找 install.ps1 + 可绕过校验 | README.md、tools/install.ps1 | 已修复并验证 | 仅官方 GitHub Release 固定版本；`SHA256SUMS.txt` 完整 SHA-256 校验，失败即终止不换源；ZIP 结构校验拒绝穿越/绝对路径/盘符/符号链接/超限；固定路径 `w11cat-<ver>\tools\install.ps1`；`install.ps1` 复核 `release.json` 与 `dist/SHA256SUMS.txt`；bootstrap 端到端测试 6/6 + 实机安装通过 |
| P0-2 | 发布签名机制（Authenticode / 发布者身份） | release/release.json、tools/make_release.ps1、tools/verify_release.ps1、tools/install.ps1、tools/security-common.ps1 | 部分完成（正式签名尚未完成） | 签名链/发布者 Subject/Thumbprint 策略已实现并有单测（`Test-SignaturePolicy` 接受/拒绝各分支）；当前无受信任证书，发布为 `NotSigned`、`signature.required=false`，完整性由发布资产 SHA-256 + watcher 内嵌哈希保证；**取得证书前未完全修复** |
| P0-3 | DLL 注入前无路径/SHA-256 校验，TOCTOU | src/w11cat/watch/w11cat_watch.cpp、tools/inject.ps1、tools/watch.ps1、tools/security-common.ps1 | 已修复并验证 | watcher 编译期嵌入 `w11cat.dll` SHA-256（`expected_dll_hash.h`）；只允许自身安装目录的 `w11cat.dll`；`FILE_SHARE_READ` 独占读句柄拒绝写入/删除并校验重解析点；哈希通过后保持句柄直到注入并确认目标模块加载；篡改/错误路径/异目录同名 DLL 全部拒绝（watcher 测试 4/4 + 实机注入成功） |
| P0-4 | `WaitForSingleObject` 超时后仍 `VirtualFreeEx` 远程内存；未检查返回值；失败路径泄漏 | src/w11cat/watch/w11cat_watch.cpp、tools/inject.ps1、tools/watch.ps1、tools/security-common.ps1 | 已修复（策略单测 + 代码审查；真实超时注入未模拟） | 最小权限 0x2A；检查 OpenProcess/VirtualAllocEx/WriteProcessMemory 写入字节数/CreateRemoteThread/GetExitCodeThread/VirtualFreeEx；仅 `WAIT_OBJECT_0` 才释放远程内存；`WAIT_TIMEOUT`/`WAIT_FAILED`/意外结果统一进入延迟清理记录，并按**目标进程创建时间**判断进程是否仍存活（防 PID 复用）；进程确认退出才丢弃记录，无法证明则保留重试。C++ watcher 与 PowerShell C# 注入器策略一致；单测覆盖 `DecidePendingCleanup`/`ShouldRetainAfterWait` 各分支 |
| P0-5 | `OpenProcess` 申请 0x1FFFFF（过宽） | watcher、tools/inject.ps1/watch.ps1 | 已修复并验证 | 权限收紧为 `PROCESS_CREATE_THREAD(0x2) + PROCESS_VM_OPERATION(0x8) + PROCESS_VM_WRITE(0x20) = 0x2A`；错误分类（5 权限不足、87 进程已退出）；实机以该权限注入成功（watch.log 记录 `injected`） |
| P1-1 | 计划任务所有权/持久化；非管理员会话升级路径 | tools/install.ps1、tools/uninstall.ps1、tools/security-common.ps1 | 已修复并验证 | `Test-W11CatTaskOwned` 校验 Action 可执行文件/参数/描述标记；发现同名非 w11cat 任务拒绝覆盖；卸载只删通过校验的任务与快捷方式。1.0.1 补充：非提权会话下既有任务已指向本安装则保留（不再误建拉起 PowerShell 的启动项）；任务注册失败时回退为启动目录**直接指向 `w11cat-watch.exe`** 的快捷方式；启动前按 CIM 结束残留 watcher 并等待退出；清理 `.backup-*`/`.stage-*` 残留事务目录。实机非管理员升级、卸载、重装均通过 |
| P1-2 | DLL 生命周期：worker 退出/卸载等待/句柄释放/重复初始化 | src/w11cat/w11cat.cpp、src/w11cat/runtime/lifecycle_core.h、src/w11cat/core/log.cpp | 已修复并验证（无 Hook 环境的生命周期测试） | 1.0.1 六态状态机 `Unloaded→Initializing→Running→Stopping→Stopped/Failed`：worker 未退出 / Hook 回调未归零 / `MH_Uninitialize!=0` 时进入可重试 `Failed`，**保留线程句柄**供重试，绝不 `CloseHandle` 仍在运行的线程；`PostUi` 在非 Running 状态拒绝任务；worker 主体拆分并捕获异常；新增只读导出 `W11Cat_GetLifecycleState`；`runtime/lifecycle_core.h` 纯决策由单测覆盖；`lifecycle_test` 3 轮 LoadLibrary→Uninstall×2→Initialize→Uninstall→FreeLibrary + 立即卸载路径通过；真实宿主内带 Hook 卸载仍未自动化验证 |
| P1-3 | 图标图像解码无资源限制 | src/w11cat/ui/image_loader.cpp、src/w11cat/image_limits.h | 已修复并部分验证 | 文件 ≤8 MiB、单边 ≤4096、总像素 ≤4M（防乘法溢出）、拒绝目录/重解析点、WIC 失败安全返回、缓存 32 项上限；尺寸边界/溢出单测通过；超大/损坏图片实机路径未专项测试 |
| P1-4 | 配置 JSON 约束、路径校验、原子保存、版本演进 | src/w11cat/model/json.cpp、src/w11cat/storage/config_store.*、src/w11cat/platform/file_utils.*、src/w11cat/w11cat.cpp | 已修复并验证 | 1.0.1 强化：JSON 按 RFC 8259 严格解析数字（拒绝 NaN/Infinity、前导零、`1.`/`.5`、溢出）、拒绝重复键、校验 UTF-8（超长编码/代理对/孤立代理）、字符串按字节限长；读取防目录/重解析点并循环读；写入拒绝覆盖目录/重解析点并分块校验。配置 schema 升至 v2：v1 读取时迁移；损坏/不可读先备份 `.corrupt.bak` 再回退；遇到更高版本文件进入**只读模式**（`g_configReadOnly`，`SaveConfigLocked` 拒绝落盘）并保留原文件；严格校验 `cat:<id>`/`custom:<id>` 键并去重。单测覆盖上述各路径 |
| P1-5 | 安装目录权限、临时文件、半更新状态、命令注入 | tools/install.ps1、tools/uninstall.ps1、tools/security-common.ps1 | 已修复并部分验证 | 安装目录 ACL 检测/收紧（拒绝 Everyone/Users 等非当前用户/SYSTEM/Administrators 写权限）；`.stage-*`+`.backup-*` 事务替换失败回滚；唯一 GUID 临时目录；固定路径执行；暂存副本哈希复核；只结束已加载旧版 w11cat.dll 的宿主；ACL 单测通过、实机安装通过；回滚分支未做故障注入测试 |
| P2-1 | 巨型 C++ 文件拆分 | src/w11cat/{core,model,platform,storage,ui,runtime}/* | 部分完成 | 已拆分日志/文件路径/JSON/配置存储/图标解码/应用注册表/分类期望模型/生命周期纯决策；Hook/UI 业务仍在 `w11cat.cpp`（强耦合 WinRT，未强行重写） |
| P2-2 | 异常处理静默吞掉 | w11cat.cpp、image_loader.cpp、log.cpp | 已改进并验证构建 | 空 `catch (...)` 改为限频日志；worker 入口捕获异常并转入 `Failed`；仍有少量有明确返回值的恢复性 catch |
| P2-3 | 应用身份依赖显示名，同名应用冲突 | model/app_registry.*、storage/config_store.* | 尚未接入（已提供纯模型与测试） | 1.0.1 新增 `AppRegistry`（vmKey → 显示名+原生分类 → 显示名 三级匹配、同名不合并、连续 3 轮缺席后剪枝、`Clear`）与 `category_model`（目的地解析、期望状态、脏键、配置增删改/改名迁移/剪枝），均以单测覆盖；**尚未接入 UI 与配置落盘**，当前运行路径仍以显示名为主键（兼容旧配置） |
| P2-4 | RVA 分散、版本判断/签名校验不足 | src/w11cat/rva_table.h、src/w11cat/w11cat.cpp | 已修复并验证正常路径 | 所有 RVA 与 8 字节机器码签名集中；启动要求 `StartMenu.dll` 版本为 `2610.22004.400.0`，否则全部 Hook 安全降级；模块基址+大小边界、可读页校验后才 memcmp/解引用；实机版本识别并成功 Hook（日志 `hooked ...`、`MH_EnableHook=0`） |
| P3-1 | 自动化测试 | tests/ | 已修复并验证 | 1.0.1：`unit_tests` 245/245、`test_security` 43/43、`test_watcher` 4/4、`test_bootstrap` 6/6、`lifecycle_test` PASS；`tests/run_tests.ps1` 输出 `ALL_TESTS_PASSED`（exit 0）。bootstrap 测试不再依赖检出换行符与系统代码页，版本号从 README 动态解析 |
| P3-2 | Windows 测试矩阵 | — | 未验证 | 仅实测当前 Win11 26H2 Build 26300 + StartMenu.dll 2610.22004.400.0；其它版本/语言/DPI/多显示器未测（未知版本按设计安全降级） |
| P3-3 | CI | ci/github-workflows/ci.yml、release.yml | 部分完成（定义已提供；未在 Runner 运行） | 工作流已按 1.0.1 更新（版本默认值、测试与打包步骤）；因维护者令牌只有 `repo/gist/read:org`、缺少 `workflow` scope，无法经 git push 写入 `.github/workflows/`，需在 GitHub 网页添加后首跑（步骤见 `ci/github-workflows/README.md`） |
| P3-4 | 发布溯源/打包/文档一致性 | tools/build_zig.ps1、tools/make_release.ps1、tools/verify_release.ps1、release/release.json、dist/SHA256SUMS.txt、docs/ | 已修复并验证 | 1.0.1：`make_release.ps1` 白名单补 `tests/`、`SECURITY.md`、`.gitattributes`（发布包不再缺测试）；`.gitattributes` 统一 LF；修正 1.0.0 报告中与实际资产不符的 zip 尺寸/哈希数字（改为引用 Release 资产 `SHA256SUMS.txt`，避免报告写进包内造成哈希循环依赖）；历史文档加状态说明；工具脚本去掉本机硬编码路径；`verify_release.ps1` 全项 OK |

## 2. v1.0.1 相对 v1.0.0 的修复内容

1. **DLL 生命周期**（P1-2）：`runtime/lifecycle_core.h` 纯状态机 + `w11cat.cpp` 六态实现；`W11Cat_Uninstall` 顺序：置 Stopping → 发停止信号 → 禁用 Hook → 停 UI 资源 → 等 worker（超时保留句柄并置 Failed）→ 等在途 Hook 回调 → `MH_Uninitialize`（失败可重试）→ 关日志 → Stopped；`W11Cat_Initialize` 仅在 Unloaded/Stopped 允许；worker 异常/意外退出转 Failed。
2. **配置 schema v2 与只读保护**（P1-4）：`LoadConfigLocked` 返回 `ConfigLoadStatus`（Missing/Loaded/Migrated/RecoveredCorrupt/UnsupportedVersion）；损坏文件备份 `.corrupt.bak`；更高版本备份 `.v<N>.bak` 并置 `g_configReadOnly`，`SaveConfigLocked` 检测只读时只更新内存并记日志，不写磁盘。
3. **严格 JSON**（P1-4）：`JParseNumber` 实现 RFC 8259 文法并拒绝非有限值；重复键拒绝；`JParseString` 结束时校验 UTF-8 与字节上限；代理对必须成对。
4. **文件读写**（P1-4）：`ReadFileUtf8` 用 `GetFileInformationByHandle` 判断目录/重解析点并循环读取；`WriteFileUtf8` 拒绝覆盖目录/重解析点并分块写入校验。
5. **注入器延迟清理**（P0-4）：记录目标进程创建时间 `startKey`；`DecidePendingCleanup` 区分 WaitFinished / DropProcessGone / Retain；`WAIT_FAILED` 不再丢弃记录；PowerShell 注入器新增 `ProcStartKey`/`IsSameProcessAlive` 与一致的 CleanupPending 逻辑。
6. **纯模型层**（P2-1/P2-3）：`model/app_registry.*`、`model/category_model.*`，已编译进单测（不进入 DLL 运行路径）。
7. **安装/卸载健壮性**（P1-1）：非管理员升级保留可用计划任务、按 CIM 结束残留 watcher 并等待退出、清理旧快捷方式；任务不可用时启动快捷方式直接运行 `w11cat-watch.exe`（不再落回 PowerShell `watch.ps1`）；启动后检测注入器是否存活；安装/卸载清理 `.backup-*`/`.stage-*` 残留事务目录（修复旧 watcher 占用备份文件导致目录残留、再次安装被“非空目录”拒绝的问题）；卸载在非管理员会话给出“需管理员权限才能移除任务”的提示。
8. **测试与发布链**（P3-1/P3-4）：`test_bootstrap.ps1` 兼容 CRLF/LF 且子进程强制 UTF-8 输出、版本号从 README 解析；`tests/run_tests.ps1` 编译新增模型源文件；`make_release.ps1` 打包含 `tests/`；新增 `.gitattributes`、`SECURITY.md`；`tools/build.ps1` 与 `disasm.py`/`symdb.py`/`syms.py` 去除本机路径（改用参数/环境变量/仓库相对路径）。

## 3. 自动化测试结果（真实输出）

运行环境：Windows 11 26H2 Build 26300，zig 0.15.2，Windows PowerShell 5.1 / PowerShell 7。命令：`powershell -NoProfile -ExecutionPolicy Bypass -File tests\run_tests.ps1`。

| 测试套件 | 结果 | 覆盖内容 |
|---|---|---|
| C++ `unit_tests.exe` | `pass=245 fail=0` | 既有：JSON、路径规范化、原子读写、配置迁移/损坏/超限、图像边界、SHA-256 向量、RVA 常量、注入等待策略、生命周期核心；1.0.1 新增：严格数字/重复键/UTF-8/代理对、配置加载状态五分支与只读/备份、应用注册表（VM 重建/改名/跨类移动/同名/剪枝/Clear）、分类期望模型（目的地解析、排序、脏键、幂等、增删改与剪枝） |
| PowerShell `test_security.ps1` | `pass=43 fail=0` | SHA-256 校验与清单、路径校验、ZIP 安全、任务所有权、安装目录身份、签名策略（含真实二进制 NotSigned 判定）、ACL 检测与收紧 |
| `test_watcher.ps1` | `pass=4 fail=0` | 合法 DLL 同目录通过；错误目录 `--dll` 拒绝；篡改一字节拒绝；异目录同名 DLL 拒绝 |
| `test_bootstrap.ps1` | `pass=6 fail=0` | 用本地 mock Release（`file://`）端到端验证 README 一键命令：合法包通过 SHA-256+ZIP 校验并执行固定路径 install.ps1；篡改 ZIP 拒绝；ZIP 路径穿越拒绝；缺 install.ps1 拒绝；版本号与包名从 README 的 `$ver` 动态解析 |
| `lifecycle_test.exe` | `LIFECYCLE_TEST PASS cycles=3 immediate=1` | 3 轮 LoadLibrary→Uninstall×2（幂等）→Initialize→Uninstall→FreeLibrary + 立即卸载路径 |
| 运行器输出 | `ALL_TESTS_PASSED`（exit 0） | 以上全部套件依次通过 |

未执行/未覆盖的测试场景（如实记录）：

- 远程线程真实超时（`WAIT_TIMEOUT`）注入模拟：仅策略单测与代码审查，未构造阻塞型 LoadLibrary 注入。
- 事务部署中途故障注入（磁盘满/权限变更）回滚未做自动化故障注入。
- 真实开始菜单宿主内“带 Hook 状态调用 `W11Cat_Uninstall` 再 FreeLibrary”：未自动化（当前卸载通过结束宿主完成）；无 StartMenu 环境 3 轮卸载已验证。
- 超大/畸形图片实际选择路径 UI 测试未单独执行。
- GitHub Actions 工作流尚未推送至 `.github/workflows/`，未在 Runner 上首跑。
- 代码签名：无真实证书，验签仅以合成对象做策略单测。

## 4. 发布产物与验证

- `release/release.json`：`product=w11cat`、`version=1.0.1`、`releaseTag=v1.0.1`、`sourceCommit=<构建对应代码提交>`；工具链 zig 0.15.2 / Windows SDK 10.0.22621.0 / MinHook vendored digest `2fecc858e62de68b7b237f15d6fab05524c7498de64498c00c584ad0c24d8831`。
- `dist/w11cat.dll`：`56d30945d61b6f08e6857af2f6ac79c5c9596b49522b954222ab1de14a607e92`（792576 字节）
- `dist/w11cat-watch.exe`：`624f853c9a81a09db62216d90367db1fdb305434b81f5b99f2c521b36a7905b7`（433152 字节）
- `dist/SHA256SUMS.txt`：上述两项（`*w11cat.dll` / `*w11cat-watch.exe`）；`src/w11cat/watch/expected_dll_hash.h` 内嵌 `56d30945…`。
- 签名状态：`Get-AuthenticodeSignature` = `NotSigned`；`release.json.signature.required=false` → 安装时放行并输出未签名警告。
- 发布资产 `w11cat-1.0.1.zip` 与其 SHA-256 由 GitHub Release 的 `SHA256SUMS.txt` 资产提供；zip 内含 `README.md`、`LICENSE`、`SECURITY.md`、`dist/`、`release/`、`src/`、`tests/`、`tools/`、`third_party/`、`docs/`、`ci/`。发布后以 `gh api` 返回的资产 digest 与本地 `Get-FileHash` 交叉核对一致。
- 可复现性说明：同一路径、同一工具链连续构建，DLL 哈希完全一致；在不同克隆路径重建时，由于 PE `TimeDateStamp` 与 PDB GUID/调试目录记录不同，产物整体哈希相差约 20 字节（代码段逐字节相同）。这是 zig 链接的路径相关元数据差异，不影响功能；“可复现”按“相同环境可复现 + 跨环境代码段一致”理解。
- 离线验证：`tools/verify_release.ps1` 全部 `[OK]` 并输出 `VERIFY_OK`。

## 5. 实机测试记录（v1.0.1）

测试机：Windows 11 专业版 26H2 Build 26300.10251，`StartMenu.dll 2610.22004.400.0`，当前会话为**非管理员**（UAC 未提升）。

### 5.1 从 v1.0.0 升级安装（`tools\install.ps1`，2026-12-30 13:35）
```
[1] ✓ DLL SHA-256 校验通过：56d30945d61b6f08e6857af2f6ac79c5c9596b49522b954222ab1de14a607e92
    ✓ Watcher SHA-256 校验通过：624f853c9a81a09db62216d90367db1fdb305434b81f5b99f2c521b36a7905b7
    ✓ 发布元数据：v1.0.1
    ! 签名状态：未签名（unsigned release…）
[2] ✓ 安装目录 ACL 检查通过（无其他用户可写权限）
[3] ✓ 检测到既有 w11cat 计划任务（属于 w11cat，可安全更新）
[5] ✓ 主程序 / 跟随注入器部署成功（事务替换）
[6] ✓ 既有计划任务已指向本安装，保留不变（当前为非管理员会话）
    ✓ 已清理旧的启动目录快捷方式（计划任务已接管自启）
[7] ✓ 已注入开始菜单宿主（1 个进程）
```
- `watch.log`：`watcher start pid=17212 ...`、`injected pid=5524 module=0x47790000`。
- `w11cat.log`：`[cfg] migrated config from version 1 to 2 in memory`、`[cfg] loaded status=2 readOnly=0`、`StartMenu.dll` 版本探测通过、10 个 Hook 目标全部 `hooked`、`MH_EnableHook=0`、`[life] running`，既有自定义分类 `custom:c2026122919123044700`（`ai`）与原生分类均正常重建。
- 进程核对：`StartMenuExperienceHost pid=5524` 模块列表含 `C:\Users\Administrator\AppData\Local\w11cat\w11cat.dll`；`w11cat-watch` 单实例运行；启动目录无遗留 `w11cat.lnk`；计划任务 `w11cat` 为 Running 且 Action 指向 `w11cat-watch.exe --dll "…\w11cat.dll"`。
- 本次升级暴露并修复的缺陷：1.0.0 在任务注册被拒（非提权）时会创建拉起 PowerShell `watch.ps1` 的启动快捷方式，且无法识别/停止路径不可读的旧 watcher 实例，新注入器因单例互斥直接退出，导致新 DLL 未被注入（旧 watcher 以旧哈希拒绝注入）；修复后同场景复测通过。旧 watcher 被结束并替换为嵌入新哈希的 1.0.1 watcher。

### 5.2 卸载与重装（`uninstall.ps1 -Unattended -KeepData`，非管理员，13:37/13:40）
- 首次卸载时发现：上一次升级被占用的旧 watcher 在安装目录留下 `.backup-*\w11cat-watch.exe`，卸载未清理 `.backup-*`，目录因非空被保留，随后重装被“目标目录非空且不是 w11cat 安装目录”拒绝。已修复安装/卸载的 `.backup-*`/`.stage-*` 清理。
- 修复后复测：卸载输出 `✓ 已结束 1 个本安装的 watcher 进程`、`✓ 已结束已注入宿主 pid=3044`、`✓ 已删除：C:\Users\Administrator\AppData\Local\w11cat`；校验 `installDirExists=False`、`configExists=True`（保留配置）。非管理员会话无法删除计划任务（`删除计划任务失败：拒绝访问`，已提示需管理员身份重跑卸载），任务保留但指向的路径在重装后恢复有效。
- 重装：清理残留目录后正常安装（`✓ 主程序…`、`✓ 跟随注入器…`、`✓ 既有计划任务已指向本安装，保留不变`、`✓ 已注入开始菜单宿主（1 个进程）`）；`StartMenuExperienceHost pid=12924` 模块含 `…\w11cat\w11cat.dll`。

### 5.3 README 一键安装命令
- `tests/test_bootstrap.ps1` 以本地 mock Release 端到端验证 6/6（含 SHA-256 失败、ZIP 穿越、缺失 install.ps1 拒绝）。
- 公网 Release 资产：`w11cat-1.0.1.zip` 与 `SHA256SUMS.txt` 上传后，以 GitHub API 返回的 asset digest 与本地 `Get-FileHash` 核对一致；`curl.exe` 从 `https://github.com/.../releases/download/v1.0.1/` 下载两者并按 README 逻辑校验 SHA-256 通过。

## 6. 依赖库安全检查结果

| 依赖 | 版本/标识 | 许可 | 安全状态 |
|---|---|---|---|
| MinHook | vendored snapshot（`third_party/minhook`，文件摘要 `2fecc858e62de68b7b237f15d6fab05524c7498de64498c00c584ad0c24d8831`） | BSD-2-Clause（LICENSE 保留） | 仅本地 C 源码静态编译进 DLL；无网络/进程执行代码；无已知运行时依赖 |
| cppwinrt 头文件 | Windows SDK 10.0.22621.0 | Microsoft SDK | 使用系统已安装 SDK 头文件，不随仓库分发二进制 |
| zig 编译器 | 0.15.2 | MIT | 仅构建期使用 |
| PowerShell 脚本依赖 | Windows 自带 Windows PowerShell 5.1 / .NET Framework、curl.exe（Win11 自带） | 系统组件 | 不引入第三方 PowerShell 模块 |

## 7. 未解决风险与后续工作

1. **Authenticode 正式签名（P0-2 未完成）**：当前为未签名发布；拿到受信任证书后对 `w11cat.dll`、`w11cat-watch.exe` 签名，设置 `release.json.signature.required=true` 并填入发布者 Subject/Thumbprint，重跑 `verify_release.ps1` 与安装测试。
2. **真实超时注入 / 事务回滚故障注入未实测**：仅有策略单测与代码审查。
3. **应用稳定身份（P2-3）**：`AppRegistry` 纯模型与测试已就绪但未接入 UI/配置；当前仍以显示名为键。
4. **结构（P2-1）**：Hook/UI 业务仍集中在 `w11cat.cpp`。
5. **测试矩阵（P3-2）**：仅当前 Win11 26H2 + 指定 StartMenu.dll 实测。
6. **GitHub Actions 首跑（P3-3）**：工作流文件在 `ci/github-workflows/`，需经网页或具备 `workflow` 权限的令牌加入 `.github/workflows/` 后首次运行。
7. **DLL 卸载与宿主**：带 Hook 状态的真实宿主内卸载未自动化测试。
8. **非管理员卸载无法移除计划任务**：Windows 限制，卸载会提示以管理员身份重跑；重装时仍可复用该任务。

## 8. 最终发布检查表

- [x] P0-1 官方 Release 固定版本 + 完整 SHA-256 + 安全 ZIP 解压 + 固定路径安装
- [x] P0-3 注入前路径/哈希/TOCTOU 缓解 + 模块加载确认
- [x] P0-4 等待结果检查、超时不释放远程内存、进程身份校验的延迟清理
- [x] P0-5 最小进程权限（0x2A）
- [x] P1-1 计划任务/快捷方式所有权校验 + 非管理员升级/卸载/重装路径（实机验证）
- [x] P1-2 DLL 六态生命周期、线程/回调等待、可重试卸载（无 Hook 环境验证）
- [x] P1-3 图像解码资源限制与缓存上限
- [x] P1-4 配置 schema v2、只读保护、损坏备份、严格 JSON、原子保存、旧配置兼容
- [x] P1-5 安装目录 ACL、事务部署回滚、唯一临时目录、日志
- [~] P2-1 部分模块拆分（基础设施 + 纯模型层已独立）
- [x] P2-2 异常日志改进 + worker 异常转 Failed
- [~] P2-3 纯模型与单测完成，尚未接入运行路径
- [x] P2-4 RVA 集中与版本/签名/可读性校验
- [x] P3-1 自动化测试（245 + 43 + 4 + 6 + 生命周期 3 轮，run_tests 全绿）
- [~] P3-2 仅当前 Win11 实测
- [~] P3-3 CI 定义已更新，待在网页启用并首跑
- [x] P3-4 发布元数据、SHA-256 清单、确定性归档（含 tests/）、verify_release 全项 OK
- [ ] P0-2 Authenticode 正式签名（缺受信任证书；框架与策略已完成）
- [x] 本机升级/卸载/重装实测记录与日志
