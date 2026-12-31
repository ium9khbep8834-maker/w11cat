# w11cat · Windows 11 开始菜单分类管理器

给 Windows 11 原生开始菜单的「类别」视图加上管理能力：**点分类名字就能改名，右键卡片或磁贴就能换图标、增删应用、移动应用、新建或删除自定义分类。**

原生开始菜单、原生分类卡片、原生动画与交互全部保留。本工具只是在开始菜单进程中加载一个 DLL，操作原生数据与原生控件；新卡片同样由系统原生模板渲染——不是重写开始菜单、不是独立窗口、也不是自绘界面。

![类别视图](docs/images/01-category.png)

当前版本：1.1.0

## 主要功能

- 原生分类卡片保留，卡片预览 4 槽紧凑显示，支持嵌套文件夹 / Suite 与「更多」堆叠展开。
- 点分类名改名；右键卡片或磁贴可打开分类、重命名、换图标、添加 / 移除应用。
- 把应用移动到其它分类；新建、重命名、删除自定义分类（删除后应用自动回到原分类）。
- 支持自定义分类图标（本地图片或内置图标），配置自动保存到本地。
- 右键应用磁贴保留系统原生菜单（固定到开始、以管理员身份运行、打开文件位置、卸载等），并追加 w11cat 分类管理入口。
- 跟随注入：登录后自动运行无窗口注入器；开始菜单宿主重启或注入器意外退出会自动补注入。

## 支持的 Windows 版本

- 仅支持 Windows 11（Build 22000 及以上，64 位）。
- 已在 **Windows 11 26H2 Build 26300 / StartMenu.dll 2610.22004.400.0 / 100% DPI 单显示器 / 非管理员会话** 实测。
- 其他 Windows 11 Build、其它 `StartMenu.dll` 版本、125%/150% DPI、多显示器尚未验证；遇到不支持的 `StartMenu.dll` 版本时会自动跳过扩展功能并保持原生界面，不会崩溃。

## 安装前准备

- Windows 11，能够访问互联网。
- 普通用户权限即可安装（安装到当前用户目录 `%LOCALAPPDATA%\w11cat`，不需要管理员权限）。
- 不需要手动下载 ZIP，不需要安装 Python / Node.js / Git / 压缩软件，也不需要修改系统 PowerShell 执行策略。
- 安装包会经过 **离线签名发布清单** 与 **SHA-256** 校验；校验失败会直接停止，不会修改系统。

## 一键安装

按 `Win + R`，输入 `cmd` 回车，然后复制下面整行粘贴到命令提示符回车（全程无需输入）：

```bat
powershell -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference='Stop';$ProgressPreference='SilentlyContinue';$bootUrl='https://raw.githubusercontent.com/ium9khbep8834-maker/w11cat/v1.1.0/dist/bootstrap.ps1';$bootApi='https://api.github.com/repos/ium9khbep8834-maker/w11cat/contents/dist/bootstrap.ps1?ref=v1.1.0';$bootSha='eb5d054c0b5a4e2ee1858da3d8a4177f9d0549ce87708eee9bed8cf0429169ab';$tmp=Join-Path ([IO.Path]::GetTempPath()) ('w11cat-boot-'+[Guid]::NewGuid().ToString('N'));New-Item -ItemType Directory -Force -Path $tmp|Out-Null;try{$b=Join-Path $tmp 'bootstrap.ps1';curl.exe -fsSL --proto '=https' --proto-redir '=https' --connect-timeout 10 --max-time 45 --max-filesize 262144 -o $b $bootUrl;if($LASTEXITCODE -ne 0){curl.exe -fsSL --proto '=https' --proto-redir '=https' -H 'Accept: application/vnd.github.raw' -H 'User-Agent: w11cat-installer' --connect-timeout 10 --max-time 45 --max-filesize 262144 -o $b $bootApi};if($LASTEXITCODE -ne 0){throw '无法下载安装引导脚本 bootstrap.ps1'};$h=(Get-FileHash -LiteralPath $b -Algorithm SHA256).Hash.ToLowerInvariant();if($h -ne $bootSha){throw ('引导脚本 SHA-256 校验失败：期望 '+$bootSha+' 实际 '+$h)};Write-Host ('安装引导 SHA-256 校验通过：'+$h);& powershell.exe -NoProfile -ExecutionPolicy Bypass -File $b;$code=$LASTEXITCODE}finally{Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue};if($code -ne 0){exit $code}"
```

