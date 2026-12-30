# GitHub Actions workflow definitions

The CI and release-build workflow definitions live here instead of
`.github/workflows/` because the maintainer's current push token has the
`repo` scope but not the `workflow` scope, and GitHub rejects pushes that add
files under `.github/workflows/` without it.

To enable live CI, add the two files to `.github/workflows/` using the GitHub
web UI (Add file → Create new file → type `.github/workflows/ci.yml` and paste
the content), or from a clone authenticated with a token that has the
`workflow` scope:

```powershell
New-Item -ItemType Directory -Force -Path .github\workflows
Copy-Item ci\github-workflows\ci.yml .github\workflows\ci.yml
Copy-Item ci\github-workflows\release.yml .github\workflows\release.yml
git add .github\workflows
git commit -m "ci: enable GitHub Actions workflows"
git push
```

- `ci.yml`: PowerShell parser check, two-pass zig build with embedded DLL hash,
  unit / security / watcher / bootstrap / lifecycle tests, artifact hashes.
- `release.yml`: manual workflow dispatch that builds, tests and generates the
  unsigned release archive + `SHA256SUMS.txt` + `release.json` as workflow
  artifacts (manual signing / publishing remains a maintainer step).
