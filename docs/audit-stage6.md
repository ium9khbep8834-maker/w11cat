# 阶段 6 审计与验收报告：安装产品化、可信分发与工程收尾

审计日期：2026-12-31  
阶段 5 基线：`acc31bcd762544a8aebd127a2ca35a1e59d5e1e7`  
审计环境：Windows 11 26H2 Build 26300 / StartMenu.dll 2610.22004.400.0 / Windows PowerShell 5.1 / curl 8.23.0 / 非管理员会话

> 本文件随子阶段推进更新。第 1 节为阶段 6.0 只读审查结论（未修改任何生产逻辑）。

## 1. 阶段 6.0 仓库与安装链路现状

### 1.1 盘点结论

| 项目 | 现状（阶段 5 结束 `acc31bc`） | 与阶段 6 目标的关系 |
|---|---|---|
| README 一键命令 | 单条 `powershell -NoProfile -ExecutionPolicy Bypass -Command "..."` 内联脚本 | 入口是内联脚本，没有独立 bootstrap；从 GitHub Release 下载 |
| 第一段内容来源 | README 文本本身（内联） | 没有固定提交/固定哈希的 bootstrap 文件 |
| 安装包下载 URL | `https://github.com/ium9khbep8834-maker/w11cat/releases/download/v1.0.1/...` | **依赖 GitHub Release 页面与资产，不符合阶段 6 目标** |
| 版本固定 | URL 固定 `v1.0.1`；但版本号硬编码在 README、`tools/install.ps1`、`tools/make_release.ps1` | 无单一版本来源 |
| 完整性校验 | `SHA256SUMS.txt` 与 ZIP 同源于同一 GitHub Release；内联脚本校验 ZIP SHA-256、ZIP 路径/大小限制，再执行固定路径 `w11cat-1.0.1\tools\install.ps1` | 同源哈希只能防损坏，**不能证明构建者真实性**；无签名清单；无 bootstrap 信任链 |
| 浮动分支/代理 | 未使用 `master` ZIP、未使用第三方代理 | 符合要求；新方案继续保持固定版本、直连官方源 |
| `dist/` | 旧 v1.0.1 二进制：DLL `56d30945…`（792576B）、watcher `b571cb1a…`（439808B） | 与阶段 5 正式构建不一致（DLL `c4a8caf0…`）；watcher 内嵌哈希不匹配 |
| `release/release.json` | 本地构建/安装元数据（版本、提交、工具链、哈希、签名策略），不含 GitHub Release 发布逻辑 | 文件名保留，但需去除 Release 语义并统一版本/提交/产物 |
| 构建脚本 | `tools/build_zig.ps1` 两阶段构建（DLL → `expected_dll_hash.h` → watcher），支持 `-UpdateDist`；`tools/make_release.ps1` 生成元数据与确定性 ZIP | 可独立构建，但未校验源码工作树干净性、未绑定 ZIP 到签名清单 |
| 现有国内镜像 | **无**。仓库无镜像地址、无部署记录、无测试证据 | 不能编造；阶段 6.3 采用「镜像列表为空 + GitHub 固定版本备用」，镜像部署列为外部依赖 |
| GitHub Release 自动化 | `ci/github-workflows/release.yml` 仅手动触发构建并上传 Actions artifact（未创建 Release），但未被 GitHub 识别（不在 `.github/workflows/`） | 阶段 6 删除该 Release 语义工作流，只保留 CI；不恢复自动 Release |
| GitHub Actions | `.github/workflows/` 不存在，API `actions/workflows` 返回 0；`gh` 令牌 scope 为 `gist, read:org, repo`，缺 `workflow` | 需建立真实工作流并尝试推送；若权限仍阻断须如实记录 |
| 本机发布校验 | `tools/verify_release.ps1` → `VERIFY_FAIL count=1`（watcher 内嵌 DLL 哈希 vs 旧 `dist/`） | 阶段 6.2 用同一次正式构建更新 `dist/` 后应 `VERIFY_OK` |

### 1.2 安装入口调用链（阶段 6 改造前）

