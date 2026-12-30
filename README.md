# w11cat · Windows 11 开始菜单分类管理器

给 Windows 11 原生开始菜单的「类别」视图加上管理能力：**点分类名字就能改名，右键卡片或磁贴就能换图标、增删应用、移动应用、新建或删除自定义分类。**

原生开始菜单、原生分类卡片、原生动画与交互全部保留。本工具只是在开始菜单进程里注入一个 DLL，操作原生数据与原生控件，新卡片同样由系统原生模板渲染——不是重写、不是独立窗口、也不是自绘界面。

![类别视图](docs/images/01-category.png)

版本：1.0.1（变更记录见下方「1.0.1 更新」；上一版为 1.0.0）

## 安装

**一行命令装好**（复制到 **CMD（命令提示符）** 回车即可，全程无需任何输入；如果在 PowerShell 窗口里，先输入 `cmd` 回车再粘贴）：

```bat
powershell -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference='Stop';$ProgressPreference='SilentlyContinue';$ver='1.0.1';$base='https://github.com/ium9khbep8834-maker/w11cat/releases/download/v'+$ver;$zn='w11cat-'+$ver+'.zip';$tmp=Join-Path ([IO.Path]::GetTempPath()) ('w11cat-'+[Guid]::NewGuid().ToString('N'));New-Item -ItemType Directory -Force -Path $tmp|Out-Null;try{Write-Host ('下载来源：官方 GitHub Release v'+$ver+'（固定版本，仅官方直连）');$sums=Join-Path $tmp 'SHA256SUMS.txt';curl.exe -fsSL --connect-timeout 10 --max-time 30 -o $sums ($base+'/SHA256SUMS.txt');if($LASTEXITCODE -ne 0){throw '无法下载发布校验清单 SHA256SUMS.txt'};$line=Get-Content -LiteralPath $sums -Encoding UTF8|Where-Object{$_ -match ('^[0-9a-fA-F]{64}\s+\*?'+[regex]::Escape($zn)+'$')}|Select-Object -First 1;if(-not $line){throw ('发布校验清单中缺少 '+$zn)};$expect=(($line -split '\s+')[0]).ToLowerInvariant();Write-Host ('版本：'+$ver+'    目标文件：'+$zn);Write-Host ('期望 SHA-256：'+$expect);$zip=Join-Path $tmp $zn;Write-Host ('正在从官方 Release 下载 '+$zn+' ...');curl.exe -fsSL --connect-timeout 10 --max-time 180 --speed-limit 1024 --speed-time 30 -o $zip ($base+'/'+$zn);if($LASTEXITCODE -ne 0){throw '下载失败'};$actual=(Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant();if($actual -ne $expect){throw ('SHA-256 校验失败：期望 '+$expect+' 实际 '+$actual+'，已终止安装')};Write-Host ('SHA-256 校验通过：'+$actual);Add-Type -AssemblyName System.IO.Compression;Add-Type -AssemblyName System.IO.Compression.FileSystem;$archive=[IO.Compression.ZipFile]::OpenRead($zip);try{$root=[IO.Path]::GetFullPath($tmp).TrimEnd('\')+'\';$total=[int64]0;$cnt=0;foreach($e in $archive.Entries){$cnt++;if($cnt -gt 500){throw 'ZIP 条目数量超过限制'};$n=$e.FullName;if([string]::IsNullOrEmpty($n) -or $n.Length -gt 1024 -or $n.Contains('\') -or $n.Contains(':') -or $n.StartsWith('/') -or $n -match '[\x00-\x1F]'){throw ('ZIP 包含非法条目：'+$n)};foreach($s in $n.Split('/')){if($s -eq '..' -or $s -eq '.'){throw ('ZIP 包含路径穿越条目：'+$n)}};if($e.Length -lt 0 -or $e.Length -gt 16MB -or ($total+$e.Length) -gt 64MB){throw ('ZIP 条目大小超限：'+$n)};$total+=$e.Length;if(((($e.ExternalAttributes -shr 16) -band 0xF000) -eq 0xA000)){throw ('ZIP 包含符号链接：'+$n)};$tgt=[IO.Path]::GetFullPath([IO.Path]::Combine($root,$n));if(-not $tgt.StartsWith($root,[StringComparison]::OrdinalIgnoreCase)){throw ('ZIP 路径穿越：'+$n)}}}finally{$archive.Dispose()};Write-Host ('ZIP 结构检查通过（'+$cnt+' 个条目）');$out=Join-Path $tmp 'extracted';New-Item -ItemType Directory -Force -Path $out|Out-Null;[IO.Compression.ZipFile]::ExtractToDirectory($zip,$out);$installer=Join-Path $out ('w11cat-'+$ver+'\tools\install.ps1');if(-not (Test-Path -LiteralPath $installer -PathType Leaf)){throw ('安装脚本不存在（固定路径）：'+$installer)};& $installer}finally{if(Test-Path -LiteralPath $tmp){Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue}}"
```

