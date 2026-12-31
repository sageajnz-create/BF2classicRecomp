---
name: recomplauncher-triage
description: >-
  Triage live GitHub issues/PRs and RecompLauncher Developer Hub player reports
  (including attached logs, health checks, and VirusTotal status), ship verified
  releases, and reply to players on both platforms. Use when the user asks to
  check live repo/RecompLauncher status, pull RecompLauncher logs, address user
  reports, or respond to players.
---

# RecompLauncher & GitHub Issue Triage

End-to-end runbook for pulling player reports and logs from GitHub and the
RecompLauncher Developer Hub, fixing root causes, releasing, and replying.

## 1. Check Live GitHub State

Use PowerShell `ConvertFrom-Json` (avoid fragile inline `gh --jq` quoting on
Windows PowerShell 5.1):

```powershell
gh repo view --json name,url,visibility,defaultBranchRef,pushedAt,stargazerCount,forkCount,issues,pullRequests | ConvertFrom-Json | Format-List
gh issue list --state open --limit 20
gh pr list --state open --limit 20
gh api "repos/:owner/:repo/releases?per_page=10" | ConvertFrom-Json | ForEach-Object {
  $assets = ($_.assets | ForEach-Object { "$($_.name) ($($_.download_count) dl)" }) -join ", "
  "$($_.tag_name) | pre=$($_.prerelease) | $($_.published_at) | $assets"
}
```

Inspect every open issue and PR (including full diff and any embedded
`com.recomplauncher.app/game-output/*.log` excerpts):

```powershell
gh issue view <num>
gh pr view <num>
gh pr diff <num>
```

## 2. Pull RecompLauncher Developer Hub Status & Reports

Delegate to the `browser` subagent (`Model: "flash"`, read-only first) targeting
`https://recomplauncher.com/dev?view=game&game=<slug>` (for BF2classicRecomp,
slug is `bf2classicrecomp`):

- Confirm login state; if unauthenticated, pause and ask the user to log in via
  the browser pane, then resume the same subagent via `send_message`.
- Check **Synced Version**, **Detected Systems** (note if Linux/macOS is pinned
  to an older pre-release), **Health Checks** (e.g. `Setup Needs a Fix` /
  `recomplauncher.json`), and **VirusTotal** scan status.
- Open the **Player Reports** tab directly (**Needs a Reply** filter). Do not
  rely solely on the Home card's `"Waiting on You"` count, which can lag or read
  `0` when open reports exist.
- Record each report's type (`Won't Run` / `Has Problems`), platform, version,
  system specs, message, and any attached log text.

## 3. Fix, Verify, and Release

1. Merge community PRs locally first with `git merge --no-ff` after fetching
   `refs/pull/<num>/head:pr-<num>` so builds and tests are verified before
   pushing.
2. Reproduce and fix each reported issue at the root cause.
3. Verify:
   - Native build & tests: `cmake --build bf2_recomp/build --config Release --parallel`
     and `ctest --test-dir bf2_recomp/build -C Release --output-on-failure`
   - Launcher/setup tests: `python -m unittest tools/test_windows_setup.py -v`
   - Keep `recomplauncher.json` cross-platform (`program` listing both Windows
     and Linux executables) and bundled in both release scripts.
4. Bump `APP_VERSION` in `tools/windows_setup.py`, commit cleanly, and verify
   `git status -s` shows no stray artifacts.
5. Package Windows x64 release with `uv` (pinned versions from
   `tools/windows_requirements.txt`) and x64 `vcruntime140.dll` from VS Redist:
   ```powershell
   uv run --no-project --with pyinstaller==6.22.3 --with pefile==2024.8.26 `
     python tools/build_windows_release.py `
     --runtime bf2_recomp/build/Release/swbf2_recomp.exe `
     --vc-runtime "<VS_REDIST_X64>\vcruntime140.dll" `
     --version vX.Y.Z --output out/windows-release
   ```
   Generate `out/windows-release/SHA256SUMS` (`<sha256>  <zipname>`).
6. Push `main` and publish via `gh release create vX.Y.Z <zip> SHA256SUMS`.

## 4. Respond to Players & Contributors

- **GitHub issues/PRs:** Post concise replies crediting contributors, citing
  the root cause and release tag, and close resolved issues with
  `gh issue close <num> -r completed`.
- **RecompLauncher Developer Hub:** Resume the logged-in `browser` subagent via
  `send_message` to reply to each report under **Player Reports -> Needs a Reply**:
  state the cause, the new release tag, that RecompLauncher syncs GitHub every
  ~30 minutes (or players can auto-update immediately via the launcher), and ask
  for any needed follow-up detail (e.g. error text or log) if still failing.

## Validation Checklist

- All CTest and Python unit tests pass before tagging/releasing.
- Release ZIP passes `testzip()`, contains `recomplauncher.json`, and matches
  `SHA256SUMS`.
- `git status -s` is clean.
- Every open GitHub issue/PR and RecompLauncher report has an accurate reply
  referencing the live release tag.
