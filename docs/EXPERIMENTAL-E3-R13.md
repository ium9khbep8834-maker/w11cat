# w11cat E3-r13 P0 Fixed Experimental Build（实验测试版）

> **这是实验测试版，不是 E3 正式完成版，也不是稳定版。**
>
> - 分支：`feature/e3-r13-p0-fixed`（独立实验分支，**不合并到 master**，不覆盖稳定版）
> - DLL 版本标签：`1.1.0-dev.7.2C-e3p-r13`
> - 包版本号 `VERSION` 仍为 `1.1.0`（仅为复用现有 `tools/install.ps1` 的版本格式校验与“同版本重装”流程，**不代表官方 1.1.0 发布**）
> - 安装器复用仓库现有 `tools/install.ps1` / `tools/security-common.ps1` 的事务部署、回滚、ACL、计划任务与 watcher 校验机制，不改变稳定版安装入口（README 中的 v1.1.0 一键安装命令保持原样）

## 1. 本版本修了什么

修复 E3 正式整合管线的 P0 崩溃（COM 对象提前释放 / Use-After-Free）：

- **根因**：`E3pSyncNativeGroup` 通过 `g_getApps` 取得原生分类组 `Apps` 向量的引用并用 `winrt::attach_abi` 接管后，又把同一个裸指针传入 `E3pDiffSyncVector`，后者**再次** `winrt::attach_abi`（不 AddRef 直接接管）。两个 `IInspectable` 包装共同“拥有”同一份引用，函数结束时各 Release 一次，导致 `AllAppsGroupViewModel.Apps` 向量引用计数归零被销毁，而原生 group VM 仍保存悬垂接口指针。
- **表现**：下一轮 `ApplyPass` 原生枚举对悬垂对象执行 `try_as<IVector<IInspectable>>()` QI 时崩溃（`Windows.UI.Xaml`/`ntdll` CFG failfast `0xC0000409`，或写只读页 AV `0xC0000005`）。
- **修复**：
  - `E3pDiffSyncVector` 改为接收调用方已持有的 `IVector<IInspectable>` 引用，不再对裸指针重复 `attach_abi`；
  - `E3pSyncNativeGroup` 传入自身已拥有的向量；
  - `E3pSyncCustomGroup` 在 `g_getApps` 成功后立即单次接管引用并统一传递（同时修复了早退分支的引用泄漏）。
- 构建产物（SHA-256）：
  - `w11cat.dll` = `c79dc4391e9e909a207035c7c5259c667c43d9bd387b418fc687c039e5dd3d3a`（1,331,200 字节）
  - `w11cat-watch.exe` = `2a41565f80038cbedd70a5ed49fd53eebe13187e317a11e197847af8acc56913`（439,808 字节）

## 2. 已完成的测试（开发环境，2027-01-01）

- 崩溃取证：WER LocalDumps 完整转储 + DLL 内置 VEH 捕获；PDB 行号定位到 `ApplyPass` 原生枚举；转储中确认已释放的 `convertible_observable_vector<IAllAppsItemViewModel,…>` 头部被堆空闲数据覆盖而 owner 组仍持有它。
- 对照实验：
  - 修复前（r12）+ 五层测试配置：启动后约 1 秒必崩；
  - 修复前（r12）+ **零自定义分类配置**（系统内不存在任何 Suite 对象）：同样必崩 → 证明与 Suite 内容无关；
  - 修复后（r13）同配置：均不再崩溃。
- r13 功能与稳定性：
  - 60 s 菜单开合循环 + 50 s 带 `opencat custom:e3d1` 功能循环：无崩溃；5 个 Suite 一次建成，`syncCustom` 收敛为 `size=3 ops=0`，无重建、无重复注入；
  - **30 分钟连续运行**：每 15 s 菜单开合，每 240 s 强制结束宿主共 7 次（每次由 watcher 重新注入并重建 5 个 Suite）；结果：`crashSeen=False`、转储 0、`attaches=8`、`suiteBuilt=40`(8×5)、`pidChanges=7==forcedKills`、Suite 重建 0、执行期异常 0；
  - 进入分类面板：`opencat custom:e3d1` → 原生面板标题「分类D」内以原生四宫格卡片显示 `子分类B`。

## 3. 尚未完成的 E3 项目（未通过验收）

- 五层分类在 UI 上的完整逐层进入/返回/再次进入回归（当前仅验证了原生面板能打开并显示 Suite 卡片）；
- 普通应用与子分类在**同一原生面板/网格中混排同屏显示**（当前截图中 分类D 面板仅见 `子分类B` 卡片，直属应用磁贴未同屏）；
- 五层「逐级返回」按钮的实机交互回归（E3-E）；
- 持久化往返（保存/加载/迁移）对比与同名应用、重复注入等 E3-F/E3-G 全部用例；
- 非 100% DPI、多显示器、更长时间（>30 分钟）滚动等 E7 项目；
- 未重新运行 E2-R3 harness 五层点击链路（harness 代码未改动）；
- 未运行完整的仓库自动化测试套件（`tests/run_tests.ps1`）于本实验分支。

## 4. 已知限制（重要）

