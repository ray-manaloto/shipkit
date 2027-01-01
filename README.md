# shipkit

Shared PR ship/land, `wt/*` worktree lifecycle, branch audit, and Herdr tab cleanup workflow as a C++26 library (`shipkit::shipkit`), CLI (`shipkit`), and Agent Skill (`skills/shipkit/SKILL.md`).

## Install

```sh
mise use -g "github:ray-manaloto/shipkit@0.3.0"
```

## Subcommands

- `shipkit pr ship` — run repo gates, push `wt/*`, open or inspect PR, wait via `gh event listen`, sweep bot comments, and print `READY` with the sanctioned merge command. Without an open PR it needs `--title` and `--body-file`, and refuses before the gates when one is missing.
- `shipkit pr land` — verify merged state and `post-task-learn` review, fast-forward base, run repo post-land hooks, save every plan folder in `.planning/`, remove worktree and branch, and tidy finished Herdr agent tabs.
- `shipkit pr merged` — say whether a pull request is merged at a commit, or why not (see [Is it merged?](#is-it-merged)). Only reads, never merges.
- `shipkit worktree new <slug>` — create the worktree (see [Worktree location](#worktree-location)) on `wt/<slug>`, initialize `planning-with-files` with a plan name that no saved plan has yet (it refuses when it cannot list the saved plans), optionally link `--issue`, and pin `mise.local.toml`.
- `shipkit worktree rm <slug>` — remove the worktree checked out on `wt/<slug>` (wherever git lists it), save every plan folder in `.planning/` and delete the branch.
- `shipkit worktree audit` — classify local branches/worktrees (`--prune-merged`, `--doctor`), list the stashes and show how old
  uncommitted changes are. In the JSON report, `stashes` holds `commit`, `subject` and `age_days` of each stash, and `dirty_age_days` of a
  worktree counts the days since its newest changed or untracked file was written. A submodule counts with its
  own changed and untracked files, another repository in the worktree with all its files. A missing `dirty_age_days` on a dirty worktree means unknown, for example because files were only
  deleted. If git cannot read the stashes, the audit fails. `--doctor` reads neither and leaves both out.
- `shipkit herdr tidy` — list or close finished Herdr agent tabs whose worktree is gone.

## Daily vcpkg updates

The [upgrade workflow](.github/workflows/mise-upgrade.yml) checks the registry baseline and UT
separately. The upgrade App opens one PR per group so CI starts without approval. Each run disables
auto-merge before mise can move the branch. It checks the new commit, App, paths and effective
rules on `main` before asking GitHub to squash that exact head when the required checks pass.
Agent PRs still stop at READY.

Enable squash and auto-merge, require the four checks in [.shipkit.toml](.shipkit.toml) from GitHub
Actions on `main`, and limit writes to `mise/upgrade-vcpkg-*` to the upgrade App. Give it no bypass
on `main`. Set `MISE_UPGRADE_APP_CLIENT_ID` as a repository variable. Limit the App's OIDC trust to
the workflow on `main`, environment `mise-upgrade`, for scheduled and manual runs. The job gives
mise a short-lived installation token. Keep providers on trusted main and only inspect or hash
downloads in this job. Build the proposed dependencies in unprivileged PR checks.

Other public callers can pin this workflow by commit and pass one `provider` per matrix job,
plus JSON arrays of allowed `pins` and required `checks`. Every upgrade caller must grant
`actions: read` to the calling job before updating its pin, even when retries are off.
GitHub checks the called job's permissions before it runs. Bind trust to the caller and pinned
workflow. A failed update stays open on the task board. The agent handling that PR should inspect
the failed checks and fix the cause on `main` so the next run can retry.

If your repository uses its own App, pass its exact slug as `app-slug` without the `[bot]`
suffix. The default is `ray-manaloto-mise-upgrade`. The guard checks the token's App against
this input before publication and again before arming auto-merge. An empty slug or a mismatch
stops the run. An existing upgrade PR must come from that App's bot in the same repository.

Two more inputs decide the merge:

- `auto_merge` (default `true`): with `false` the workflow opens or updates the PR, runs the same
  checks and requests no merge. It still disables an auto-merge request before mise moves the branch.
- `merge_method` (default `squash`): `squash`, `merge` or `rebase` for the auto-merge request. The
  repository must allow that method.

An empty or unknown value stops the run before publication. In a repository where a person merges:

```yaml
jobs:
  upgrade:
    permissions:
      id-token: write
      contents: read
      actions: read
      pull-requests: read
      checks: read
    uses: ray-manaloto/shipkit/.github/workflows/mise-upgrade.yml@<commit-on-main>
    with:
      provider: vcpkg-baseline
      pins: '["vcpkg.json"]'
      checks: '["ci"]'
      auto_merge: false
```

## Retrying unassigned hosted jobs

The [CI listener](.github/workflows/retry-ci.yml) runs on the default branch when CI completes.
It calls the [shared workflow](.github/workflows/retry-unassigned.yml) without checking out PR
code or downloading artifacts. Only the retry job has `actions: write`. It checks the current
attempt, the open PR or `main` tip and every unsuccessful job. It asks GitHub to rerun failed
jobs only for cancellations with zero steps, no assigned runner and GitHub's hosted runner
acquisition error. A test failure stops the retry, even if another job never got a runner.

Set `max_attempts` to a whole number from 1 to 48 (default 6). The first attempt counts,
so `max_attempts: 1` disables automatic restarts. Invalid values stop the listener before
it writes anything. For PRs and pushes, the limit counts all attempts of the workflow on
that commit across triggers. Each manual dispatch has its own limit because publications
can use the same commit with different inputs.

Before restarting, the listener checks the jobs again, then the latest applicable run,
its current attempt and the live PR or branch tip. A change stops the restart. Incomplete
job and run lists share three waits of 10, 30 and 60 seconds. The listener refuses lists
with more than 100 entries or any list still incomplete after those waits.

At the limit, a separate job opens one tracking issue per workflow and commit or per
manual dispatch. It links the issue on the PR when applicable. Changing the limit leaves
the original issue and comment in place. Reaching the limit again after closure reopens
the same issue.

To adopt this policy, copy the listener and pin its `uses` to
`ray-manaloto/shipkit/.github/workflows/retry-unassigned.yml@<commit-on-main>`. Match
`workflows` to the CI name and `workflow` to its filename (default `ci.yml`). Set
`allow_dispatch` for manual runs and `skipped` to a JSON list of intentional skips if needed.
A name in `skipped` allows a skip only. A failure still stops the retry.

List a job in `aggregates` only if all it does is judge the results of other jobs.
For example, use `aggregates: '["ci"]'` for an `if: always()` collector that fails when a
prerequisite was cancelled. Each exact display name must match one job. A collector failure
is allowed only alongside a verified unassigned job. Never list a build or test job.
GitHub reruns failed jobs and their dependents, so check that they can still use the
outputs of successful jobs from the previous attempt.
If CI cancels earlier runs by ref, [give reruns their own concurrency group](.github/workflows/ci.yml)
so a late retry cannot cancel the checks for a newer commit.

Omit `upgrade_groups` unless the upgrade workflow supports `recover_sha`. For those groups,
an unassigned required check can wait with auto-merge armed. GitHub still requires the restarted
check to pass. If CI passes with an unarmed App PR, the listener dispatches `mise-upgrade.yml`
on `main` with that exact head. The guard verifies the PR again without publishing or disarming
it. Recovery respects a maintainer disabling auto-merge. It checks the last auto-merge event
before dispatch and again before arming. To enable recovery, a reusable upgrade caller must
set `retry_unassigned` to `true` for the covered groups and forward `recover_sha`.
Pass the same `app-slug` to the retry listener and the upgrade workflow for these groups.
Other upgrade callers still stop on a cancellation.

Leave groups with `auto_merge: false` out of `upgrade_groups`. Their PRs always stay unarmed, so
each green CI run would dispatch a recovery that fails because it has nothing to arm. The listener
still restarts unassigned jobs on these PRs without that setting.

## Is it merged?

`gh pr merge` can exit 0 although the pull request only entered the merge queue. Ask afterwards:

```sh
shipkit pr merged --pr 9 --sha <full head commit> --wait 30m
```

The last line on standard output is always the result, also after SIGINT, SIGTERM or SIGHUP. Only a wrong command line, such as a missing
`--sha`, prints none. Progress goes to standard error. `--json` leaves out the word in front, but not the fields:

```text
SHIPKIT_RESULT {"pr":9,"repo":"o/r","sha":"...","result":"left-queue","merge_commit":"","run":"https://github.com/o/r/actions/runs/71","reason":"failed_checks; failed job: Lint","exit":1}
```

| Exit | `result` | Meaning |
|---|---|---|
| 0 | `merged` | GitHub confirms the merge of `--sha` into the base; `merge_commit` names the commit |
| 1 | `refused` | not merged like that: closed, another head or base, or open and not in the queue |
| 1 | `left-queue` | removed from the merge queue; `reason` starts with GitHub's own word, `run` is the failed run if there is one |
| 11 | `queued` | still in the queue, or waiting for auto-merge, when the wait ended or was stopped |
| 12 | `unknown` | GitHub could not be read or its answer is incomplete, or an option is wrong; nothing is claimed |

- The base is `--base`, then `base_branch` in `.shipkit.toml`, then the default branch.
- Without `--wait` it does not wait for the queue. Every answer except `merged` and `queued` is read a second time before it counts.
- The wait uses `gh event listen`. Leaving the queue sends no event, so the state is also read every two minutes. GitHub can be late, so a pull
  request that is not in the queue yet, or left it before the wait began, gets up to two minutes of the wait to appear there.
- A removal counts only while nothing newer follows it. After a push or a new auto-merge request it belongs to an earlier attempt.
- One failed read does not end the wait, two in a row do.
- After a signal the line holds the last confirmed state, and the exit code belongs to it. An answer that GitHub may still
  correct in the first two minutes is not confirmed. No line at all, for example because the program was
  killed or stopped while it was starting, means `unknown`.

## Worktree location

By default `shipkit worktree new <slug>` creates the sibling `<parent>/<repo>-<slug>`. Declare a
root and every worktree goes to `<root>/<repo>/<slug>` instead, with missing parent directories
created. The root comes from the first of these that is set:

1. `shipkit worktree new --root <dir>`

2. the environment variable `SHIPKIT_WORKTREE_ROOT`

3. `.shipkit.toml` in the repository root:

   ```toml
   [worktree]
   root = "~/dev/worktrees"
   ```

The root must be absolute (a leading `~/` expands to `$HOME`) and outside the repository. A relative
root, the repository or a path inside it, `/`, and an empty `--root` or config value are refused. An
empty `SHIPKIT_WORKTREE_ROOT` counts as unset and prints a warning. With no root set, `worktree new` says so on stderr and behaves as before:
the sibling path is used.

The directory under the root is the repository checkout's directory name (the same name the legacy sibling path uses), so a root equal to the repository's parent directory is refused (it would nest the worktree in the checkout), as is any path inside the main checkout or another registered worktree. Two checkouts that share a directory name share `<root>/<name>/`; a clashing slug fails with "worktree directory already exists" before `git worktree add` runs.

Setting a root does not strand older worktrees. `worktree rm <slug>` removes whatever worktree git lists
on `wt/<slug>`, and `worktree audit --prune-merged` still treats `wt/<slug>` worktrees at the sibling
path `<parent>/<repo>-<slug>` and at `<parent>/<repo>.worktrees/<slug>` as shipkit-managed. Branch
naming (`wt/<slug>`), `PLAN_ID` pinning and the post-create hook are unchanged.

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
output prevents READY. This flag switches off `--allow-skipped` and `allow_skipped_checks = true`.
A name that is also in the `allow_skipped_checks` list still needs this proof.

By default only success passes, and a skipped or neutral check prevents READY. `pr ship` lists such
checks apart from failed ones. Name the ones that your repository expects, exactly as GitHub shows them:

```toml
[ship]
allow_skipped_checks = ["Repowise review", "Retry publication checks"]
```

`true` allows every skipped or neutral check, also one that was skipped by mistake. Neither form excuses
a failed, cancelled or unfinished check. When several runs have the same name, the newest counts. If that
one is an allowed skip, the newest run that was neither skipped nor neutral counts instead, so a skip never
hides a failure, not even one from an attempt that was run again. With a list and no named checks, READY also
needs a check that succeeded, because a skipped one can finish before the others have started.
A listed name that no check has gives a warning. The other way is to name the checks that decide in
`required_checks`; then no other check counts. Required checks in a GitHub ruleset come before that list.
Both lists are read from the branch being shipped, so review a pull request that changes them with care.

Different workflows can have a check of the same name. Before READY, `pr ship` asks for each of these workflows:
its newest run has to pass by the same rules, and `pr ship` names the workflow that failed or that it waits for.
It also waits while GitHub does not say which workflow a run belongs to. A newer run of the same workflow replaces
an older one, for example a pull request run an older push run. Not promised: a check that is being run again and
that GitHub does not list yet can be missed, so READY can come too early then
([#138](https://github.com/ray-manaloto/shipkit/issues/138)).

Shipkit checks Herdr tabs and local agent processes immediately before removing a worktree.
An occupied worktree or an incomplete scan stops removal. When an agent lands its own
worktree, a separate Herdr terminal in the main checkout closes the calling tab, scans again, and completes removal.
Self-land requires Betterleaks 1.x or 2.x on PATH. Shipkit checks the scanner version
and scans the Herdr launch request with inline exemptions disabled. A failed version
check or scan stops the handoff.

Landing requires `shipkit-land-gh` on the caller and worker PATH. It accepts GitHub CLI arguments, authenticates each call for the current repository, and returns gh's output and exit status. A failed lookup leaves the caller and worktree in place.
Only a first stderr line beginning with `shipkit-land-gh:` is shown when the helper fails.

Landing processes inherit only an allowlist of environment variables, among them `MISE_DATA_DIR`,
`MISE_CONFIG_DIR`, `MISE_CACHE_DIR` and `MISE_STATE_DIR`. `shipkit pr land --print-helper-env` prints the
allowed names, one per line. With `SHIPKIT_LOG=debug`, each landing
process logs its redacted arguments and the names of the variables it receives to stderr, never their
values. A `NAME=value` argument is shown as `NAME=<hidden>` and a hook command as `sh -c <hidden>`.

When the main checkout is on another branch, landing fast-forwards the local base ref directly.
It leaves that checkout's files and index alone, skips `land:post` and saves the plans under
`<git-common-dir>/.planning/`. A base branch with unpushed commits or checked out in another worktree
blocks the update. On the base branch, tracked changes still block landing.

One landing at a time changes the main checkout. The lock for this is a fixed interface that other tools
may use: an exclusive `flock` on `<git-common-dir>/shipkit-land.lock`, created with mode 0600 and opened
without following links. The file stays after its holder exits, so its existence says nothing. `pr land`
waits up to 30 seconds for the lock, then refuses and names the file. It holds the lock until it exits,
also while `land:post` runs, which can take minutes. Other tools must therefore always wait with a limit.
When an agent lands its own worktree, the wait runs in the separate terminal: the caller sees the waiting
line only afterwards. The wait ends when the caller ends. Once the lock is held, the landing finishes without it.

Landing, `worktree audit --prune-merged` and `worktree rm` save every plan folder in `.planning/` before
they remove a worktree. `worktree rm --force` gives up changes in the tree, but not plans: it saves and
refuses in the same way. Saving never overwrites a plan: an identical folder is skipped, and one that
differs refuses. Any other entry directly in `.planning/` refuses too, except for `.active_plan`, which is
dropped, and unchanged files that Git tracks. A `.planning` that is itself a link always refuses. A refusal
names the entry and keeps the worktree. When a later step fails, the message names the plans that are
already saved.

`worktree rm` can delete commits that are not merged. So there, files directly in `.planning/` that Git tracks
refuse too, changed or not. Move them into a plan folder or out of the worktree, commit that and run it again.
Before `--force` deletes the branch, it prints the last commit and the commits that no other branch or remote
has, with those of a detached HEAD. With `--json` this goes to stderr, and in the report they are
`last_commit`, `lost_commit_count` and `lost_commits` (the newest ten).

`worktree rm` takes the worktree on `wt/<slug>`, or one with a detached HEAD at the path that `worktree new`
uses. Without `--force` it refuses when a detached HEAD has commits that no branch or remote has. With and
without `--force` it refuses, and keeps the branch, when it finds no such worktree, when the folder is missing,
when the main checkout or another worktree has the branch, or when Git cannot list the commits. When the
folder is missing, the message says how to go on: if it was moved, with `git worktree repair <new path>`.

Landing, `worktree audit --prune-merged` and `worktree rm` without `--force` refuse while a merge, rebase,
`git am`, cherry-pick, revert or bisect is in progress in the worktree, also when nothing would be lost, as after
a forgotten bisect. Only the operation knows the changes that `--autostash` put away, and the commit that it
began on with a detached HEAD. `git status` in the worktree says how to finish or abort most of them.
`git merge --abort` ends a merge, `git merge --quit` one with `--squash`, whose stash is in `git stash list` after
that, and `git bisect reset` a bisect. `worktree rm --force` prints the ids of that stash and that commit before
it removes the worktree. `git branch <new name> <id>` keeps one.

Shipkit reports plain terminals using the worktree. Move their shell to another directory or close them before retrying. Before retiring agent tabs or saving plans, Shipkit checks the registered worktree, Git locks, directory permissions and, for unforced Git removal, cleanliness and submodules.

`--force-live-tabs` saves the named tabs' resume IDs in the Shipkit state directory before interrupting and closing them.
For each tab, Shipkit runs `mise run -q roll:session <tab-id>` from the user's home directory to resolve its current session. If the resolver is unavailable or returns an invalid ID, Shipkit retains the tabs and worktree.
Removal still requires a successful scan with no remaining occupants. Wrappers can use `pr land --print-self-tab`
to identify a calling agent that needs a handoff.

## Build and Test

Shipkit uses the global [dotfiles-v2](https://github.com/ray-manaloto/dotfiles-v2)
mise tools. The [setup action](.github/actions/setup-tools/action.yml) pins the
configuration and lockfile revision for CI and releases. When updating tools,
advance that revision and check the hk preset in `hk.pkl` against the new hk
and Pkl versions. The C++ and CMake checks use `uv run --locked` to install
clang-format, cpplint and gersemi from `uv.lock` on first use.

```sh
cmake --workflow --preset appleclang-release
cmake --workflow --preset gcc16-debug
cmake --workflow --preset clang23-debug
hk check --all
```

Run `mise run cpp:analyze` on Linux or macOS with Clang 23, clang-tidy and jq on
`PATH`. It builds and tests `clang23-debug` for the host, then passes its
compilation database to the pinned hk-config clang-tidy step. The analysis
command fails on findings. The quick checks run independently of the build.

Use `cmake --workflow --preset clang23-rtsan` with the Clang 23 RealtimeSanitizer
runtime. It instruments Shipkit, runs the ordinary tests and checks valid and
invalid worktree slugs inside a nonblocking function. A separate process must
report a forbidden mutex lock. This check covers slug validation only. Git,
process execution and filesystem work stay outside that boundary.

On Linux, `mise run cpp:profile` uses Clang 23 and `llvm-xray` to measure a
read-only `worktree audit` of the current repository against HEAD. The
`clang23-profile` workflow builds and tests first. It instruments only
`src/lib/worktree.cpp`. Leaving the process launcher out keeps forked
children from flushing the parent's trace buffer before `exec`. Each run
writes a fresh trace and a `build/clang23-profile/xray.*/account.csv` report.
The task checks for a symbolized worktree audit function. Branch count and
Git subprocess time affect this workload. Keep raw traces local.

### Sanitizers and coverage

`cmake/presets/checks.json` has one workflow per compiler and check, for example
`cmake --workflow --preset linux-gcc16-asan`. The compilers are `linux-gcc16`,
`linux-clang23` and, on macOS, `appleclang`. The checks are `asan` (with UBSan
and, on Linux, the leak check), `tsan` and `coverage`. The dependencies are built with the
same sanitizer. A coverage workflow leaves the raw counters in its build folder.
A second run adds to them, so start with a new folder to measure again.
`COVERAGE_COMMAND` in the CMake cache names the matching gcov tool.

Two of the AppleClang workflows are for local use only. With `appleclang-tsan` the
tests take 50 minutes on a hosted runner. With `appleclang-asan` the
tests fail in some runs, cause unknown (#133).

### C++ check

The action `.github/actions/cpp-check` runs one sanitizer or coverage workflow
preset and refuses a pass that checked nothing. It protects against mistakes: a
wrong preset, a switched-off option, skipped tests, files that were not built. It
does not protect against somebody who hides code on purpose. That is visible in the
diff, and the result names the known ways. The check fails when

- cmake, ctest, ninja, node, gcovr or gcovr's Python don't come from the mise lock,
- the preset is missing, fails or runs no test,
- a source file of the repository was built without the sanitizer (`asan` needs
  both address and undefined), or no passed test starts an instrumented program
  itself, a script around it does not count,
- a sanitizer reported a fault although the tests passed, for example in a child
  process whose exit code the test ignores,
- a sanitizer gets an option that could hide a finding, such as `report_bugs=0`.
  Known harmless options pass, and those that make it less strict are named in the result,
- a line is uncovered, or a source file was not built with coverage or has no
  measured line. A template line counts once, whatever number of types use it.

The output `refusal` holds the reason, `result` the folder with the result of a pass.
The result names what it could not check:

- tests that were skipped, that a filter of the preset leaves out, or that start no
  program of the build,
- sanitizer checks that a preset or an ignore list leaves out, options that make a
  sanitizer less strict, suppressions, and a leak check that is off,
- files with `no_sanitize` or with sanitizer options of their own,
- headers and module interfaces without a measured line, files with `#line`, `nodebug`
  or `no_profile_instrument_function`, `-fdebug-prefix-map`, and files whose lines
  already ran while building, which counts as covered.

What a preset needs:

- the generator `Ninja`, one test step whose output is not hidden by `quiet` or
  `debug`, and for coverage no unity build,
- test programs inside its build folder, and no test that prints a line like
  `file:3: runtime error:`, which is how UBSan reports,
- for coverage, the gcov tool in the cache variable `COVERAGE_COMMAND`, a new build
  folder, an empty `CMAKE_CXX_COMPILER_LAUNCHER` and every folder of the input
  `sources` (default `src include`),
- `$penv{ASAN_OPTIONS}` in its own `ASAN_OPTIONS`, with no `log_path` after it, and
  the same for `UBSAN_OPTIONS` and `TSAN_OPTIONS`.

Markers in the source, a `gcovr.cfg`, `-ffile-prefix-map`, `-fprofile-prefix-map`,
`-fcoverage-prefix-map` and `no_profile_instrument_function` in the checked folders
cannot hide a line. Gaps that remain:

- Coverage measures only code that the compiler emits. An inline function or template
  in a header that nobody uses has no line in the report.
- Coverage counts lines. Several functions on one line, for example from one macro,
  or a lambda in the line that passes it on, count as covered when one of them ran.
- A macro from outside the repository can still hide a function from the coverage.
- The check misses a report from a child process when the test drops its output and
  its exit code, and either gives it an empty environment or uses GCC's UBSan together
  with ASan, which writes only to stderr.

The workflow `check-faults.yml` plants such faults daily and whenever the check,
the presets or the pinned tools change. To run it here:
`CXX=g++-16 GCOV=gcov-16 node tests/check-faults/faults.mjs`.

### Build metrics

With CMake 4.5 or newer, run `cmake --workflow --preset gcc16-metrics` or
`cmake --workflow --preset clang23-metrics`. Each workflow inherits the matching
debug configuration and uses its own build tree. The build asks sccache to
recompile scheduled work so a cache hit cannot hide a compiler trace.
Clang also records per-file timings with `-ftime-trace`.

This query lists the ten longest GCC compile steps with duration in milliseconds,
source and peak resident memory in KiB when available. Memory can refer to a
compiler launcher. CMake can record separate scans and compiles for one source.

```sh
jq -r 'map(select(.cat == "compile")) | sort_by(-.dur) | .[:10][] |
  [.dur / 1000, .args.source, .args.processMetrics.maxRSS] | @tsv' build/gcc16-metrics/.cmake/instrumentation/v1/data/trace/*.json
```

Compare runs with the same input, cache state and parallelism. An unchanged
build has no compiles to rank. Save the trace before rerunning and keep raw
files local because commands can contain private paths.