如果当前在 PowerShell 窗口里，先输入 `cmd` 回车，再粘贴上面的命令。

### 安装过程会做什么

1. 下载固定版本 `v1.1.0` 的 `bootstrap.ps1`，并核对它的完整 SHA-256（与上面命令中的值一致才运行）。
2. `bootstrap.ps1` 依次尝试下载源（**已配置的国内镜像优先，当前国内镜像尚未上线；GitHub 固定版本 raw 为主备用源，raw 不可达时再尝试 GitHub 官方 Contents API**），下载 `release-manifest.json` 与签名文件。
3. 用内置公钥验证发布清单签名（RSA-2048 / SHA-256），并核对版本 `1.1.0` 与固定源码提交。
4. 校验安装包 ZIP 的大小和 SHA-256，通过安全检查后解压，再核对包内 DLL、注入器与清单元数据。
5. 只执行固定路径 `w11cat-1.1.0\tools\install.ps1`，安装到 `%LOCALAPPDATA%\w11cat`；部署失败会自动回滚。
6. 注册登录自启（计划任务，失败时回退到启动目录快捷方式），立即启动注入器并确认注入结果。

校验失败、下载失败或安装失败都会停止，并清理临时文件；不会执行未经验证的脚本，也不会修改你的自定义分类配置。

安装完成后屏幕会显示安装摘要（版本、安装目录、下载源、校验结果、注入器与注入状态、日志位置）。

### 安装后怎么用

按 `Win` 打开开始菜单，切到右下角的 **「视图：类别」** 即可看到分类卡片。

| 想做的事 | 操作 |
|---|---|
| 改分类名 | 点卡片下面的分类名；或右键卡片 → 重命名分类… |
| 展开分类看全部应用 | 右键卡片 → 打开分类 |
| 换分类图标 | 右键卡片 → 自定义图标…（填图片路径或选内置图标） |
| 往分类加应用 | 右键卡片 → 添加应用… → 勾选 → 保存 |
| 从分类移除应用 | 右键卡片 → 移除应用…；或右键磁贴 → w11cat 分类管理 → 将「应用」从此分类移除 |
| 把应用挪到别的分类 | 右键磁贴 → 将「应用」移动到 ▸ → 选目标分类 |
| 新建分类 | 右键卡片空白处 → 新建分类…（名称可留空，默认「我的分类」） |
| 删除自定义分类 | 右键该卡片 → 删除分类…（里面的应用自动回到原分类） |
| 展开/收起含「更多」堆叠的分类 | 点击卡片右下角的堆叠块，或右键卡片 → 打开分类 |

说明：

- 只有自定义分类能删除；原生分类可以改名、换图标、调整应用。
- 右键菜单里的原生入口（固定、以管理员身份运行、打开文件位置等）仍由系统提供，w11cat 只追加自己的二级菜单。
- 对话框只覆盖开始菜单范围；点击桌面或其它窗口时随开始菜单一起收起。
- 卡片名称改为「点一下改名」后，需要先右键过一次它的磁贴或空白处（或点过一次名称），才能用「打开分类」；原生「更多」堆叠块和键盘回车仍可展开。

## 更新方法

重新执行上面「一键安装」中的同一条命令即可：

- 安装器会读取已安装版本：旧版本会自动升级到 v1.1.0，同版本会重新部署并校验。
- 升级默认保留你的分类、改名、图标与应用归属配置。
- **默认阻止降级**：如果本机已安装更高版本，安装会被拒绝并提示；确需降级时可在本地解压安装包后运行 `tools\install.ps1 -AllowDowngrade`（风险自担）。
- 更新过程中若文件部署失败会回滚到旧版本；用户配置不会被安装器改动。

## 卸载

按 `Win + R`，输入 `cmd` 回车，执行：

```bat
powershell -ExecutionPolicy Bypass -File "%LOCALAPPDATA%\w11cat\uninstall.ps1"
```

卸载会：

