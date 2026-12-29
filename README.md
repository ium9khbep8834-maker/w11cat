# w11cat · Windows 11 开始菜单分类管理器

给 Windows 11 原生开始菜单的「类别」视图加上管理能力：**点分类名字就能改名，右键卡片或磁贴就能换图标、增删应用、移动应用、新建或删除自定义分类。**

原生开始菜单、原生分类卡片、原生动画与交互全部保留。本工具只是在开始菜单进程里注入一个 DLL，操作原生数据与原生控件，新卡片同样由系统原生模板渲染——不是重写、不是独立窗口、也不是自绘界面。

![类别视图](docs/images/01-category.png)

版本：1.0.0

## 功能

| 功能 | 入口 |
|---|---|
| 重命名分类 | **直接点卡片下方的名称** → 弹出改名框；或右键卡片 → 重命名分类… |
| 自定义分类图标（本地图片 / 内置图标） | 右键卡片 → 自定义图标… |
| 向分类添加应用 / 移除应用 | 右键卡片 → 添加应用… / 移除应用… |
| 把应用挪到别的分类 | 右键磁贴 → 将「应用」移动到 ▸（挪完不会退出当前展开展示，可接着挪下一个） |
| 应用原生操作（以管理员身份运行、打开文件位置、固定到任务栏、卸载…） | 右键磁贴 → 原生菜单照常弹出，末尾追加两个二级菜单 |
| 展开分类（查看该分类全部应用） | 右键卡片 → 打开分类；或点卡片右下角「更多」堆叠方块；或键盘聚焦名称后回车 |
| 新建 / 删除自定义分类 | 右键卡片 → 新建分类… / 删除分类…；或在「全部」卡片网格空白处右键 → 新建分类… |

所有修改立即生效并自动保存；开始菜单重启、电脑重启后依然有效。

![右键菜单](docs/images/02-context-menu.png)

## 安装

**一行命令装好**（复制到 **CMD（命令提示符）** 回车即可，全程无需任何输入；如果在 PowerShell 窗口里，先输入 `cmd` 回车再粘贴）：

```bat
powershell -NoProfile -ExecutionPolicy Bypass -Command "$ProgressPreference='SilentlyContinue';$ua='Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36';$r='https://github.com/ium9khbep8834-maker/w11cat/archive/refs/heads/master.zip';$c=@(@('GitHub 直连       ','https://codeload.github.com/ium9khbep8834-maker/w11cat/zip/refs/heads/master'),@('gh-proxy.com      ','https://gh-proxy.com/'+$r),@('gh-proxy.org      ','https://gh-proxy.org/'+$r),@('gh.monlor.com     ','https://gh.monlor.com/'+$r),@('ghproxy.imciel.com','https://ghproxy.imciel.com/'+$r),@('ghproxy.net       ','https://ghproxy.net/'+$r));Write-Host '正在检测下载线路...';$sw=[Diagnostics.Stopwatch]::StartNew();$t=@();foreach($x in $c){try{$q=[Net.HttpWebRequest]::Create($x[1]);$q.Method='HEAD';$q.Timeout=2000;$q.ReadWriteTimeout=2000;$q.AllowAutoRedirect=$true;$q.UserAgent=$ua;$ar=$q.BeginGetResponse($null,$null);$t+=@{n=$x[0];u=$x[1];q=$q;ar=$ar;ms=-1;ok=$false}}catch{$t+=@{n=$x[0];u=$x[1];q=$null;ar=$null;ms=-1;ok=$false}}};while($sw.ElapsedMilliseconds -lt 2200 -and (@($t|Where-Object{$_.ms -lt 0}).Count -gt 0)){foreach($o in $t){if($o.ms -lt 0 -and $o.ar -and $o.ar.IsCompleted){$o.ms=[int]$sw.ElapsedMilliseconds;try{$p=$o.q.EndGetResponse($o.ar);$o.ok=(([int]$p.StatusCode -eq 200) -and ($o.ms -le 2000));$p.Close()}catch{$o.ok=$false}}};Start-Sleep -Milliseconds 10};foreach($o in $t){if($o.ok){Write-Host ('[OK]   '+$o.n+' '+$o.ms+' ms') -ForegroundColor Green}elseif($o.ms -lt 0 -or $o.ms -ge 2000){Write-Host ('[FAIL] '+$o.n+' 超时') -ForegroundColor DarkGray}else{Write-Host ('[FAIL] '+$o.n+' 失败') -ForegroundColor DarkGray}};$ok=@($t|Where-Object{$_.ok}|Sort-Object {[int]$_.ms});$pick=if($ok.Count -gt 0){$ok[0]}else{$t[0]};Write-Host '';Write-Host ('已选择：'+($pick.n).Trim());Write-Host '正在下载 w11cat...';$z=$env:TEMP+'\w11cat.zip';$us=@();foreach($o in $ok){$us+=$o};if(@($us|Where-Object{$_.u -eq $t[0].u}).Count -eq 0){$us+=$t[0]};$got=$false;foreach($o in $us){curl.exe -fsSL --connect-timeout 5 --max-time 45 --speed-limit 1024 --speed-time 10 -A $ua -o $z $o.u 2>$null;if($LASTEXITCODE -eq 0 -and (Test-Path $z) -and (((Get-Content $z -Encoding Byte -TotalCount 2) -join ',') -eq '80,75')){$got=$true;break};Write-Host ('[!] '+($o.n).Trim()+' 下载失败，换用备用线路...') -ForegroundColor Yellow};if(-not $got){Write-Host '下载失败，请检查网络后重试' -ForegroundColor Red;exit 1};Write-Host '正在解压并安装...';Expand-Archive $z ($env:TEMP+'\w11cat-src') -Force;& (Get-ChildItem ($env:TEMP+'\w11cat-src') -Recurse -Filter install.ps1|Select-Object -First 1).FullName"
```

