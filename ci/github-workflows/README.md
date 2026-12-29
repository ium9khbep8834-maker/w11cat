# GitHub Actions workflow templates

Due to the upload token used for the audit release lacking the GitHub OAuth
`workflow` scope, GitHub rejected committing files under `.github/workflows/`.
The complete CI and release-build workflow definitions are kept here; to enable
them, copy both files into `.github/workflows/` with a token that has the
`workflow` scope (or via the GitHub web UI):

```powershell
New-Item -ItemType Directory -Force -Path .github\workflows
Copy-Item ci\github-workflows\ci.yml .github\workflows\ci.yml
Copy-Item ci\github-workflows\release.yml .github\workflows\release.yml
git add .github/workflows
git commit -m "ci: enable GitHub Actions workflows"
git push
```

- `ci.yml`: PowerShell parser check, two-pass zig build with embedded DLL hash,
  unit/security/watcher/bootstrap/lifecycle tests, artifacts hash record.
- `release.yml`: manual workflow dispatch that builds, tests and generates the
  unsigned release archive + SHA256SUMS + release.json artifact for signing.
