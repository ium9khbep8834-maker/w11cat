# 阶段 A：阶段 6 遗留事项处理报告

日期：2026-12-31  
基线：`F:\win11cat` commit `5f32a04`（旧仓库 v1.1.0）

## A1. GitHub Actions 正式启用尝试

### 现状核对

- 工作流定义：`ci/github-workflows/ci.yml`（Windows runner、zig 0.15.2、PowerShell 语法检查、`tools/verify_release.ps1`、两阶段构建、`expected_dll_hash.h` 一致性、完整 `tests/run_tests.ps1`、哈希记录）。
- 触发条件：`push` 到 `master`、`pull_request`、`workflow_dispatch`。
- 边界：仅构建/测试/校验，不创建 GitHub Release、不发布 tag、不覆盖正式分发文件。

### 尝试结果（真实错误，未伪造）

1. 当前 `gh` 与 Git 凭据均为同一 OAuth App 令牌，`X-OAuth-Scopes: gist, read:org, repo`，缺少 `workflow` scope。
2. 将工作流放入 `.github/workflows/ci.yml` 并推送时，GitHub 拒绝：
   `! [remote rejected] master -> master (refusing to allow an OAuth App to create or update workflow '.github/workflows/ci.yml' without 'workflow' scope)`。
3. 因此旧仓库当前仍无 `.github/workflows/`；`actions/workflows` API 为 0，**没有得到任何 Actions 实际运行记录**。

### 维护者需要执行的授权步骤（二选一）

- 方式 1（网页）：GitHub 仓库 → Add file → Create new file → 路径 `.github/workflows/ci.yml`，粘贴 `ci/github-workflows/ci.yml` 内容并提交。
- 方式 2（令牌授权）：

```powershell
gh auth refresh -h github.com -s workflow
# 浏览器确认后
New-Item -ItemType Directory -Force -Path .github\workflows | Out-Null
Copy-Item ci\github-workflows\ci.yml .github\workflows\ci.yml
git add .github/workflows/ci.yml
git commit -m "ci: enable Windows build/test workflow"
git push
```

完成授权后，`Actions → CI` 可查看实际运行 URL/run id/结果；在此之前不宣称 CI 已通过。后续新仓库同样需要在推送 `.github/workflows/ci.yml` 前完成该授权。

## A2. Bootstrap 下载阶段安全完善

修改 `tools/bootstrap.template.ps1`：

- 移除对外部 `curl.exe` 的依赖（仍保留 HTTPS 证书默认校验，不关闭证书检查）。
- 改为 .NET `HttpWebRequest` 流式下载：
  - 仅允许 `https://`（以及仅用于本地测试的 `file:///`）；
  - 超时：连接/读取均按下载类型限制（清单 45s、签名 30s、ZIP 300s）；
  - 自动重定向最多 3 次，并检查最终 `ResponseUri.Scheme == https`，拒绝 HTTPS→HTTP 降级；
  - GitHub API 备用源附加固定 `ref=v<version>` 与 `Accept: application/vnd.github.raw`、`User-Agent` 头；
  - 下载前检查 `Content-Length`，超过上限直接失败；下载循环按 64KB 缓冲累计字节，超过上限立即中止并删除临时文件；若响应声明长度但实际传输不足则按不完整失败；
  - 任何异常/中断/超限都会删除半成品文件并返回失败，由上层切换下一源或终止安装。
- 各文件独立字节上限：
  - `release-manifest.json`：64KB（签名覆盖内容，超过直接拒绝）；
  - `release-manifest.sig`：4KB；
  - `w11cat-<版本>.zip`：取签名清单中的 `artifacts.zip.size`（下载过程最多写该字节数，下载后再要求精确相等）；
  - bootstrap 自身：README 一键命令的两次 `curl.exe` 下载均增加 `--max-filesize 262144` 与固定 SHA-256 比对。
- 保留原有：先验签名再信清单、清单字段绑定、ZIP 路径结构检查、安全解压、解压产物哈希核对、固定路径执行、失败清理。

### 新增测试（`tests/test_bootstrap.ps1`，42 → 50 项）

- 超大 manifest（>64KB）在下载阶段被拒绝，安装器未执行、临时目录清理。
- 超大签名文件（>4KB）被拒绝。
- ZIP 实际大小超过签名清单声明大小时，在下载阶段按上限中止，安装器未执行、临时目录清理。
- 原有：篡改 ZIP/清单、错误密钥、错误版本/提交/keyId/product/format、ZIP 路径穿越/绝对路径/反斜杠/根目录外条目、缺失固定脚本、ZIP 内额外脚本不执行、解压产物与清单不一致、`release.json` 不一致、镜像失败切换、全部源失败、安装器退出码透传、临时目录清理。

## A3. Windows 兼容性文档

新增 `docs/compatibility.md`，区分：
- 已实测：Win11 26H2 Build 26300 / `StartMenu.dll 2610.22004.400.0` / x64 / 非管理员 / 100% DPI 单屏 / 简体中文 / PowerShell 5.1。
- 未实测：其他 Build、其他 `StartMenu.dll`、125%/150% DPI、多显示器、管理员会话、其他语言/主题、Windows 10（不支持）。
- 未实测项目不得在 README/发行说明中写成已兼容。

## A4. 阶段 A 验证结果

- `tests/test_bootstrap.ps1`：`BOOTSTRAP_TESTS pass=50 fail=0`。
- 完整测试套件：见提交后运行记录（UNIT / SECURITY / RELEASE_TRUST / WATCHER / BOOTSTRAP / INSTALL / LIFECYCLE）。
- 旧仓库 `dist/` 仍为 v1.1.0 历史发布包；模板安全改进将在新仓库 1.0.0 正式构建中重新生成 bootstrap/清单/ZIP 并重新签名，旧仓库不再作为最终分发版本。