这条命令只从项目**官方 GitHub Release（固定版本 v1.0.1）**下载：

1. 先下载发布元数据 `SHA256SUMS.txt`，读取压缩包的完整 SHA-256；
2. 下载 `w11cat-1.0.1.zip` 后校验完整 SHA-256，不一致立即终止（不会自动换源或绕过校验）；
3. 解压前检查 ZIP 结构（条目数/总大小/单文件大小限制、拒绝路径穿越、绝对路径、盘符、符号链接）；
4. 从固定路径 `w11cat-1.0.1\tools\install.ps1` 执行安装（不递归搜索脚本）；
5. `install.ps1` 再校验 `release/release.json`、`dist/SHA256SUMS.txt` 中 DLL/watcher 的 SHA-256 和签名策略，并输出校验结果。

默认行为：

- 装到 `%LOCALAPPDATA%\w11cat`（安装目录 ACL 检查，无其他用户可写权限）
- 日志默认开启（`%LOCALAPPDATA%\w11cat\logs\w11cat.log`）
- 注册登录自启：登录 45 秒后启动**无窗口**的跟随注入器，之后每 3 分钟自检一次（开始菜单重启、注入器意外退出都会自动补回来）
- 立即注入当前开始菜单
- 只删除/结束属于 w11cat 的计划任务、进程与文件（不会误删无关同名任务）

已把仓库解压到本地的话，也可直接：

```powershell
powershell -ExecutionPolicy Bypass -File tools\install.ps1
```

想自定义再加参数：

| 参数 | 作用 |
|---|---|
| `-Interactive` | 逐项询问（安装目录 / 是否开日志 / 日志目录） |
| `-InstallDir "D:\w11cat"` | 指定安装目录（必须是本机绝对路径） |
| `-NoLog` | 关闭日志 |
| `-LogDir "D:\logs"` | 指定日志目录 |

装好后按 `Win` 打开开始菜单 → 右下角「视图：类别」→ 即可使用。
实测环境：Windows 11 26H2 Build 26300 + `StartMenu.dll 2610.22004.400.0`。

## 安全与完整性

- **发布来源固定**：只使用官方 GitHub Release 固定版本（`v1.0.1`），不自动从第三方代理镜像下载后执行。
- **压缩包完整性**：发布资产 `SHA256SUMS.txt` 提供压缩包 SHA-256，安装命令强制校验，失败即终止。
- **注入前校验**：`w11cat-watch.exe` 内嵌编译时生成的 `w11cat.dll` SHA-256（`src/w11cat/watch/expected_dll_hash.h`），只允许注入自身安装目录下的 `w11cat.dll`；文件被替换/篡改/路径不符时拒绝注入并写入日志。
- **最小权限注入**：只申请 `PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_WRITE`，不使用 `PROCESS_ALL_ACCESS`。
- **远程线程安全**：检查 `WaitForSingleObject`/`GetExitCodeThread`/`WriteProcessMemory` 返回值；超时或失败时不释放远程线程仍可能使用的参数内存；加载后验证目标进程实际已加载模块。
- **代码签名说明**：当前版本未配置受信任的 Authenticode 代码签名证书，因此 `release.json` 中 `signature.required=false`、状态为 `NotSigned`，完整性由发布元数据 SHA-256 与固定发布资产校验保证；签名验证框架已内置（支持校验签名链 + 期望发布者 Subject/Thumbprint，配置证书后可在 `release.json` 中开启强制签名）。
- **本地输入约束**：配置文件大小/JSON 嵌套/元素数量/字符串长度受限；图标文件限制大小、尺寸、像素数并限制缓存容量；非法 JSON/超限图片安全失败，不导致宿主崩溃。
- **配置升级与只读保护**：配置格式带 `version` 字段。旧版（v1）读取时自动迁移，下次保存写入 v2；损坏/不可读配置先备份为 `config.json.corrupt.bak` 再回退默认值；遇到比当前程序更新的版本（如 v3）时程序以**只读**方式运行，绝不覆盖磁盘上的新版本配置。
- **卸载安全**：只清理通过 `install.json` 身份校验的安装目录文件、属于 w11cat 的计划任务/快捷方式/进程。
- 更完整的审计、修复对照与测试记录见 [docs/security-audit-report.md](docs/security-audit-report.md)。

