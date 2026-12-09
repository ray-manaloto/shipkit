# shipkit

Shared PR ship/land, `wt/*` worktree lifecycle, branch audit, and Herdr tab cleanup workflow as a C++26 library (`shipkit::shipkit`), CLI (`shipkit`), and Agent Skill (`skills/shipkit/SKILL.md`).

## Install

```sh
mise use -g "github:ray-manaloto/shipkit@0.1.6"
```

## Subcommands

- `shipkit pr ship` — run repo gates, push `wt/*`, open or inspect PR, wait via `gh event listen`, sweep bot comments, and print `READY` with the sanctioned merge command.
- `shipkit pr land` — verify merged state and `post-task-learn` review, fast-forward base, run repo post-land hooks, preserve `.planning/<PLAN_ID>`, remove worktree and branch, and tidy finished Herdr agent tabs.
- `shipkit worktree new <slug>` — create `<repo>-<slug>` on `wt/<slug>`, initialize `planning-with-files`, optionally link `--issue`, and pin `mise.local.toml`.
- `shipkit worktree rm <slug>` — remove sibling `<repo>-<slug>` and delete `wt/<slug>`.
- `shipkit worktree audit` — classify local branches/worktrees (`--prune-merged`, `--doctor`).
- `shipkit herdr tidy` — list or close finished Herdr agent tabs whose worktree is gone.

Repository-level `allow_auto_merge` alone does not refuse `pr ship`: shipkit warns once
(`repo allow_auto_merge is on; proceeding ...`) and continues. It still refuses if the
target PR itself has an auto-merge request, because shipkit merges directly via the
printed `gh pr merge ...` command; disable it first with `gh pr merge --disable-auto`.

Pass `--allow-docs-only-skips "Lint, Gates, and Tests" --allow-docs-only-skips "Bootstrap Convergence"`
to allow just those two exact names. Repeat the option once per eligible check.
Commas are part of the name. An empty allowlist makes no skip eligible.
For each listed skip, the workflow's successful `Changes` job must echo
its `docs_only=true` output in the `Classify changed paths` step. Shipkit checks
the skipped job's head SHA, workflow run and attempt. It waits for that attempt to finish, then
reads the log records labeled with the job and classifier step. Unfinished or inconsistent
check-run, job and attempt snapshots stay pending. Shipkit retries these and
unavailable logs until the wait expires. Missing or conflicting classifier
output, other skips and neutral conclusions prevent READY. This flag takes precedence over
`--allow-skipped` and `allow_skipped_checks`. By default, only success passes.

Shipkit checks Herdr tabs and local agent processes immediately before removing a worktree.
An occupied worktree or an incomplete scan stops removal. When an agent lands its own
worktree, a separate Herdr terminal in the main checkout closes the calling tab, scans again, and completes removal.
Self-land also requires `betterleaks` on PATH to check the Herdr launch request before dispatch. Landing requires `shipkit-land-gh` on the caller and worker PATH. It accepts GitHub CLI arguments, authenticates each call for the current repository, and returns gh's output and exit status. A failed lookup leaves the caller and worktree in place.

Shipkit reports plain terminals using the worktree. Move their shell to another directory or close them before retrying. Before retiring agent tabs, Shipkit checks the registered worktree, Git locks, directory permissions and, for unforced Git removal, cleanliness and submodules.

`--force-live-tabs` saves the named tabs' resume IDs in the Shipkit state directory before interrupting and closing them.
For each tab, Shipkit runs `mise run -q roll:session <tab-id>` from the user's home directory to resolve its current session. If the resolver is unavailable or returns an invalid ID, Shipkit retains the tabs and worktree.
Removal still requires a successful scan with no remaining occupants. Wrappers can use `pr land --print-self-tab`
to identify a calling agent that needs a handoff.

## Build and Test

```sh
cmake --workflow --preset appleclang-release
cmake --workflow --preset gcc16-debug
cmake --workflow --preset clang23-debug
hk check --all
```
