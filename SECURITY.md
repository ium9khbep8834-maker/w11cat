# 安全策略（Security Policy）

## 支持的版本

| 版本 | 是否接收安全修复 |
|---|---|
| 1.0.x（最新补丁版） | 是 |
| < 1.0.0（`pre-security-audit` 历史版本） | 否 |

## 报告漏洞

请**不要**通过公开 Issue 披露未修复的安全问题。请使用 GitHub 仓库的
**Security → Report a vulnerability**（私密漏洞报告）提交，内容尽量包括：

- 受影响版本（`release/release.json` 的 `version` 与产物 SHA-256）与 Windows / `StartMenu.dll` 版本；
- 复现步骤或概念验证（PoC）；
- 影响评估（权限边界、触发条件、是否需要本地交互）。

维护者会在确认后于后续补丁版本中修复并在 Release Notes 中致谢（如你愿意）。

## 安全模型与边界

w11cat 的工作原理是把一个 DLL 注入当前用户的 `StartMenuExperienceHost.exe`，因此以下内容属于**设计内行为**，不属于漏洞：

- 为完成注入，安装脚本会注册一条名为 `w11cat` 的当前用户登录计划任务，并启动 `w11cat-watch.exe` 跟随注入；
- DLL 以当前用户权限在开始菜单进程内运行，可读写 `%LOCALAPPDATA%\Win11StartCategoryStudio\config.json` 与 `%LOCALAPPDATA%\w11cat\logs\`；
- 安装包当前**未做 Authenticode 代码签名**，完整性依赖 GitHub Release 资产 `SHA256SUMS.txt` 的 SHA-256 校验与 watcher 内嵌的 DLL 哈希。

以下情况**视为安全问题**，欢迎报告：

- 校验可被绕过（SHA-256、固定路径、ZIP 结构检查、watcher 内嵌哈希、进程/路径所有权校验）；
- 配置 JSON、图标文件或日志内容可导致越界读写、任意路径写入/删除、代码执行或宿主崩溃；
- 卸载/安装会删除或结束不属于 w11cat 的文件、任务、进程；
- 注入器在无法证明远程线程结束时释放其仍在使用的内存；
- 发布产物与 `release/release.json` 记录的哈希 / 声明源码不一致。

## 已知未解决风险

- 未配置受信任代码签名证书（见 `docs/security-audit-report.md` P0-2）；
- 仅实测 Windows 11 26H2 Build 26300 + `StartMenu.dll 2610.22004.400.0`，其他版本依赖版本/签名探测安全降级；
- 应用身份以显示名为键，同名应用存在冲突限制（P2-3）。