- 本实验构建源自阶段 7.2-E3 的开发快照，源码内含实验探针/调试命令通道，且面板层（Fix3c）由开发运行目录存在性门控：
  `F:\w11cat-7.2c-artifacts\stage72e\runtime\arm.txt`。
  **没有该文件时 DLL 会走此前旧面板层路径（未在 r13 上做完整回归）；上文 30 分钟稳定性数据是在该文件存在的环境取得。**
- 批处理/文档里的 `VERSION=1.1.0` 仅用于复用安装器校验；安装器摘要与安装目录 `install.json` 的 `sourceCommit` 指向实验提交，`artifacts` 记录的是 r13 的 SHA-256。
- 未做 Authenticode 签名，也未重新生成离线 RSA 签名清单（私钥离线且不可用）；实验版完整性由本页与安装脚本内嵌的固定 SHA-256 保证。

## 5. 支持与未验证环境

- 已验证：Windows 11 专业版 Build 26300（x64）/ `StartMenu.dll 2610.22004.400.0` / 100% DPI / 单显示器 / 当前用户安装（Windows PowerShell 5.1 执行安装器）。
- 未验证：其它 Windows 11 Build、其它 `StartMenu.dll` 版本、125%/150% DPI、多显示器、ARM64。版本不匹配时 DLL 会安全跳过 Hook，不保证扩展功能可用。

## 6. 安装步骤（一键命令）

在 **Windows PowerShell 5.1** 中执行（或先 `cmd` 再粘贴等价命令，见交付说明）。安装脚本会：

1. 校验系统（Windows 11 Build ≥ 22000、x64、PowerShell、磁盘/临时目录、权限信息）；
2. 从 GitHub 固定提交下载本实验包并校验大小与 SHA-256（失败自动换 GitHub Contents API 重试，不回落 master/其它分支）；
3. 备份当前已安装的 `w11cat.dll`、`w11cat-watch.exe`、`install.json` 与用户配置 `config.json` 到
   `%LOCALAPPDATA%\w11cat-e3-r13-backups\<时间戳>\`，并记录 SHA-256；
4. 调用包内既有 `tools\install.ps1`（事务部署，失败自动回滚）安装到 `%LOCALAPPDATA%\w11cat`；
5. 安装后校验 `w11cat.dll` / `w11cat-watch.exe` SHA-256、`install.json` 的 sourceCommit 与 `config.json` 未被改动；
6. 任意步骤失败：自动恢复备份的 DLL、watcher、install.json 与配置并重启原 watcher；输出恢复结果与备份位置。

## 7. 卸载 / 回滚

- **卸载实验版**：执行 `powershell -ExecutionPolicy Bypass -File "%LOCALAPPDATA%\w11cat\uninstall.ps1"`（`-Unattended -KeepData` 可保留分类配置）。
- **回滚到官方稳定版 v1.1.0**：重新执行仓库 README「一键安装」中的 v1.1.0 命令即可（安装器会按版本规则升级/重装并保留用户配置）；若被“阻止降级”拦截，则先卸载（保留配置）再安装 v1.1.0。
- **回滚到安装前原版本（含 fix-r7 内部基线）**：使用安装器生成的备份目录 `%LOCALAPPDATA%\w11cat-e3-r13-backups\<时间戳>\`：
  1. 结束 `w11cat-watch` 与已加载 `w11cat.dll` 的 `StartMenuExperienceHost`；
  2. 将备份中的 `w11cat.dll`、`w11cat-watch.exe`、`install.json`（若存在）复制回 `%LOCALAPPDATA%\w11cat\`；
  3. 将备份中的 `config.json`（若存在）复制回 `%LOCALAPPDATA%\Win11StartCategoryStudio\config.json`；
  4. 按备份清单 `backup.json` 中记录的 SHA-256 校验恢复结果，然后重新启动 `w11cat-watch.exe --dll "...\w11cat.dll"`。
  （fix-r7 不是公开发行版，只存在于内部基线产物；公开用户请以官方 v1.1.0 作为回滚目标。）

## 8. 备份配置

- 用户分类配置：`%LOCALAPPDATA%\Win11StartCategoryStudio\config.json`
- 安装前请自行复制一份到安全位置（例如 `config.json.e3-r13-backup`）；安装器不会修改或删除该文件，并在备份目录中额外保留一份副本。

## 9. 如何收集崩溃日志与测试反馈

- 扩展日志：`%LOCALAPPDATA%\w11cat\logs\w11cat.log`（及 `.old`）
- 注入器日志：`%LOCALAPPDATA%\w11cat\logs\watch.log`
- 安装日志：`%LOCALAPPDATA%\w11cat\logs\install.log`
- 版本/哈希：`%LOCALAPPDATA%\w11cat\install.json` 与 `Get-FileHash %LOCALAPPDATA%\w11cat\w11cat.dll -Algorithm SHA256`
- 系统崩溃转储（若启用 WER LocalDumps）：`%LOCALAPPDATA%\CrashDumps\StartMenuExperienceHost.exe.*.dmp` 或系统 WER 报告
- 反馈请附：Windows 版本/StartMenu.dll 版本、`install.json`、上述日志尾部约 200 行、复现步骤（是否新建分类/几层嵌套/是否空分类）。
