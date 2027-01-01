---
name: shipkit
description: >
  Manages the shared wt/* worktree, PR shipping, post-learn landing, branch audit,
  and Herdr tab cleanup workflow via the shipkit CLI. Use when creating or removing
  wt/* worktrees, shipping or landing pull requests, auditing stale branches,
  or tidying finished Herdr agent tabs.
license: MIT
metadata:
  author: ray-manaloto
  version: "0.3.0"
---

# shipkit

`shipkit` provides one shared C++26 workflow for `wt/*` git worktrees,
re-runnable PR shipping, post-learn PR landing, branch auditing, and Herdr tab cleanup.

## Setup

Install via `mise` (`github:ray-manaloto/shipkit`), or wrap repo tasks (`mise run pr:ship`,
`mise run pr:land`, `mise run worktree:new`, `mise run worktree:rm`, `mise run worktree:audit`,
`mise run herdr:tidy`) around the `shipkit` binary.

## Commands and Non-Interactive Use

All commands accept `--json` for structured output.

| Command | Purpose | Key Flags |
|---|---|---|
| `shipkit worktree new <slug>` | Create `<root>/<repo>/<slug>` (root from `--root`, `$SHIPKIT_WORKTREE_ROOT` or `.shipkit.toml` `[worktree] root`; refuses without one) on `wt/<slug>` with a `PLAN_ID` that no saved plan has | `--base <ref>`, `--issue <n>`, `--root <dir>` |
| `shipkit worktree rm <slug>` | Remove the worktree git lists on `wt/<slug>` (any layout), keep `.planning` (also with `--force`) and delete the branch | `--force`, `--force-live-tabs` |
| `shipkit worktree audit` | Classify branches/worktrees, list stashes, show the age of uncommitted changes (`dirty_age_days`, missing = unknown). `--doctor` always exits 0 and reads neither | `--repo <dir>`, `--base <ref>`, `--prune-merged`, `--doctor`, `--stale-days <d>` |
| `shipkit pr ship` | Local gates, push, open/view PR, event wait, bot sweep, READY line | `--title <t>`, `--body-file <f>`, `--skip-local-gates`, `--wait-timeout <d>`, `--max-waits <n>`, `--required <csv>`, `--allow-skipped`, `--allow-docs-only-skips <name>` (repeatable), `--base <ref>` |
| `shipkit pr land` | Verify merge + `post-task-learn`, fast-forward base, `land:post`, keep `.planning`, remove worktree, `herdr tidy` | `--pr <n>`, `--skip-learn-check`, `--base <ref>`, `--force-live-tabs`, `--print-self-tab`, `--print-helper-env` |
| `shipkit pr merged` | After `gh pr merge`: is the PR merged at this commit, or why not? Read-only, never merges. Last stdout line: `SHIPKIT_RESULT {json}` | `--pr <n>`, `--sha <full sha>`, `--base <ref>`, `--wait <d>` |
| `shipkit herdr tidy` | List or close finished Herdr agent tabs whose worktree is gone | `--apply`, `--cwd <dir>`, `--keep <csv>` |

Self-land requires `betterleaks` on PATH to verify the Herdr handoff. Install `shipkit-land-gh` on the landing PATH. This executable accepts GitHub CLI arguments and obtains repository-scoped credentials at each call. The handoff worker needs access to the same executable.

Landing processes inherit only an allowlist of environment variables, including `MISE_DATA_DIR`, `MISE_CONFIG_DIR`, `MISE_CACHE_DIR` and `MISE_STATE_DIR`. `shipkit pr land --print-helper-env` prints the allowed names, one per line. With `SHIPKIT_LOG=debug`, each landing process logs its redacted arguments (`NAME=<hidden>` for an assignment, `sh -c <hidden>` for a hook command) and its variable names to stderr, never values.

To stop other agents with `--force-live-tabs`, install the user-global `roll:session` mise task. Shipkit records the live session ID of every named tab before it interrupts the first one.

Pass `--allow-docs-only-skips "Lint, Gates, and Tests" --allow-docs-only-skips "Bootstrap Convergence"`
to allow just those two exact names. Repeat the option once per eligible check.
Commas are part of the name. An empty allowlist makes no skip eligible.
For each listed skip, the workflow's successful `Changes` job must echo
its `docs_only=true` output in the `Classify changed paths` step. Shipkit checks
the skipped job's head SHA, workflow run and attempt. It waits for that attempt to finish, then
reads the log records labeled with the job and classifier step. Unfinished or inconsistent
check-run, job and attempt snapshots stay pending. Shipkit retries these and
unavailable logs until the wait expires. Missing or conflicting classifier
output prevents READY. This flag switches off `--allow-skipped` and `allow_skipped_checks = true`.
A name that is also in the `allow_skipped_checks` list still needs this proof.

## Exit Codes (`shipkit pr ship` and `shipkit pr land`)

| Exit Code | Meaning |
|---|---|
| `0` | Ready to merge (`pr ship`) or landed cleanly (`pr land`) |
| `1` | Required check failed (`RED`) or local gate failed |
| `2` | Wait timed out (re-run `shipkit pr ship` to resume) |
| `3` | Preflight refused (dirty tree, non-`wt/*` branch, auto-merge requested on the PR, disabled workflow blocker, head moved, missing learn review) |
| `4` | GitHub API unavailable after retries |

`shipkit pr merged` has its own codes. Only `0` means merged:

| Exit Code | `result` | Meaning |
|---|---|---|
| `0` | `merged` | GitHub confirms the merge of `--sha` into the base |
| `1` | `refused`, `left-queue` | Not merged. `reason` says why, `run` names the failed merge queue run |
| `11` | `queued` | Still queued when the wait ended or was stopped. Ask again |
| `12` | `unknown` | GitHub could not be read, or an option is wrong. Do not treat it as merged or as failed |

## Repo Detection and Private Repos (HTTP 403 Fallback)

`shipkit` detects the repository dynamically with `gh repo view` and derives the noreply
merge author email from `gh api user` (unless overridden via `.shipkit.toml` or `--author-email`).
A GitHub App installation token cannot read `gh api user`; there `shipkit` uses `git config user.email`
when it is a GitHub noreply address, and otherwise refuses and names both overrides.

When `repos/<owner>/<repo>/rules/branches/<base>` returns HTTP 403 (such as private repos on
GitHub Free) or has no ruleset checks, `shipkit pr ship` falls back in order:

1. `--required <csv>`, `PR_SHIP_REQUIRED` / `SHIPKIT_REQUIRED_CHECKS`, or `.shipkit.toml` `[ship] required_checks` (`repo-declared`).
2. Every check run on the PR head commit must complete `success` with at least one check run (`head-check-runs`). If all of them so far are skips from the `allow_skipped_checks` list, it waits for a check that did something.

Only `success` passes. `allow_skipped_checks = ["<exact name>"]` also accepts `skipped` and `neutral` for the named checks, `allow_skipped_checks = true` or `--allow-skipped` for all of them. A failed, cancelled or unfinished run is never excused, also not by a newer skipped run with the same name. If several workflows have a check of the same name, each has to pass. A check can also be skipped because another one failed: fix that first, and add a name only when the repository expects the skip.

`shipkit pr ship` prints which source was used and refuses upfront if a disabled workflow
produces a required check.

## Per-Repository Hooks (`.shipkit.toml` or Local Mise Tasks)

Repos can declare hooks in `.shipkit.toml` or define local `mise` tasks (`pr:ship:gates` / `ship:gates`,
`pr:land:post` / `land:post`, `worktree:new:post` / `worktree:post`):

```toml
[ship]
required_checks = ["Lint, Gates, and Tests"]
allow_skipped_checks = ["Repowise review"] # exact names, or true/false for all

[hooks]
ship_gates = "mise run -q pr:ship:gates"
land_post = "mise run -q pr:land:post"
worktree_post = "mise run -q worktree:new:post"

[worktree]
root = "~/dev/worktrees" # `--root` and `$SHIPKIT_WORKTREE_ROOT` take precedence
```

- `ship:gates` receives `SHIPKIT_REPO`, `SHIPKIT_BRANCH`, `SHIPKIT_BASE`, `SHIPKIT_HEAD`,
  and (when provided) `SHIPKIT_PR_TITLE` and `SHIPKIT_PR_BODY_FILE`.
- `[worktree] root` places new worktrees at `<root>/<repo>/<slug>` (see the README, "Worktree location"). Without a root, `worktree new` refuses: set one, or pass `--root <dir>` for a trial. Older worktrees at the sibling `<repo>-<slug>` path stay recognised, and with a root also those at `<repo>.worktrees/<slug>`.
- `land:post` runs in the fast-forwarded main checkout with `VIRTUAL_ENV`, `DOTFILES_DOCTOR_SCOPE`,
  `MISE_PROJECT_ROOT`, and `MISE_CONFIG_ROOT` unset (warn-only).
  `pr land` holds the landing lock `<git-common-dir>/shipkit-land.lock` through this hook, so the hook must not wait for it.
  If the main checkout is on another branch, landing updates the local base ref directly,
  skips this hook and saves the plans under `<git-common-dir>/.planning/`.
  Landing, `worktree audit --prune-merged` and `worktree rm` (also with `--force`) save every plan folder and never
  overwrite a saved one. When one differs,
  when `.planning/` holds a loose entry other than `.active_plan` or an unchanged tracked file, or when `.planning` is
  a link, they refuse, keep the worktree and name the entry. `worktree rm` refuses tracked loose files too: move them
  into a plan folder or out of the worktree, commit that and run it again. `--force` lists the commits it gives up.
  `worktree rm` also refuses, and keeps the branch, when it finds no worktree for the slug or the folder is missing.
  Follow the message: `git worktree repair <new path>` for a moved folder, `git branch -d` for a merged branch.
  All three refuse while a merge, rebase, `git am`, cherry-pick, revert or bisect is in progress in the worktree
  (`worktree rm` only without `--force`): finish or abort it, `git bisect reset` ends a forgotten bisect.
  Local-only base commits still block landing.

## Shipping Protocol

1. Create a worktree with `shipkit worktree new <slug>`.
2. Run repository review gates, then `shipkit pr ship --title "<title>" --body-file <file>`.
   Without an open PR it refuses before the gates and the push when one of the two is missing.
3. `shipkit pr ship` never merges automatically. Repository-level `allow_auto_merge` alone
   only warns; an actual auto-merge request on the PR refuses (disable it with
   `gh pr merge --disable-auto`). Once `READY`, re-run `hk` on the exact head
   and run the exact printed `gh pr merge <n> -R <repo> --merge --match-head-commit <sha> --author-email <noreply>` command.
4. Record the `post-task-learn` review for `PLAN_ID`.
5. Run `shipkit pr land` from the merged worktree (`--skip-learn-check` requires explicit owner approval).