```
用户粘贴 README 命令（CMD 中的 powershell -Command 内联脚本）
  └─ curl.exe 下载 GitHub Release v1.0.1/SHA256SUMS.txt
       └─ 仅按 SHA-256 从同一 Release 读取 ZIP 期望哈希
  └─ curl.exe 下载 GitHub Release v1.0.1/w11cat-1.0.1.zip
       └─ 校验 ZIP SHA-256（与 SHA256SUMS 同源）
       └─ 内联检查 ZIP 条目数/大小/路径穿越/符号链接
       └─ 解压到 %TEMP%\w11cat-<guid>\extracted
  └─ 固定路径执行 extracted\w11cat-1.0.1\tools\install.ps1
       ├─ 读取包内 release/release.json、dist/SHA256SUMS.txt
       ├─ 校验包内 DLL / watcher SHA-256、Authenticode 策略（当前未签名）
       ├─ 计划任务所有权检查 → 停止已确认归属的 watcher → 事务恢复
       ├─ Invoke-W11CatFileDeploy（Preparing→…→Committed，失败回滚）
       ├─ 注册计划任务/启动项 → 启动 watcher → 确认注入
       └─ 输出安装结果与卸载命令
```

信任边界问题：

1. 内联脚本、ZIP、`SHA256SUMS.txt` 均从同一 GitHub Release 获取；能替换 Release 资产的一方可以同时替换哈希，因此**不构成独立真实性验证**。
2. 内联脚本没有独立固定版本/哈希，用户无法核对最先执行的代码。
3. 无签名清单，无独立公钥验证，无明确密钥标识。

### 1.3 阶段 6.0 不符合项清单

| 编号 | 不符合项 | 处理子阶段 |
|---|---|---|
| A1 | 一键安装依赖 GitHub Release 资产 | 6.1 / 6.3 |
| A2 | 无独立 bootstrap 与固定哈希/提交 | 6.1 |
| A3 | 无离线私钥签名清单与内置公钥验证；ZIP 与哈希同源 | 6.1 |
| A4 | 版本号散落 README / install.ps1 / make_release.ps1 | 6.2 |
| A5 | `release.json` 含 `releaseTag` Release 语义，`sourceCommit` 为旧提交 | 6.2 |
| A6 | `dist/` 为旧二进制，与 HEAD 构建、`expected_dll_hash.h` 不一致；`verify_release.ps1` 失败 1 项 | 6.2 |
| A7 | 无真实国内镜像；无多源失败切换框架 | 6.3 |
| A8 | 无 `.github/workflows/` 真实 Actions；`ci/github-workflows/release.yml` 带 Release 语义 | 6.4 |
| A9 | README 仍描述 GitHub Release 安装/校验路径，未覆盖升级、降级、卸载保留策略与故障排查 | 6.5 |
| A10 | 安装器无降级保护；安装输出未展示下载源/版本来源 | 6.3 |
| A11 | 旧 `ci/github-workflows/README.md` 引导把 release.yml 放进 `.github/workflows` | 6.4 |

### 1.4 最小修改方案（阶段 6 实施路线）

- **6.1 可信链**：新增 `VERSION` 单一版本来源；'离线私钥 RSA-2048（PKCS#1 v1.5 + SHA-256）签名的发布清单 `release-manifest.json/.sig`；模板生成式 `dist/bootstrap.ps1`（内置公钥、keyId、期望版本与源码提交、默认源列表，先验签再校验 ZIP 大小/SHA-256，再安全解压并执行固定路径 `tools/install.ps1`）；私钥仅保存在仓库外维护者目录，公钥公开于 `release/public-key.xml`。
- **6.2 元数据与 dist**：`build_zig.ps1`/`make_release.ps1` 读取 `VERSION`、校验工作树干净、更新 `dist/` 二进制、`SHA256SUMS.txt`、ZIP、`release.json`、签名清单与 `dist/bootstrap.ps1`；`verify_release.ps1` 扩展为全链校验并恢复通过。
- **6.3 多源与体验**：bootstrap 按「已配置国内镜像 → GitHub 固定 tag/提交备用」顺序下载；单源有限重试；镜像列表当前为空并在 README/报告中如实说明；安装器增加降级默认阻断、来源/版本/日志/注入结果输出。
- **6.4 CI**：`.github/workflows/ci.yml` 仅构建+测试+校验哈希/清单，不创建 Release/tag；若令牌 `workflow` scope 仍缺失则记录实际错误与替代启用步骤，不伪造 Actions 结果。
- **6.5 文档**：README 改为普通用户视角（安装、使用、升级、卸载、配置保留策略、日志、故障恢复），内部审计放 `docs/`。
- **6.6 验收**：全套测试、正式构建、真实一键安装/升级/卸载/重装、开始菜单回归、远端与标签核验。

### 1.5 阶段 6.0 结论

- 只完成盘点与方案，不修改生产逻辑。
- 国内镜像当前**未部署**；后续实现只提供多源框架与 GitHub 固定版本备用，不虚构镜像地址。
- 当前 GitHub Release 资产仅作为历史版本存在，新安装链路不再依赖；不删除历史 Release，也不新增 Release。

