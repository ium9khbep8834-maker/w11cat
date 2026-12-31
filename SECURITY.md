# 安全策略（Security Policy）

## 支持的版本

| 版本 | 是否接收安全修复 |
|---|---|
| 1.1.x（当前 1.1.0） | 是 |
| 1.0.x | 仅历史版本，建议升级到 1.1.0 |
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
- 安装包当前**未做 Authenticode 代码签名**；独立真实性依赖离线 RSA-2048 签名的发布清单（`release-manifest.json/.sig`，公钥 `release/public-key.xml`、bootstrap 内置公钥）以及 bootstrap SHA-256 固定；SHA-256 同源清单只作完整性校验，不作为独立真实性证明；此外 watcher 内嵌 DLL SHA-256 限制只允许加载自身安装目录的匹配 DLL。

以下情况**视为安全问题**，欢迎报告：

- 校验可被绕过（SHA-256、固定路径、ZIP 结构检查、watcher 内嵌哈希、进程/路径所有权校验）；
- 配置 JSON、图标文件或日志内容可导致越界读写、任意路径写入/删除、代码执行或宿主崩溃；
- 卸载/安装会删除或结束不属于 w11cat 的文件、任务、进程；
- 注入器在无法证明远程线程结束时释放其仍在使用的内存；
- 发布产物与 `release/release.json` 记录的哈希 / 声明源码不一致。

## 已知未解决风险

- 未配置受信任代码签名证书（见 `docs/security-audit-report.md` P0-2）；当前仅具备离线签名发布清单，不声称 Authenticode 已签名；
- 签名私钥由维护者离线保管（不入库、不随包分发、不进入 CI）；如私钥遗失或泄露需更换公钥并发布新版本；
- 国内下载镜像尚未部署，当前仅使用 GitHub 固定版本备用源；
- 仅实测 Windows 11 26H2 Build 26300 + `StartMenu.dll 2610.22004.400.0`，其他版本依赖版本/签名探测安全降级；
- 应用身份以显示名为键，同名应用存在冲突限制（P2-3）。