1. 先确认属于本安装的注入器进程已停止（无法确认时中止，不删除任何文件）。
2. 移除 w11cat 的计划任务 / 启动快捷方式；结束已注入 w11cat 的开始菜单宿主（下次打开即纯原生）。
3. 询问是否删除用户配置与日志（`%LOCALAPPDATA%\Win11StartCategoryStudio`）：选「删除」恢复完全干净的原生状态，选「保留」以后重装可沿用分类配置。
4. 删除安装目录中属于 w11cat 的文件；无法确认归属的任务、进程、文件不会删除。

自动化卸载可加参数：`-Unattended -KeepData` 表示静默卸载并保留配置；`-Unattended` 不带 `-KeepData` 会删除配置与日志。

## 配置、日志与恢复

| 路径 | 作用 |
|---|---|
| `%LOCALAPPDATA%\Win11StartCategoryStudio\config.json` | 自定义分类、改名、图标、应用归属（可备份，可手工编辑） |
| `%LOCALAPPDATA%\w11cat\install.json` | 安装身份与版本记录（卸载/升级时用于身份与版本校验） |
| `%LOCALAPPDATA%\w11cat\logs\install.log` | 安装日志（含失败原因、事务恢复记录） |
| `%LOCALAPPDATA%\w11cat\logs\w11cat.log` | 扩展运行日志（超过 4MB 自动轮转为 .old） |
| `%LOCALAPPDATA%\w11cat\logs\watch.log` | 注入器日志（注入结果、完整性校验结果） |
| `%LOCALAPPDATA%\w11cat-uninstall.log` | 卸载日志 |

**故障恢复：**

- 安装中断 / 失败：直接重新运行一键安装命令即可；安装器会自动恢复上一次未完成的事务（回滚旧版本）。若提示事务备份无法自动恢复，请保留 `%LOCALAPPDATA%\w11cat\.txn` 并按日志提示处理。
- 开始菜单没有扩展菜单：先看 `%LOCALAPPDATA%\w11cat\logs\w11cat.log` 是否有 `w11cat attach` / `StartMenu.dll` 版本日志；若版本不支持会安全跳过。重新运行一键安装可重新部署并启动注入器。
- 注入器未运行：查看 `watch.log` 是否有 `integrity REFUSED` / `verify FAILED`；出现完整性拒绝说明 DLL 被替换或路径不符，重新运行官方安装命令即可修复。
- 想临时恢复原生：先卸载，卸载后开始菜单立即恢复系统原生；配置可选保留。

## 常见问题

**会不会弹黑窗口？**  
不会。`w11cat-watch.exe` 是原生无窗口程序，不拉起 PowerShell 窗口；安装时的一次性命令行窗口结束后不再出现。

**占多少资源？**  
实测（4 核，开始菜单打开静止）：开始菜单进程 CPU 约 0.1%、内存增量约 1–9 MB；注入器常驻约 2–5 MB、CPU 约 0.18%。菜单收起时扩展降低活动频率。

**是否需要管理员权限？**  
通常不需要。当前用户目录即可安装、升级和使用；卸载时如果计划任务由管理员创建且当前不是管理员，可能提示需要管理员重跑卸载来移除计划任务。右键菜单「以管理员身份运行」是系统原生功能，实际提权由系统 UAC 完成。

**国内网络能下载吗？**  
项目已实现「国内镜像优先、官方 GitHub 固定版本备用」的多源下载框架，但**国内镜像目前尚未部署上线**，因此当前只能直连 GitHub 固定版本（`raw.githubusercontent.com`）。如果 GitHub 无法访问，安装会明确报错并清理临时文件，不会切换到未知第三方代理。镜像上线后会用同一份签名清单校验，不会降低安全性。

**系统更新后失效怎么办？**  
扩展会检查 `StartMenu.dll` 版本与机器码签名；当前仅验证 `2610.22004.400.0`。未知版本或签名不符时会跳过扩展并保持原生界面，不会崩溃。若系统更新导致入口变化，需要等待维护者更新适配版本。

**杀毒软件 / SmartScreen 提示未知发布者？**  
当前二进制未做受信任的 Authenticode 代码签名（不宣称“已签名”），且程序会向开始菜单进程加载 DLL，因此部分安全软件可能提示风险。请确认安装命令来自本仓库 README（bootstrap 文件 SHA-256 固定），并可通过手动核对哈希确认安装包；卸载即可恢复原生开始菜单。

**为什么必须在 CMD 里粘贴命令？**  
命令里的 `$变量` 如果在 PowerShell 窗口直接粘贴，会被外层提前展开导致脚本损坏。按 `Win + R` 输入 `cmd` 回车后再粘贴即可。

