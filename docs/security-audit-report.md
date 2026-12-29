# w11cat 安全审计与整改报告

- 项目：w11cat（Windows 11 原生开始菜单分类管理扩展）
- 版本：1.0.0
- 基线提交：`pre-security-audit` = `3a86ec0d518267ce8f2153608c71d8c449f377eb`（远端重置前的 `b382e2cf41a8fd239f3543429c4d3f57a044b167` 同树）
- 整改后提交：见 `release/release.json` 的 `sourceCommit`（代码/工具/测试/文档提交）；发布元数据随后单独提交
- 测试环境：Windows 11 专业版 26H2 Build 26300.10251（x64）；`StartMenu.dll 2610.22004.400.0`
- 构建工具链：zig 0.15.2（`x86_64-windows-gnu`）+ Windows SDK 10.0.22621.0（cppwinrt）
- 报告日期：2026-12-30

> 说明：本报告按任务书要求逐项记录“原问题 / 修复位置 / 修复方式 / 测试与证据 / 状态”。状态严格区分“已修复并验证 / 已修复但未验证 / 尚未修复 / 不适用”，不把“改了代码”直接写成“漏洞已修复”。当前发布未配置受信任 Authenticode 证书，相关状态如实标注。

## 1. 风险与整改总表

| ID | 风险项 | 位置 | 状态 | 证据/说明 |
|---|---|---|---|---|
| P0-1 | 安装供应链：第三方代理镜像 + 仅查 ZIP 文件头 + 递归找 install.ps1 + 可绕过校验 | README.md、tools/install.ps1 | 已修复并验证 | 官方 GitHub Release 固定版本 v1.0.0；`SHA256SUMS.txt` 完整 SHA-256 校验；失败立即终止不换源；ZIP 结构校验拒绝穿越/绝对路径/盘符/符号链接/超限；固定路径 `w11cat-1.0.0\tools\install.ps1`；install.ps1 再校验 release.json 与 dist/SHA256SUMS.txt；单元测试与实机安装通过 |
| P0-2 | 发布签名机制（Authenticode / 发布者身份） | release/release.json、tools/make_release.ps1、tools/verify_release.ps1、tools/install.ps1、tools/security-common.ps1 | 部分完成（正式签名尚未完成） | 已实现签名状态/证书链状态/发布者 Subject/Thumbprint 校验策略与测试（`Test-SignaturePolicy` 单测覆盖接受/拒绝发布者错误/拒绝无效状态）；但当前无受信任代码签名证书，发布为 `NotSigned`、`signature.required=false`，以发布资产 SHA-256 + watcher 内嵌哈希保证完整性。该项在取得证书前**尚未完全修复** |
| P0-3 | DLL 注入前无路径/SHA-256 校验，TOCTOU | src/w11cat/watch/w11cat_watch.cpp、tools/inject.ps1、tools/watch.ps1、tools/security-common.ps1 | 已修复并验证 | watcher 编译期嵌入 `w11cat.dll` SHA-256（expected_dll_hash.h）；只允许自身目录 `w11cat.dll`；以 `FILE_SHARE_READ` 独占读句柄拒绝写入/删除并校验重解析点；哈希通过后保持句柄直到注入并确认目标模块实际加载；篡改/错误路径/同名异目录 DLL 全部拒绝（watcher 测试 4/4 + 实机注入成功） |
| P0-4 | WaitForSingleObject 超时后仍 VirtualFreeEx 远程内存；未检查返回值；失败路径泄漏 | src/w11cat/watch/w11cat_watch.cpp、tools/inject.ps1、tools/watch.ps1、tools/security-common.ps1 | 已修复（超时分支代码审查+策略单测，未做真实超时注入模拟） | 检查 OpenProcess/VirtualAllocEx/WriteProcessMemory(写入字节数)/CreateRemoteThread/GetExitCodeThread/VirtualFreeEx；仅 `WAIT_OBJECT_0` 释放远程内存；`WAIT_TIMEOUT` 保留内存并加入延迟清理队列，线程结束后再释放；`WAIT_FAILED` 不释放；加载后枚举目标模块路径确认实际加载；C# 注入器同策略。单测 `ShouldFreeRemoteMemoryAfterWait` 三个分支通过；真实超时模拟未执行（见未解决风险） |
| P0-5 | OpenProcess 申请 0x1FFFFF（过宽） | watcher、tools/inject.ps1/watch.ps1 | 已修复并验证 | 权限收紧为 `PROCESS_CREATE_THREAD(0x2) | PROCESS_VM_OPERATION(0x8) | PROCESS_VM_WRITE(0x20) = 0x2A`，不带 VM_READ/TERMINATE/CREATE_PROCESS；OpenProcess 错误分类（5 权限不足、87 进程已退出）；实机以该权限成功注入宿主（watch.log 记录 injected） |
| P1-1 | 计划任务所有权/持久化 | tools/install.ps1、tools/uninstall.ps1、tools/security-common.ps1 | 已修复并部分验证 | `Test-W11CatTaskOwned` 校验 Action 可执行文件/参数/描述标记；安装发现同名非 w11cat 任务直接拒绝；卸载仅删除通过校验的任务；快捷方式同样校验目标；单测覆盖己方/外来/同名异目录任务；实机安装/卸载成功。未真实创建外来同名任务做实机验证（单测已覆盖） |
| P1-2 | DLL 生命周期：WorkerThread 无限循环、Uninstall 不等待线程/回调、DllMain 复杂初始化 | src/w11cat/w11cat.cpp、src/w11cat/core/log.cpp | 已修复并部分验证 | 状态机 Unloaded/Initializing/Running/Uninstalling；停止事件唤醒 worker；DllMain 只做 CreateThread 级最小初始化；W11Cat_Uninstall 置 Uninstalling→停止 UI 定时器/对话框→禁用 Hook→等待 worker 退出→等待 HookCallScope 计数归零→MH_Uninitialize；`W11Cat_Initialize` 支持重复初始化；日志锁改静态 SRWLOCK；lifecycle_test 3 轮 LoadLibrary→Uninstall×2→Initialize→Uninstall→FreeLibrary 通过。真实宿主内“带 Hook 卸载”未单独自动化验证 |
| P1-3 | 图标图像解码无资源限制 | src/w11cat/ui/image_loader.cpp、src/w11cat/image_limits.h | 已修复并部分验证 | 文件 ≤8 MiB、单边 ≤4096、总像素 ≤4M（防乘法溢出）、拒绝目录/重解析点、WIC 解码错误安全失败、解码缓存上限 32 项；失败日志不打印完整路径；尺寸边界/溢出单测通过；超大/损坏图片实机路径未专项测试 |
| P1-4 | 配置 JSON 无严格限制、路径直用、原子保存 | src/w11cat/model/json.cpp、src/w11cat/storage/config_store.cpp、src/w11cat/platform/file_utils.cpp、src/w11cat/w11cat.cpp | 已修复并验证 | JSON 严格解析：深度≤32、字符串≤4096、key≤512、容器≤2048、节点≤32768、拒绝尾随垃圾/原始控制字符；配置大小≤1MiB、settings≤64KiB；customs≤64、renames≤256、icons≤256、appDest≤4096、字符串长度限制；图标路径规范化为本机绝对路径（拒绝相对/UNC/设备/.. /保留设备名/ADS）；损坏/超限配置安全回退默认；保存使用唯一临时文件+Flush+原子替换；单元测试 60 项全部通过（含旧配置迁移、损坏配置、超限配置、路径穿越） |
| P1-5 | 安装目录权限、临时文件、半更新状态、命令注入 | tools/install.ps1、tools/uninstall.ps1、tools/security-common.ps1 | 已修复并部分验证 | 安装目录 ACL 检测（拒绝/收紧 Everyone、Users 等非当前用户/SYSTEM/Administrators 写权限）；部署采用 `.stage-*`+`.backup-*` 事务性替换与失败回滚；临时下载目录唯一 GUID；固定路径执行；校验暂存副本哈希；只结束已加载旧版 w11cat.dll 的宿主；ACL 单测通过、实机安装通过；回滚分支未做故障注入测试 |
| P2-1 | 巨型 C++ 文件拆分 | src/w11cat/{core,model,platform,storage,ui}/*、rva_table.h、image_limits.h、w11cat.cpp | 部分完成 | 已真实拆分日志、文件/路径工具、JSON、配置存储、图标解码为独立编译单元（build_zig 多源编译）；Hook/UI 业务仍保留在 w11cat.cpp（强耦合原生 WinRT 对象，未强行重写以保持行为），见未解决风险 |
| P2-2 | 异常处理静默吞掉 | src/w11cat/w11cat.cpp、src/w11cat/ui/image_loader.cpp、src/w11cat/core/log.cpp | 已改进并验证构建 | 67 处空 `catch (...)` 改为限频日志 `LogUnknownException(__LINE__)`；危险路径的 hresult_error 均有上下文日志；Hook/UI 有安全边界；构建与单元测试通过；仍保留少量有明确返回值的恢复性 catch |
| P2-3 | 应用身份依赖显示名，同名应用冲突 | src/w11cat/w11cat.cpp、storage/config_store.* | 尚未修复（已完成评估） | 评估结论：StartMenu.dll 2610.22004.400.0 未导出/未发现可稳定读取的 AUMID/PFN 公开投影（PE 字符串无相关属性；IAllAppsTileViewModel 为原生内部对象）。按任务书“不擅自修改未验证内部接口/不破坏旧配置”，本版保留显示名键与旧配置兼容并记录为未解决风险，待后续实机逆向验证后再迁移 |
| P2-4 | RVA 分散、版本判断/签名校验不足 | src/w11cat/rva_table.h、src/w11cat/w11cat.cpp | 已修复并验证正常路径 | 所有 RVA 与 8 字节机器码签名集中到 rva_table.h；启动检查 StartMenu.dll 版本必须为 2610.22004.400.0，否则全部 Hook 安全降级（保持原生）；模块基址+大小边界与可读页检查后才 memcmp/解引用全局指针；factory vtable 指针先可读检查再校验槽位；实机版本识别并成功 Hook（日志 version/supported、hook 成功） |
| P3-1 | 缺少自动化测试 | tests/ | 已修复并验证 | C++ 单测 `unit_tests` 60/60；PowerShell 安全测试 43/43；watcher 完整性测试 4/4；生命周期测试 3 轮通过；`tests/run_tests.ps1` 一键运行全部通过 |
| P3-2 | 缺少 Windows 测试矩阵 | — | 部分完成/未验证 | 仅实测当前 Windows 11 26H2 Build 26300 + StartMenu.dll 2610.22004.400.0；其它 Windows 版本/语言/DPI/多显示器未测（未知版本按设计安全降级） |
| P3-3 | 缺少 CI | ci/github-workflows/ci.yml、release.yml | 部分完成（模板已提供；未写入 .github/workflows/未在 Runner 运行） | 已编写 CI（PS 语法检查、两阶段构建、测试、哈希记录）与发布构建工作流（未签名产物，供人工签名）模板；因本次上传所用 GitHub 令牌只有 `repo/gist/read:org`，缺少 `workflow` scope，GitHub API 拒绝写入 `.github/workflows/`（实测 404/403），故模板放在 `ci/github-workflows/` 并附启用说明；需在具备 workflow 权限的环境复制到 `.github/workflows/` 后生效 |
| P3-4 | 发布二进制无溯源/可复现记录 | tools/build_zig.ps1、tools/make_release.ps1、release/release.json、dist/SHA256SUMS.txt | 已修复并验证 | 构建时计算 DLL 哈希写入 watcher 头文件；dist/SHA256SUMS.txt；release.json 记录版本、源提交、构建时间、zig 版本、SDK、MinHook 文件摘要、构建参数、产物 SHA-256/大小、签名状态；确定性 ZIP（排序条目+固定时间戳）；本机连续两次构建 DLL 哈希完全一致（`a746f089…`）；verify_release.ps1 全项 OK |

## 2. 原始问题与修复前后对比（重点）

### P0-1 安装供应链
- 修复前：README 从 GitHub master 分支 + 多个第三方代理镜像测速下载；仅检查 ZIP 前两字节 `PK`；下载失败自动换源；`Get-ChildItem -Recurse -Filter install.ps1` 递归找脚本执行。
- 修复后：`README.md` 命令固定官方 Release `v1.0.0` 资产 `w11cat-1.0.0.zip`，先取官方发布元数据 `SHA256SUMS.txt`，下载后计算完整 SHA-256，不一致立即 throw 终止，无换源/降级分支；解压前逐条检查 ZIP（条目数≤500、总解压≤64MiB、单条≤16MiB、拒绝 `..`、绝对路径、盘符、反斜杠、ADS、控制字符、符号链接）；解压到唯一 GUID 临时目录；只执行固定路径 `w11cat-1.0.0\tools\install.ps1`；`install.ps1` 校验 `release/release.json` 与 `dist/SHA256SUMS.txt` 中 DLL/watcher 的 SHA-256 后才部署。不自动使用任何第三方代理。

### P0-3 / P0-4 / P0-5 注入器
- 修复前：`WaitForSingleObject(th, 15000)` 返回值未检查就 `VirtualFreeEx`；`GetExitCodeThread`、`WriteProcessMemory` written 未检查；`OpenProcess(0x1FFFFF)`；只按 DLL 文件名判模块存在；无文件哈希/路径校验。
- 修复后：最小权限 0x2A；`OpenAndVerifyDll` 用 `FILE_SHARE_READ`（禁止写/删除）打开文件→拒绝重解析点→大小上限→流式 SHA-256 →对比编译期嵌入哈希，句柄保持到注入并确认目标已加载指定完整路径模块；`WaitForSingleObject` 三分支处理：`WAIT_OBJECT_0` 才释放远程内存；`WAIT_TIMEOUT` 不释放并进入延迟清理队列（线程信号后才释放）；`WAIT_FAILED` 不释放；所有失败路径释放句柄/安全内存；PowerShell C# 注入器采用同一策略，watch.ps1/inject.ps1 均先校验路径策略与 SHA-256。

### P1-2 DLL 生命周期
- 修复前：`WorkerThread` 无限 `for(;;)`；`W11Cat_Uninstall` 只做 `MH_DisableHook` + `MH_Uninitialize`，不停止线程、不等待 Hook 回调；DllMain 初始化锁并 CreateThread。
- 修复后：状态机 + 停止事件；`W11Cat_Uninstall` 顺序：状态置 Uninstalling → 停 UI 定时器/关闭对话框 → `MH_DisableHook` → 等待 worker 退出（15s 超时保护）→ 等待所有 Hook 回调计数归零 → `MH_Uninitialize` → 关闭日志 → 状态 Unloaded；所有 10 个 Hook 入口加 `HookCallScope`（未运行状态直接转发原函数、不碰扩展状态）；`PostUi` 在 dispatcher 不可用时不再跨线程直接执行 UI；重复卸载幂等；`W11Cat_Initialize` 可重新启动。

### P1-3 / P1-4 输入安全
- 图像：文件大小、边长、像素数检查（溢出安全）、拒绝重解析点/目录、WIC 失败安全返回、缓存 32 项上限、日志不含完整路径。
- 配置：有界严格 JSON（深度/节点/容器/字符串/key/尾随数据/控制字符）；配置与 settings 文件大小上限；字段数量/长度限制；路径规范化与危险路径拒绝；损坏/超限配置安全回退；唯一临时文件+Flush+原子替换，所有返回值检查；旧配置（version=1）正常迁移读取。

### P1-1 / P1-5 安装与卸载
- 修复前：`schtasks /Delete /TN w11cat /F` 无条件删除；`Remove-Item $InstallDir -Recurse -Force` 整目录删除；直接 `Copy-Item` 覆盖；无条件 Stop-Process 所有 StartMenuExperienceHost；无 ACL 检查。
- 修复后：任务所有权校验（非本程序任务拒绝删除/覆盖）；卸载仅删通过 `install.json` 身份校验的目录内本程序文件（并重试等待文件解锁，失败明确警告，不删未知文件）；只结束本安装目录的 watcher 与加载了 w11cat.dll 的宿主；安装目录 ACL 检查/修复；暂存+备份事务部署失败回滚；安装/卸载日志（`install.log`、`%LOCALAPPDATA%\w11cat-uninstall.log`）。

## 3. 修改文件列表

新增：
- `ci/github-workflows/ci.yml`、`ci/github-workflows/release.yml`、`ci/github-workflows/README.md`（因上传令牌缺少 `workflow` 权限，暂放此目录；启用说明见该 README）
- `src/w11cat/core/log.h` / `log.cpp`
- `src/w11cat/platform/file_utils.h` / `file_utils.cpp`
- `src/w11cat/model/json.h` / `json.cpp`
- `src/w11cat/storage/config_store.h` / `config_store.cpp`
- `src/w11cat/ui/image_loader.h` / `image_loader.cpp`
- `src/w11cat/image_limits.h`、`src/w11cat/rva_table.h`
- `src/w11cat/watch/sha256.h`、`inject_policy.h`、`expected_dll_hash.h`
- `tools/security-common.ps1`、`tools/make_release.ps1`、`tools/verify_release.ps1`
- `tests/unit_tests.cpp`、`tests/lifecycle_test.cpp`、`tests/test_security.ps1`、`tests/test_watcher.ps1`、`tests/run_tests.ps1`
- `release/release.json`、`dist/SHA256SUMS.txt`
- `docs/security-audit-report.md`

修改：
- `README.md`
- `src/w11cat/w11cat.cpp`、`src/w11cat/watch/w11cat_watch.cpp`
- `tools/install.ps1`、`tools/uninstall.ps1`、`tools/inject.ps1`、`tools/watch.ps1`、`tools/cycle.ps1`
- `tools/build_zig.ps1`
- `dist/w11cat.dll`、`dist/w11cat-watch.exe`
- `docs/research-log.md`

## 4. 自动化测试结果（真实输出）

运行环境：Windows 11 26H2 Build 26300，zig 0.15.2，Windows PowerShell 5.1。命令：`powershell -NoProfile -ExecutionPolicy Bypass -File tests\run_tests.ps1`。

| 测试套件 | 结果 | 覆盖内容 |
|---|---|---|
| C++ `unit_tests.exe` | pass=60 fail=0 | JSON 有界/畸形/unicode/转义；路径规范化（穿越/UNC/设备/保留名/ADS/控制字符）；原子文件读写/大小限制；旧配置迁移/损坏配置回退/超限截断/非法图标路径丢弃；图像大小/像素/溢出边界；SHA-256 标准向量；等待结果释放策略；RVA 常量与签名表 |
| PowerShell `test_security.ps1` | pass=43 fail=0 | SHA-256 校验与清单；路径校验；ZIP 安全（合法解压、穿越/绝对/盘符/反斜杠/内嵌穿越/大小限制拒绝）；任务所有权（本程序/旧版 PS/外来/同名异目录/自定义目录标记）；安装目录身份标记；签名策略（未签名、必需、有效+发布者、错误发布者、错误指纹、无效状态、真实未签名二进制识别）；ACL 检测与收紧 |
| `test_watcher.ps1` | pass=4 fail=0 | 合法 DLL + 同目录通过校验；错误目录 --dll 拒绝；篡改一字节拒绝；异目录同名 DLL 拒绝 |
| `test_bootstrap.ps1` | pass=6 fail=0 | 用本地 mock Release（file://）端到端验证 README 一键命令：合法包通过 SHA-256+ZIP 校验并执行固定路径 install.ps1；篡改 ZIP 一字节拒绝且不执行安装；ZIP 路径穿越条目拒绝；缺失固定路径 install.ps1 拒绝 |
| `lifecycle_test.exe` | PASS cycles=3 | 连续 LoadLibrary → Uninstall×2（幂等）→ Initialize → Uninstall → FreeLibrary 无崩溃/线程残留 |
| PowerShell 语法检查 | 全部 .ps1 PARSE_OK | tools/、tests/ 下所有脚本 |
| `tools/verify_release.ps1` | VERIFY_OK | release.json / dist 清单 / 内嵌哈希 / 签名策略一致性 |

未执行/未覆盖的测试场景（如实记录）：
- 远程线程真实超时（`WAIT_TIMEOUT`）注入模拟：仅通过策略单测与代码审查，未构造阻塞型 LoadLibrary 注入做真实超时测试。
- 事务部署中途故障注入（磁盘满/权限变更）回滚未做自动化故障注入。
- 带 Hook 的真实开始菜单宿主内调用 `W11Cat_Uninstall`（当前宿主是通过结束进程卸载）；无 StartMenu 环境的 3 轮卸载测试已通过。
- 超大/畸形图片实际选择路径 UI 测试未单独执行；边界逻辑已单测。
- GitHub Actions 工作流模板尚未在 `.github/workflows/` 启用，也未在 GitHub Runner 上实际运行（上传令牌缺少 `workflow` 权限；启用步骤见 `ci/github-workflows/README.md`）。
- 代码签名：无真实证书，签名验签仅用合成对象做策略单测，未做真实证书签名/篡改验签实测。

## 5. Windows 实机测试记录

测试机：当前开发机 Windows 11 专业版 26H2 Build 26300.10251；StartMenu.dll 2610.22004.400.0。

### 5.1 安装（`tools\install.ps1`，2026-12-30 00:26）
真实日志（节选自 `install.log` 与控制台）：
```
[1] ✓ DLL SHA-256 校验通过：a746f0899d520b74abff14a3e55cee0cb81b14e0154f148e9dffbc9511afae4c
    ✓ Watcher SHA-256 校验通过：dd265ba69162bab787ff75768f9d9063f77c4eebf63e092c9bef1b540b3e7b7f
    ✓ 发布元数据：v1.0.0
    ! 签名状态：未签名（unsigned release，未配置受信任代码签名证书；完整性由发布清单 SHA-256 保证）
[2] ✓ 安装目录 ACL 检查通过（无其他用户可写权限）
[3] ✓ 检测到既有 w11cat 计划任务（属于 w11cat，可安全更新）
[5] ✓ 已停止 1 个旧 watcher 进程；已结束 1 个已加载旧版 w11cat.dll 的宿主进程
    ✓ 主程序 / 跟随注入器部署成功（事务替换）
[6] ✓ 计划任务已注册
[7] ✓ 已注入开始菜单宿主（1 个进程）
install.log: task registered action=C:\Users\Administrator\AppData\Local\w11cat\w11cat-watch.exe
install.log: install done injected=1
```
安装目录文件：`w11cat.dll`、`w11cat-watch.exe`、`watch.ps1`、`uninstall.ps1`、`security-common.ps1`、`SHA256SUMS.txt`、`release.json`、`install.json`。
宿主模块路径确认：`pid=16224 dll=C:\Users\Administrator\AppData\Local\w11cat\w11cat.dll`；`watch.log`：`injected pid=16224`。
`w11cat.log` 显示版本探测与 Hook：`[hook] hooked CategorizedGroups ... [hook] MH_EnableHook=0 [life] running`，自定义分类 `ai` 正常重建。另以篡改 DLL 副本运行 `install.ps1 -DllSource <tampered.dll>`：在步骤 1 立即报 `Integrity check failed for w11cat.dll` 并 exit 1，未修改系统。

### 5.2 卸载（`uninstall.ps1 -Unattended -KeepData`，2026-12-30 00:27）
```
[1] ✓ 已删除属于 w11cat 的计划任务
[2] ✓ 已结束 1 个本安装的 watcher 进程
[3] ✓ 已结束已注入宿主 pid=16224
[4] · 已保留配置与日志
[5] w11cat 文件删除（因宿主刚退出时文件短暂占用，已提示保留目录）
```
首次测试发现：停止宿主后立即删除，`w11cat.dll` 与 `logs\w11cat.log` 因进程句柄尚未释放而残留；已为卸载增加带重试的延迟删除（12×200ms），失败时明确警告并记录未删文件名。
修复后复测（2026-12-30 00:52）：安装新版后再次执行 `uninstall.ps1 -Unattended -KeepData`，输出 `✓ 已删除：C:\Users\Administrator\AppData\Local\w11cat`；校验 `installDirExists=False`、`configExists=True`、计划任务与 watcher 均不存在；`uninstall.log` 记录 `removed own files=11`。测试后已重新安装最终版本（宿主 pid=5396 加载本地 `w11cat.dll`，`watch.log` 记录 `injected pid=5396`）。

### 5.3 README 一键安装命令验证
- `tests/test_bootstrap.ps1` 用本地 mock Release（`file://`）端到端验证 6/6：合法包通过 SHA-256 + ZIP 检查并执行固定路径 install.ps1；篡改 ZIP 一字节 → 拒绝且不执行；ZIP 路径穿越条目 → 拒绝；缺失固定路径 install.ps1 → 拒绝。
- 真实 GitHub Release 资产已上传并校验：`SHA256SUMS.txt` 253 字节、`w11cat-1.0.0.zip` 830086 字节，下载/API 取回 SHA-256 = 本地 `3cdd8e1f0dbcb5c7cd576502e3af01ef79c72a5ee11d484cfd5b184a4a44d751`。
- 本机通过真实 `github.com/.../releases/download/` 地址执行 README 命令时，因测试网络到 GitHub 下载域名出现连接重置/超时（`curl: (56) Connection was reset` / timeout），未能在该主机完成一次真实公网下载链路实测；该失败发生在下载阶段、不是校验逻辑失败。官方 Release 资产本身与固定 URL 已通过 API/直链下载验证；公网一键安装命令的离线/模拟链路已由 bootstrap 测试覆盖。

## 6. 依赖库安全检查结果

| 依赖 | 版本/标识 | 许可 | 安全状态 |
|---|---|---|---|
| MinHook | vendored snapshot（`third_party/minhook`，文件摘要 `2fecc858e62de68b7b237f15d6fab05524c7498de64498c00c584ad0c24d8831`） | BSD-2-Clause（LICENSE 保留） | 仅本地 C 源码静态编译进 DLL；未引入网络/执行外部代码；无已知运行时依赖 |
| cppwinrt 头文件 | Windows SDK 10.0.22621.0 | Microsoft SDK | 使用系统已安装 SDK 头文件，不随仓库分发二进制 |
| zig 编译器 | 0.15.2 | MIT | 仅构建期使用 |
| PowerShell 脚本依赖 | Windows 自带 Windows PowerShell 5.1 / .NET Framework、curl.exe（Win11 自带） | 系统组件 | 不引入第三方 PowerShell 模块 |

## 7. 发布产物、SHA-256 与签名验证结果

- `release/release.json`：version=1.0.0，product=w11cat，sourceCommit 记录构建对应代码提交；工具链 zig 0.15.2、Windows SDK 10.0.22621.0；MinHook vendored digest `2fecc858e62de68b7b237f15d6fab05524c7498de64498c00c584ad0c24d8831`。
- `dist/w11cat.dll`：`a746f0899d520b74abff14a3e55cee0cb81b14e0154f148e9dffbc9511afae4c`（780288 字节）
- `dist/w11cat-watch.exe`：`dd265ba69162bab787ff75768f9d9063f77c4eebf63e092c9bef1b540b3e7b7f`（432128 字节）
- `dist/SHA256SUMS.txt`：`a746f0899d520b74abff14a3e55cee0cb81b14e0154f148e9dffbc9511afae4c *w11cat.dll` 与 `dd265ba69162bab787ff75768f9d9063f77c4eebf63e092c9bef1b540b3e7b7f *w11cat-watch.exe`
- watcher 内嵌期望哈希 `src/w11cat/watch/expected_dll_hash.h` = `a746f0899d520b74abff14a3e55cee0cb81b14e0154f148e9dffbc9511afae4c`
- 可复现构建：同一源码连续两次 `build_zig.ps1 -UpdateDist` 生成的 DLL 哈希完全一致。
- 发布资产 `w11cat-1.0.0.zip` 与 `SHA256SUMS.txt`：压缩包哈希由发布资产 `SHA256SUMS.txt` 提供（避免“报告写进压缩包内导致哈希循环依赖”）；该资产同时包含 zip 与两个内部二进制的 SHA-256。
- 签名验证结果：`Get-AuthenticodeSignature` = `NotSigned`（`SignatureType=None`），`release.json.signature.required=false` → `Test-SignaturePolicy` 放行并明确输出“未签名”警告；未配置受信任发布证书，正式公开推广前应完成 Authenticode 签名并开启强制验签。

## 8. 未解决风险与后续工作

1. **Authenticode 正式签名（P0-2 未完全完成）**：缺少受信任代码签名证书，当前发布为未签名版本；需购买/配置证书后对 `w11cat.dll`、`w11cat-watch.exe`（以及适用脚本/安装包）签名，将 `release.json.signature.required=true` 并填入期望发布者 Subject/Thumbprint，重新执行 `verify_release.ps1` 与安装测试。
2. **真实超时注入/资源回滚故障注入未实测**：`WAIT_TIMEOUT` 延迟清理、事务部署回滚仅代码审查+单测策略；建议在隔离测试机用阻塞式测试 DLL 做真实超时注入，用只读目录/磁盘满模拟部署失败。
3. **应用稳定身份（P2-3）**：仍以显示名为键；同名应用可能冲突，需后续在目标 StartMenu.dll 上实机验证可用的 AUMID/PFN 读取路径并做带迁移的配置 v2。
4. **代码结构（P2-1）**：Hook/UI 业务仍集中在 `w11cat.cpp`；可继续按 `hooks/`、`ui/` 拆分为独立编译单元，需逐次构建/回归。
5. **测试矩阵（P3-2）**：仅当前 Win11 26H2 + 指定 StartMenu.dll 实测；其他 Windows 版本/语言/缩放/多显示器未验证（未知版本默认安全降级）。
6. **GitHub Actions 启用与首跑**：工作流模板已提供在 `ci/github-workflows/`，但本次上传令牌缺少 GitHub `workflow` scope，无法写入 `.github/workflows/`；需用具备 `workflow` 权限的令牌或网页复制启用后才能在 Runner 上首跑验证。
7. **DLL 卸载与宿主**：真实宿主进程内“带 Hook 状态调用 W11Cat_Uninstall 再 FreeLibrary”未自动化测试（当前卸载通过结束宿主进程完成）；无 StartMenu 环境连续加载/卸载已验证。

## 9. 最终发布检查表

- [x] P0-1 官方 Release 固定版本 + 完整 SHA-256 + 安全 ZIP 解压 + 固定路径安装
- [x] P0-3 注入前路径/哈希/TOCTOU 缓解 + 模块加载确认
- [x] P0-4 等待结果检查、超时不释放远程内存、延迟清理、失败路径资源释放
- [x] P0-5 最小进程权限（0x2A）
- [x] P1-1 计划任务/快捷方式所有权校验
- [x] P1-2 DLL 生命周期状态机、线程/回调等待、幂等卸载（无 Hook 环境验证）
- [x] P1-3 图像解码资源限制与缓存上限
- [x] P1-4 配置 JSON 有界验证、路径约束、原子保存、旧配置兼容
- [x] P1-5 安装目录 ACL、事务部署回滚、唯一临时目录、日志
- [~] P2-1 部分模块拆分（基础设施已独立）
- [x] P2-2 异常日志改进
- [ ] P2-3 应用稳定身份（评估后留作后续）
- [x] P2-4 RVA 集中与版本/签名/可读性校验
- [x] P3-1 自动化测试（60+43+4+3 轮）
- [~] P3-2 仅当前 Win11 实测
- [~] P3-3 CI 工作流模板已提供（`ci/github-workflows/`），因令牌缺少 workflow scope 未启用/未首跑
- [x] P3-4 发布元数据、SHA-256 清单、确定性归档、可复现构建记录
- [ ] P0-2 Authenticode 正式签名（缺少受信任证书；框架与策略已完成）
- [x] 本机安装/卸载实测记录与日志
- [x] 发布前自查与文档更新