## 2. 阶段 6.1 可信清单与 bootstrap 验证

### 2.1 信任链设计

```
README 一键命令（CMD 粘贴，内联逻辑只做下载 + 固定哈希校验 bootstrap）
  ├─ 固定 tag v1.1.0 的 dist/bootstrap.ps1
  └─ 校验 bootstrap 文件 SHA-256 == README 内嵌字面量
       └─ 运行固定路径 bootstrap.ps1
            ├─ 内置公钥（release/public-key.xml，RSA-2048，keyId=w11cat-release-2026-rsa2048）
            ├─ 内置期望 version=1.1.0 与 sourceCommit（防回滚/错误版本）
            ├─ 按源顺序：已配置国内镜像（当前为空）→ GitHub 固定版本 raw 源
            ├─ 下载 release-manifest.json + release-manifest.sig
            ├─ 先验证 RSA PKCS#1 v1.5 / SHA-256 签名（失败即拒绝该源）
            ├─ 校验清单字段：formatVersion/product/version/sourceCommit/keyId/zip 名称/大小/哈希/DLL/watcher
            ├─ 下载 w11cat-1.1.0.zip → 校验精确大小与 SHA-256
            ├─ 安全解压（条目数/单文件/总大小限制、拒绝 .. / 绝对路径 / 盘符 / 反斜杠 / 符号链接、根路径必须为 w11cat-1.1.0/）
            ├─ 校验解压出的 dist DLL/watcher 与 release/release.json 与签名清单一致
            └─ 仅执行固定路径 w11cat-1.1.0\tools\install.ps1（不搜索、不执行其它脚本）
```

### 2.2 签名方案与实现

- 算法：RSASSA-PKCS1-v1_5 + SHA-256，RSA-2048；签名文件为清单原始字节的 Base64 文本。
- 私钥：仅存于维护者本机仓库外目录；`tools/sign_release.ps1` 拒绝使用仓库内路径的私钥，并在签名前核对私钥与 `release/public-key.xml` 一致，签名后自检。
- 公钥：`release/public-key.xml`（SHA-256 `c3c955d1d21b964fc52ce412aca8015cbb38f26722183954ab86c52d675e2e9e`），`release/key-info.json` 记录 keyId/算法/指纹；bootstrap 生成时内置公钥与 keyId。
- 清单字段由 bootstrap 与 `tools/release_trust.ps1` 双重校验；验证失败或字段不符一律失败关闭。
- 不声称 Authenticode 已签名：二进制仍未做 Authenticode 代码签名，独立真实性来自离线 RSA 签名清单；bootstrap 自身由 README 固定 SHA-256 与固定 tag 约束。

### 2.3 测试

- 新增 `tests/test_release_trust.ps1`：37 项（RSA 签名/错误密钥/篡改/截断/空签名/畸形公钥、清单签名文件、字段绑定、缺失字段、key-info 指纹、sign_release 签名与拒绝仓库内密钥/不匹配密钥、make_bootstrap 校验与占位符替换/语法）。
- 重写 `tests/test_bootstrap.ps1`：42 项（有效包、ZIP 篡改、清单篡改、错误密钥、缺签名、错误版本/提交/keyId/product/format、ZIP 大小/SHA 不符、路径穿越/绝对路径/反斜杠/越界根目录、缺失固定安装脚本、ZIP 内额外脚本不执行、解压产物与清单不一致、release.json 不一致、镜像失败切换、坏镜像版本切换、所有源失败清理、安装器退出码透传、临时目录清理）。
- 结果：`RELEASE_TRUST_TESTS pass=37 fail=0`，`BOOTSTRAP_TESTS pass=42 fail=0`。

## 3. 阶段 6.2 版本、构建元数据与分发产物统一

### 3.1 单一版本来源

- 仓库根 `VERSION`（当前 `1.1.0`）是唯一版本来源。
- `tools/build_zig.ps1` 从 `VERSION` 生成 `build/version_gen.h`，DLL 编译时内嵌并在启动日志输出 `w11cat v1.1.0 attach ...`（不新增导出、不改变 Hook/RVA/ABI）。
- `tools/make_release.ps1` 从 `VERSION` 读取版本；`tools/install.ps1` 从安装包内 `VERSION` 读取版本并与 `release/release.json` 校验；README 版本由 `verify_release.ps1` 与 `VERSION` 对照。
- `release/release.json` 去除 GitHub Release 语义（`releaseTag` 移除），新增 `sourceTreeClean`、`buildConfiguration`、`distribution`（模式、固定 tag、bootstrap 哈希、源列表、镜像列表、keyId）；`signature` 明确标注为 Authenticode 未签名，独立真实性由离线 RSA 签名清单承担。