## 1.0.1 更新

- **DLL 生命周期状态机**：`Unloaded → Initializing → Running → Stopping → Stopped`，失败进入可重试的 `Failed`。worker 未退出 / Hook 回调未结束 / `MH_Uninitialize` 失败时绝不释放线程句柄、绝不关闭日志，重复调用 `W11Cat_Uninstall` 会继续重试完成清理；非 `Unloaded/Stopped` 状态拒绝重新初始化；新增只读导出 `W11Cat_GetLifecycleState` 供诊断与测试。
- **配置 schema v2 与只读保护**：旧版 v1 自动迁移；损坏配置自动备份（`.corrupt.bak`）后回退默认值；更高版本配置进入只读模式，避免新版程序写出的配置被旧版程序覆盖。严格校验 `cat:<id>` / `custom:<id>` 键，去重并丢弃非法条目。
- **更严格的 JSON 解析**：按 RFC 8259 语法解析数字（拒绝 NaN/Infinity、前导零、`1.`、溢出等）、拒绝重复键、校验 UTF-8 与代理对、字符串长度上限按字节生效。
- **注入器延迟清理**：记录目标进程创建时间，区分"线程已结束"与"进程已退出/PID 被复用"，仅在能证明安全时释放远程参数内存；`WAIT_FAILED` 同样保留记录重试。PowerShell 注入器与 C++ watcher 行为一致。
- **纯模型层**：新增 `model/app_registry.*`（应用稳定身份/去重/剪枝）与 `model/category_model.*`（分类期望状态与配置变更辅助函数），均不依赖 WinRT，已纳入离线单测。
- **测试与发布链**：单测 245 项 + 安全测试 43 项 + watcher 测试 4 项 + bootstrap 端到端 6 项 + 生命周期测试全部通过；修复测试脚本的换行符/中文输出编码依赖；新增 `.gitattributes` 统一 LF；发布包纳入 `tests/`；仓库内工具去掉本机硬编码路径。

## 使用

- **改分类名**：点一下卡片下面的分类名 → 输入新名字 → 保存。
- **右键卡片空白处**：弹出分类管理菜单（打开分类、重命名、自定义图标、添加/移除应用、新建分类；自定义分类还有删除）。
- **右键应用磁贴**（卡片里的磁贴、或展开分类后的磁贴都一样）：原生菜单照常弹出（固定到"开始"屏幕、以管理员身份运行、打开文件位置、固定到任务栏、卸载、最近…），末尾多两个二级菜单：
  - **将「应用」移动到 ▸** —— 选目标分类，点一下挪过去；
  - **w11cat 分类管理 ▸** —— 从此分类移除、改名、换图标、添加应用、新建分类等。
- **在「全部」卡片网格的空白处右键**（卡片间隙、右侧空白、行间空白）：弹出「新建分类…」；其它区域（已固定、最近使用、搜索框、展开面板等）右键保持系统原生，不会误弹。

| 想做的事 | 操作 |
|---|---|
| 改分类名 | 点分类名；或右键卡片 → 重命名分类… |
| 展开分类看全部应用 | 右键卡片 → 打开分类 |
| 换图标 | 右键卡片 → 自定义图标… → 填图片路径或选内置图标 |
| 往分类加应用 | 右键卡片 → 添加应用… → 勾选 → 保存 |
| 从分类去应用 | 右键卡片 → 移除应用…；或右键磁贴 → w11cat 分类管理 → 将「应用」从此分类移除 |
| 把应用挪到别的分类 | 右键磁贴 → 将「应用」移动到 ▸ → 选目标分类 |
| 新建分类 | 右键卡片 → 新建分类… → 名称可留空（默认「我的分类」） |
| 删自定义分类 | 右键该卡片 → 删除分类…（里面的应用自动回到原分类） |

说明：

