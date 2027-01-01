# E3-r13 实验版安装验证记录（2027-01-01）

- 分支：`feature/e3-r13-p0-fixed`
- 固定发布提交（源码）：`a4e38ced66c411c107f2bdced21d9e62b6316b8f`
- 实验包提交：`d19a5e612feb5b9e506ec66ec71b12478332fb08`
- 安装脚本提交（当前分支 head，验证用）：`96ba973dd2cd23f9f6132e1fc5c5f2a489f7ac05`
- 测试环境：Windows 11 专业版 Build 26300（x64）；`StartMenu.dll 2610.22004.400.0`；Windows PowerShell 5.1.26100.10248（`powershell.exe` 执行全部安装命令）；100% DPI；单显示器；标准用户/管理员会话（实际为管理员会话安装到当前用户目录）
- 安装器：`dist/e3-r13/install-e3-r13.ps1`（提交 `96ba973`，规范化 SHA-256 `5ba94c748aada4aa13e85dd663112e8154551a6028b0d70b19c42cf7e85fa723`）
- 实验包：`dist/e3-r13/w11cat-e3-r13.zip`（提交 `d19a5e6`，SHA-256 `4d690fc56d041b62b5cb63adc181a824953e35227f269610df26129ef8e19526`，825,250 字节）
- r13 产物：`w11cat.dll` = `c79dc4391e9e909a207035c7c5259c667c43d9bd387b418fc687c039e5dd3d3a`；`w11cat-watch.exe` = `2a41565f80038cbedd70a5ed49fd53eebe13187e317a11e197847af8acc56913`
- 用户配置 `config.json` 全程 SHA-256 `2f31cfb73f1be1dabd580402094e5c7bb7be90a3c3d87e8fb4fbb61733490aed`

## 验证矩阵与结果

| # | 场景 | 操作 | 结果 |
|---|---|---|---|
| 0 | 版本核验 | 核对 buildsrc 工作树源码与 `source/w11cat.cpp.e3p-r13`、重新构建、校验修复点 | 源码 SHA 一致；重建得到 `c79dc439…` 与报告一致；修复点确认：`E3pDiffSyncVector` 接收 `IVector` 引用、不再对裸指针 `attach_abi`，`E3pSyncNativeGroup` 传自有 `vec`，`E3pSyncCustomGroup` 单次接管（早退分支不再泄漏） |
| 1 | 模拟失败回滚（已有安装） | 基线 fix-r7 已安装；执行安装脚本 `-SimulateFailureAt after_verify`（install.ps1 成功部署 r13 后注入失败） | exit=1；自动回滚成功：`w11cat.dll`→`3d345530…`、watcher→`c30ab517…`、`install.json`→`d737b69d…`、config 保持 `2f31cfb7…`；原 watcher 重启成功（`backup.json` 记录 prevLabel=`1.1.0-dev.7.2C-fix-r7`） |
| 2 | 干净环境安装（旧脚本 7d20339） | 移走安装目录、保留用户配置；执行一键命令 | 成功；哈希/配置校验通过；发现缺陷：预检写权限探测提前创建了安装目录，使全新环境 `backup.json` 记录 `installDirExisted=true`，干净环境回滚会残留新装文件 → 已在提交 `96ba973` 修复（探测已存在目录或其父目录，不再预建安装目录） |
| 3 | 干净环境回滚（修复后脚本 96ba973） | 移走安装目录；`-SimulateFailureAt after_verify` | exit=1；安装成功后自动回滚：新建安装目录被删除、新建计划任务 `w11cat` 被移除、config 保持 `2f31cfb7…`、无残留 watcher；`backup.json` 正确记录 `installDirExisted=false` |
| 4 | 干净环境一键安装（修复后脚本 96ba973，PS 5.1） | 无安装目录 + 保留用户配置；按最终一键命令执行（raw 下载→脚本 SHA 校验→固定提交下载包→包 SHA/内部文件校验→备份→复用 install.ps1→安装后校验） | exit=0；安装 `c79dc439…` / `2a41565f…`；`install.json` sourceCommit=`a4e38ce…`；config 保持 `2f31cfb7…`；watcher 启动 pid=20404；打开开始菜单 10 s：宿主 pid=16184 以 `1.1.0-dev.7.2C-e3p-r13` 注入，`crash.log` 无异常记录，宿主 PID 稳定 |
| 5 | 重复执行一键安装（r13 已安装） | 再次执行同一命令 | exit=0；同版本重装流程；备份目录 `20270101-180210` 记录原 r13 dll 哈希；安装后哈希不变；config 保持 `2f31cfb7…`；watcher 正常启动 |
| 6 | 回滚到 fix-r7 基线 | 用 `baseline-snapshot` 还原 DLL/watcher/install.json/config 并重启 watcher | 哈希还原为 `3d345530…`/`c30ab517…`/`d737b69d…`/`2f31cfb7…`；打开开始菜单后宿主以 `1.1.0-dev.7.2C-fix-r7` 注入 |
| 7 | 无 `arm.txt` 门控快速观察 | 临时移开开发运行目录 `arm.txt`，杀宿主重开菜单 10 s | 宿主稳定、无 `crash.log` 异常记录、分类视图正常渲染（仅 10 秒观察；未做长稳/交互回归，见已知限制） |

## 未测试 / 已知问题

- 下载中断/断网/权限不足场景：安装脚本实现了 curl 失败回退 GitHub Contents API、3 次重试、包/脚本 SHA-256 校验失败即终止、写入权限预检失败终止（以上代码路径未逐项注入网络故障实机验证）。
- 非管理员会话下的计划任务回退分支未单独实测（本机为管理员会话；install.ps1 自带该回退逻辑）。
- 未验证其它 Windows 11 Build、非 100% DPI、多显示器、ARM64。
- 开发期遗留的 `%LOCALAPPDATA%\w11cat\.txn`（来自 2026-12-30 v1.0.1 旧安装）被 `tools/install.ps1` 判定为无法确认状态而拒绝覆盖；本次验证前已将其归档到 `F:\w11cat-e3r13-verify\archived-old-txn`。这不是安装脚本缺陷（原有安装器安全机制），但带有旧事务残留的机器需先按安装器提示处理。
- E3 功能验收仍未完成（详见 `docs/EXPERIMENTAL-E3-R13.md` §3）；本实验版不进入 master、不替代稳定版。
- 开发门控依赖：Fix3c 面板层由 `F:\w11cat-7.2c-artifacts\stage72e\runtime\arm.txt` 存在性启用；无该文件时走旧面板层路径（r13 仅做了 10 s 快速观察，未长稳回归）。30 分钟稳定性测试是在该文件存在的环境完成。