**支持多显示器 / 高 DPI / 其它 Windows 11 版本吗？**  
尚未实测，README 不将其标为已兼容；实测环境为 100% DPI 单显示器、Windows 11 Build 26300。遇到问题请附上 `%LOCALAPPDATA%\w11cat\logs` 日志反馈。

## 从源码构建与验证（开发/维护）

需要 zig 0.15.x 与 Windows SDK 10.0.22621（含 cppwinrt 头文件，无需 Visual Studio）：

```powershell
# 1) 两阶段构建：DLL → 生成 build/version_gen.h 与 expected_dll_hash.h → watcher
powershell -ExecutionPolicy Bypass -File tools\build_zig.ps1
# 2) 完整离线测试（单元/安全/发布信任/watcher/bootstrap/安装/生命周期）
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1
# 3) 全链校验：VERSION / release.json / 签名清单 / dist ZIP / bootstrap / README
powershell -ExecutionPolicy Bypass -File tools\verify_release.ps1
# 4) 正式产物生成（需要仓库外的离线私钥；-Final 要求源码工作树干净且绑定 -SourceCommit）
$env:W11CAT_SIGNING_KEY = 'C:\path\outside\repo\w11cat-release-private.xml'
powershell -ExecutionPolicy Bypass -File tools\make_release.ps1 -UpdateDist -Final -SourceCommit <40位提交哈希>
```

- 版本号唯一来源：仓库根 `VERSION`。
- 发布真实性：`release/release.json`（本地构建元数据）、`dist/release-manifest.json` + `dist/release-manifest.sig`（离线 RSA-2048 签名清单）、`dist/bootstrap.ps1`（内置公钥与固定版本/提交校验）、`dist/SHA256SUMS.txt`。
- 发布说明：发布清单签名不等于 Authenticode 代码签名；两者用途不同，当前仅具备前者。
- 不会创建 GitHub Release；安装不依赖 GitHub Release 页面。CI 定义见 `ci/github-workflows/ci.yml`（因维护者推送令牌缺少 `workflow` 权限，暂未直接启用，启用方式见 `ci/github-workflows/README.md`）。

## 目录结构

```
w11cat/
├─ VERSION                        唯一版本来源
├─ README.md / SECURITY.md / LICENSE
├─ dist/                          DLL、注入器、SHA256SUMS、bootstrap、签名清单、安装 ZIP
├─ release/                       release.json、公钥与密钥元数据
├─ src/w11cat/                    DLL 源码（核心 UI/Hook、模型层、平台层、运行时、注入器）
├─ tools/                         安装/卸载/构建/发布签名/校验与安全公共库
├─ tests/                         单元、安全、发布信任、引导、安装事务、生命周期测试
├─ third_party/minhook/           MinHook（BSD-2-Clause）
├─ ci/github-workflows/           GitHub Actions CI 定义（启用说明见其 README）
└─ docs/                          审计报告、代码质量报告、研究记录、截图
```

## 已知限制

- 当前二进制未做 Authenticode 代码签名；真实性由离线 RSA 签名清单 + README 固定 bootstrap 哈希保证，不声称存在绝对安全的信任锚。
- 应用身份目前以显示名为主键；同名应用可能受限制（详见 `docs/` 审计报告）。
- 仅实测 Windows 11 26H2 Build 26300 + `StartMenu.dll 2610.22004.400.0`；其它版本/DPI/多显示器未验证。
- 国内下载镜像尚未部署上线。
- GitHub Actions 工作流已写好但受当前推送令牌权限限制尚未在 GitHub 上启用；本地测试全绿不等同于 CI 已通过。
- 拖拽跨分类未实现，请使用右键「移动到」。

## 许可与免责

代码 MIT；`third_party/minhook` 为 BSD-2-Clause。本工具通过 DLL 注入修改微软开始菜单进程的运行时行为，**与 Microsoft 无关，不属于微软支持的用法**，可能因系统更新失效。请自行评估风险；异常时按上文卸载即可恢复原生。工具不修改任何系统文件，仅写入自身安装目录、`%LOCALAPPDATA%\Win11StartCategoryStudio` 配置/日志，以及名为 `w11cat` 的当前用户计划任务/启动项。