### 3.2 构建与清单生成

- `make_release.ps1`：绑定 `-SourceCommit`（40 位 commit）；`-Final` 要求 `src/tools/tests/VERSION` 工作树干净且与 `-SourceCommit` 一致、VERSION 与提交内一致、build 产物与 dist 一致、watcher 内嵌哈希一致，并强制真实签名（拒绝 `-SkipSign`）。
- 生成顺序：bootstrap（内置公钥/keyId/版本/源码提交/源列表）→ `dist/SHA256SUMS.txt`（仅含 ZIP 内文件，避免哈希环）→ `release/release.json` → 确定性 ZIP（根目录 `w11cat-1.1.0/`，固定时间戳，排除 docs/ci/历史 zip/manifest 自身）→ 签名清单 `release-manifest.json/.sig`。
- `verify_release.ps1` 重写为全链校验：VERSION ↔ release.json ↔ dist 二进制/哈希 ↔ `expected_dll_hash.h` ↔ 公钥/密钥元数据 ↔ 清单签名与字段 ↔ ZIP 结构及包内文件逐项哈希 ↔ bootstrap 可按模板重新生成且逐字节一致 ↔ README 固定 URL/哈希且无 IEX/Release/master 依赖。

### 3.3 本子阶段状态

- 工具链与测试先落盘；正式 `dist/` 更新、最终 `sourceCommit` 绑定与 `verify_release.ps1` 通过将在最终构建提交（阶段 6.6 收尾）完成，避免中间提交出现“新脚本装旧包”。
- 当前构建：DLL 967680 字节 `82e6997e364c8bb1bb5c1fc2326cfcecead364a2258d17c925ef21d93ce8995d`（构建于 6.2 工具链；最终提交会重新构建并记录最终哈希）。

## 4. 阶段 6.3 多源下载、升级/降级与安装体验

### 4.1 多源下载与失败切换（bootstrap）

- 下载源顺序由发布元数据固定为：已配置国内镜像（当前 **0 个，尚未部署**）→ GitHub 固定版本 raw 路径 `https://raw.githubusercontent.com/ium9khbep8834-maker/w11cat/v<版本>/dist`。
- 每个源最多尝试 2 次；依次验证清单签名、清单字段、ZIP 大小与 SHA-256、ZIP 结构、解压后二进制与 `release.json`；任一校验不通过仅淘汰该源，绝不降低校验强度；所有源失败则停止并清理临时目录。
- 仅允许 `https://` 或本地测试用 `file:///` 源；拒绝明文 `http://`、未知代理、TLS 降级；下载使用系统自带 `curl.exe`（`--proto =https,file --proto-redir =https`），无 Invoke-Expression。
- 国内镜像现状：**未部署**。本机环境经本地代理访问 GitHub raw 成功（`curl` 200），但不等同于中国大陆独立网络节点验证；镜像部署列为外部依赖，README 不写入任何虚构镜像地址。多源框架与失败切换已用本地 mock 源（不可达源、坏版本源）实测。

### 4.2 升级 / 降级 / 卸载

- 安装器读取已安装 `install.json` 的版本，使用纯函数 `Compare-W11CatVersion` / `Get-W11CatInstallTransition` 判定：全新安装 / 升级 / 同版本重装 / 降级。
- 降级默认阻断（`Downgrade ... blocked by default`），需要显式 `-AllowDowngrade` 才允许并给出警告；并发/失败部署仍走既有事务回滚与恢复。
- 安装器新增 `-PackageSource` 只作展示与日志（bootstrap 传入已验证源），输出安装摘要：版本、安装目录、下载源、SHA-256 校验与源码提交、注入器状态、宿主注入结果、日志/卸载入口；失败时输出日志路径并提示未完成部署已回滚、用户配置未改动。
- 卸载输出已安装版本、用户数据保留/删除结果；数据策略保持不变（交互询问或 `-Unattended` + `-KeepData`）。
- 新增测试：安装测试 417 项（+10 版本比较/降级策略）。

### 4.3 测试结果（6.3 后）

`UNIT 378 / SECURITY 43 / RELEASE_TRUST 37 / WATCHER 4 / BOOTSTRAP 42 / INSTALL 417 / LIFECYCLE PASS / ALL_TESTS_PASSED`。
