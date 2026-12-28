# AGENTS.md — shipkit

`shipkit` provides a shared PR ship/land, `wt/*` worktree, and Herdr tab cleanup workflow as a C++26 static library (`shipkit::shipkit`), CLI (`shipkit`), and Agent Skill (`skills/shipkit/SKILL.md`).

## Conventions

- Language: C++26 (`cmake_minimum_required(VERSION 3.31)`, `CMakePresets.json` v10, vcpkg manifest mode).
- Dependencies: `cli11`, `glaze`, and `ut` (overlay port under `ports/ut/`).
- Code style: formatted with `clang-format` (`.clang-format`) and `gersemi` (`.gersemirc`); linted with `cpplint` (`.cpplint`) and `hk check --all`.
- Build & Test:
  - `cmake --workflow --preset gcc16-debug`
  - `cmake --workflow --preset clang23-debug`
  - `cmake --workflow --preset appleclang-release`
  - `hk check --all`
- Pushes are checked for new one-off scripts and copied code (hk step `script-reuse`). Use an existing tool or shared code instead; with a good reason, add `Reuse-Justification: <reason>` to the last paragraph of a commit message. Nobody has to approve it. To check before a push: `hk run pre-push --step script-reuse </dev/null`.
- Repository auto-merge stays disabled (`allow_auto_merge = false`) for this repo. (`pr ship` warns
  and proceeds when a target repo has `allow_auto_merge` enabled, but still refuses an actual
  auto-merge request on the PR.)
- Keep `skills/shipkit/SKILL.md` compatible with `ray-manaloto/skills` (`scripts/skills.py check`): only `name`, `description`, `license`, `metadata` frontmatter keys, no `LICENSE` inside `skills/shipkit/` (mirrors root `LICENSE`), and no shell-injection markdown syntax.