- 只有自定义分类能删；原生分类只能改名、换图标、调整应用。
- 对话框打开时灰色遮罩只覆盖开始菜单面板范围，不会盖到桌面。
- 对话框打开时点击桌面或别的窗口，对话框会随开始菜单一起收起关闭，重新打开不会残留。
- 卡片名称改为「点一下改名」后，原生「点名称展开分类」的鼠标入口由右键「打开分类」替代（原生「更多」堆叠方块与键盘回车仍可展开）。「打开分类」需先识别到该卡片控件：右键过一次它的磁贴或空白、或点过一次名称后即会记住。

## 配置、日志、卸载

| 路径 | 作用 |
|---|---|
| `%LOCALAPPDATA%\Win11StartCategoryStudio\config.json` | 你的所有自定义（分类、改名、图标、应用归属），可手工编辑 |
| `%LOCALAPPDATA%\w11cat\install.json` | 安装身份标记（版本、来源提交、产物哈希），卸载时用于身份校验 |
| `%LOCALAPPDATA%\w11cat\logs\w11cat.log` | 扩展日志（超过 4MB 自动轮转为 .old） |
| `%LOCALAPPDATA%\w11cat\logs\watch.log` | 注入器日志（每次注入结果、完整性校验结果） |
| `%LOCALAPPDATA%\w11cat\logs\install.log` | 安装日志 |
| `%LOCALAPPDATA%\w11cat-uninstall.log` | 卸载日志 |
| `%LOCALAPPDATA%\w11cat\` | 安装的程序文件（DLL、注入器、脚本、`SHA256SUMS.txt`、`release.json`） |

```powershell
# 卸载（只清理属于 w11cat 的任务/进程/文件；询问是否删除配置）
powershell -ExecutionPolicy Bypass -File "$env:LOCALAPPDATA\w11cat\uninstall.ps1"
```

不想卸载、只想清空自定义：清空 `config.json` 里 `customs`/`renames`/`icons`/`appDest` 四个字段即可（损坏或非法配置会自动回退默认值，不会崩溃）。

## 常见问题

**重启电脑后没生效？**
看 `%LOCALAPPDATA%\w11cat\logs\watch.log` 有没有当天的记录：没有说明计划任务没跑（比如被安全软件禁用），重跑一次安装命令即可。正常时登录 45 秒后自启，最坏 3 分钟内必补上。如果日志显示 `integrity REFUSED` / `verify FAILED`，说明 DLL 被替换或路径不符合预期，请重新运行官方 Release 安装命令。

**会不会弹黑窗口？**
不会。跟随注入器 `w11cat-watch.exe` 是原生无窗口程序，不拉起 PowerShell。

**占多少资源？**
实测（4 核，开始菜单打开静止）：注入后开始菜单进程 CPU 约 0.1%、内存增量 1–9 MB；注入器常驻 2–5 MB、CPU 约 0.18%。菜单收起时自动降频。

**系统更新后失效？**
所有 Hook 目标都集中在 `src/w11cat/rva_table.h` 并逐函数做机器码签名校验；还会检查 `StartMenu.dll` 版本（仅支持 `2610.22004.400.0`），未知版本或签名不匹配时跳过相关 Hook 并记日志，界面保持原生、不会崩溃。需要按 `docs/research-log.md` 的方法重新定位偏移再编译。

**为什么安装命令要在 CMD 里运行？**
`powershell -Command "..."` 内部有 PowerShell 变量（`$var`），在 PowerShell 窗口里外层会先展开导致脚本损坏；先输入 `cmd` 回车再粘贴即可（Windows 终端默认可能是 PowerShell）。

**杀毒软件/SmartScreen 拦截怎么办？**
当前发布**未做 Authenticode 代码签名**（无受信任证书），且程序会向开始菜单进程注入 DLL，因此部分安全软件或 SmartScreen 可能提示"未知发布者"或误报。请确认下载来源是本仓库的 GitHub Release 固定地址并核对 `SHA256SUMS.txt`；拦截时选择"仍要运行/允许"或将 `%LOCALAPPDATA%\w11cat` 加入信任列表。卸载即恢复原生开始菜单。

## 从源码构建与测试

用 zig 0.15.x + Windows SDK 10.0.22621（无需 Visual Studio）：

```powershell
# 两阶段构建：DLL → 生成 expected_dll_hash.h → watcher；-UpdateDist 同步 dist 与 SHA256SUMS.txt
powershell -ExecutionPolicy Bypass -File tools\build_zig.ps1 -UpdateDist
# 运行离线单元/安全/生命周期测试
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1
# 生成发布元数据与确定性发布包（先 -UpdateMetadata，提交 release.json 后再打包）
powershell -ExecutionPolicy Bypass -File tools\make_release.ps1 -UpdateMetadata
powershell -ExecutionPolicy Bypass -File tools\verify_release.ps1
# 产物：build\w11cat.dll、build\w11cat-watch.exe、build\release\w11cat-1.0.1.zip + SHA256SUMS.txt
```

CI 工作流定义见 `ci/github-workflows/ci.yml`（PowerShell 语法检查、两阶段 zig 构建、单元/安全/watcher/bootstrap/生命周期测试、哈希记录）与 `ci/github-workflows/release.yml`（手动触发：构建 + 测试 + 生成未签名发布包与元数据，供签名后发布）。本仓库当前由维护者令牌推送（缺少 GitHub `workflow` 权限），因此工作流暂放在该目录；在网页端把两个文件添加到 `.github/workflows/` 并提交即可启用 Actions（说明见 `ci/github-workflows/README.md`）。

## 目录结构

```
w11cat/
├─ README.md
├─ SECURITY.md                    漏洞披露与安全边界说明
├─ LICENSE                        MIT
├─ dist/                          预编译成品 + SHA256SUMS.txt
├─ release/release.json           发布元数据（版本、提交、工具链、哈希、签名状态）
├─ src/w11cat/
│  ├─ w11cat.cpp                  核心 UI / Hook / 状态机
│  ├─ core/log.cpp                日志
│  ├─ model/json.*                有界 JSON 解析/转义
│  ├─ model/app_registry.*        应用注册表纯模型（稳定身份/去重/剪枝）
│  ├─ model/category_model.*      分类期望状态与配置变更纯模型
│  ├─ platform/file_utils.*       路径校验/安全原子文件读写
│  ├─ storage/config_store.*      配置模型/版本校验/只读保护/序列化
│  ├─ ui/image_loader.*           图标解码（资源限制+缓存上限）
│  ├─ runtime/lifecycle_core.h    DLL 生命周期状态机的纯决策部分（可单测）
│  ├─ image_limits.h             图像输入限制（可单测）
│  ├─ rva_table.h                 集中管理 RVA + 机器码签名
│  └─ watch/                      watcher 源码（SHA-256 内嵌哈希、最小权限、安全线程生命周期）
├─ tools/                         install / uninstall / build / watch / verify / security-common / 研究辅助脚本
├─ tests/                         单元测试、安全测试、watcher/bootstrap/生命周期测试
├─ third_party/minhook/           MinHook（BSD-2-Clause）
├─ ci/github-workflows/           GitHub Actions 工作流定义（复制到 .github/workflows 即可启用）
└─ docs/                          research-log.md、final-report.md、security-audit-report.md、images/
```

## 已知限制与未完成项

- 当前二进制未做 Authenticode 正式签名（无受信任代码签名证书）；签名策略/发布者校验框架已具备，配置证书后需开启 `release.json` 的 `signature.required` 并重签发布。
- 应用身份目前仍以显示名为主键（同名应用冲突限制）；AUMID/PFN 稳定身份因 `StartMenu.dll` 未暴露可验证的公开读取方式，评估后未强行修改内部布局（详见安全审计报告 P2-3）。
- 核心 Hook/UI 业务仍在 `src/w11cat/w11cat.cpp` 单文件内；独立基础设施（日志/JSON/路径/配置存储/图标解码）已拆分，完整拆分待后续持续重构。
- 拖拽跨分类未实现，请用右键「移动到」。
- 仅实测 `StartMenu.dll 2610.22004.400.0`（Windows 11 26H2 Build 26300）；其它版本按设计安全降级为原生界面。
- 未验证：多显示器/缩放、非中文系统、Windhawk 打包（方案见 `docs/final-report.md`）。

## 许可与免责

代码 MIT；`third_party/minhook` 为 BSD-2-Clause。本工具通过 DLL 注入修改微软开始菜单进程的运行时行为，**与 Microsoft 无关，不属于微软支持的用法**，可能因系统更新失效。请自行评估风险，异常时按上文卸载即可完全恢复原生。未修改任何系统文件（仅写入自身安装目录、`%LOCALAPPDATA%\Win11StartCategoryStudio` 配置/日志，以及一条名为 `w11cat` 的登录计划任务）。
