# GitHub Actions CI fallback copy

`ci/github-workflows/ci.yml` is the canonical Windows CI workflow definition
(triggers: push to master, pull_request, workflow_dispatch). It only builds,
runs tests and verifies the release chain; it never creates a GitHub Release
or tag and never publishes artifacts automatically.

## Why it is not under `.github/workflows/` yet

The current maintainer push token has OAuth scopes `gist, read:org, repo` but
not `workflow`. GitHub rejects pushes that add or update workflow files
(observed 2026-12-31):

```
! [remote rejected] master -> master (refusing to allow an OAuth App to create
  or update workflow `.github/workflows/ci.yml` without `workflow` scope)
```

## How to enable CI (maintainer action)

Option A (GitHub web UI): Add file -> Create new file ->
`.github/workflows/ci.yml`, paste the content of `ci/github-workflows/ci.yml`
and commit. CI then runs on the next push / pull request; use "Run workflow"
for manual dispatch.

Option B (token with `workflow` scope):

```powershell
New-Item -ItemType Directory -Force -Path .github\workflows | Out-Null
Copy-Item ci\github-workflows\ci.yml .github\workflows\ci.yml
git add .github\workflows\ci.yml
git commit -m "ci: enable Windows build and test workflow"
git push
```

Actual CI runs must be recorded from GitHub Actions (run URL + result). Local
test runs are not a substitute, and no Actions success is claimed until the
workflow runs on GitHub.