命令会先并行检测下载线路（GitHub 直连 + 几个国内镜像，每条最多 2 秒，超时或失败自动跳过），打印结果并选择延时最低的线路下载；下载的文件会校验是否为有效压缩包，失败自动换下一条线路，镜像都不可用时回退 GitHub 直连。之后解压到临时目录 → 自动安装。默认行为：

- 装到 `%LOCALAPPDATA%\w11cat`
- 日志默认开启（`%LOCALAPPDATA%\w11cat\logs\w11cat.log`）
- 注册登录自启：登录 45 秒后启动**无窗口**的跟随注入器，之后每 3 分钟自检一次（开始菜单重启、注入器意外退出都会自动补回来）
- 立即注入当前开始菜单

已把仓库解压到本地的话，也可直接：

```powershell
powershell -ExecutionPolicy Bypass -File tools\install.ps1
```

想自定义再加参数：

| 参数 | 作用 |
|---|---|
| `-Interactive` | 逐项询问（安装目录 / 是否开日志 / 日志目录） |
| `-InstallDir "D:\w11cat"` | 指定安装目录 |
| `-NoLog` | 关闭日志 |
| `-LogDir "D:\logs"` | 指定日志目录 |

装好后按 `Win` 打开开始菜单 → 右下角「视图：类别」→ 即可使用。
实测环境：Windows 11 26H2 Build 26300 + `StartMenu.dll 2610.22004.400.0`。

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
| `%LOCALAPPDATA%\w11cat\logs\w11cat.log` | 扩展日志（超过 4MB 自动轮转为 .old） |
| `%LOCALAPPDATA%\w11cat\logs\watch.log` | 注入器日志（每次注入结果） |
| `%LOCALAPPDATA%\w11cat\` | 安装的程序文件（DLL、注入器、卸载脚本） |

```powershell
# 卸载（删除计划任务 → 结束注入器与开始菜单宿主 → 询问是否删除配置 → 删除程序目录）
powershell -ExecutionPolicy Bypass -File "$env:LOCALAPPDATA\w11cat\uninstall.ps1"
```

不想卸载、只想清空自定义：清空 `config.json` 里 `customs`/`renames`/`icons`/`appDest` 四个字段即可。

## 常见问题

**重启电脑后没生效？**
看 `%LOCALAPPDATA%\w11cat\logs\watch.log` 有没有当天的记录：没有说明计划任务没跑（比如被安全软件禁用），重跑一次安装命令即可。正常时登录 45 秒后自启，最坏 3 分钟内必补上。

**会不会弹黑窗口？**
不会。跟随注入器 `w11cat-watch.exe` 是原生无窗口程序，不拉起 PowerShell。

**占多少资源？**
实测（4 核，开始菜单打开静止）：注入后开始菜单进程 CPU 约 0.1%、内存增量 1–9 MB；注入器常驻 2–5 MB、CPU 约 0.18%。菜单收起时自动降频。

**系统更新后失效？**
所有 Hook 目标都按「模块基址 + RVA」并逐函数做机器码签名校验；不匹配时只跳过该 Hook 并记日志，界面保持原生、不会崩溃。需要按 `docs/research-log.md` 的方法重新定位偏移再编译。

## 从源码构建

用 zig 0.15.x + Windows SDK 10.0.22621（无需 Visual Studio）：

```powershell
powershell -ExecutionPolicy Bypass -File tools\build_zig.ps1 -OutName w11cat
# 产物：build\w11cat.dll（注入模块）与 build\w11cat-watch.exe（无窗口注入器）
```

## 目录结构

```
w11cat/
├─ README.md
├─ LICENSE                        MIT
├─ dist/w11cat.dll                预编译成品（注入模块）
├─ dist/w11cat-watch.exe          预编译成品（无窗口跟随注入器）
├─ src/w11cat/w11cat.cpp          全部实现
├─ src/w11cat/watch/w11cat_watch.cpp   无窗口注入器源码
├─ tools/                         install / uninstall / build / watch / inject / 截图与键鼠脚本
├─ third_party/minhook/           MinHook（BSD-2-Clause）
└─ docs/                          research-log.md（逆向记录）、final-report.md、images/
```

## 已知限制

- 拖拽跨分类未实现，请用右键「移动到」。
- 仅实测 `StartMenu.dll 2610.22004.400.0`；应用按显示名匹配，同名应用可能冲突。
- 未验证：多显示器/缩放、非中文系统、Windhawk 打包（方案见 `docs/final-report.md`）。

## 许可与免责

代码 MIT；`third_party/minhook` 为 BSD-2-Clause。本工具通过 DLL 注入修改微软开始菜单进程的运行时行为，不属于微软支持的用法，可能因系统更新失效。请自行评估风险，异常时按上文卸载即可完全恢复原生。未修改任何系统文件。
