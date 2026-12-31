#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "shipkit/process.hpp"
#include "shipkit/types.hpp"

namespace shipkit {

struct WorktreeNewOptions {
  std::string slug;
  std::string base = "HEAD";
  std::optional<int> issue;
  std::filesystem::path cwd;
  // `--root`: highest-precedence worktree root (see resolve_worktree_root).
  std::optional<std::string> root;
};

struct WorktreeNewReport {
  std::filesystem::path worktree_dir;
  std::string branch;
  std::string plan_id;
  std::optional<int> issue;
  std::string verified_at;
};

struct WorktreeRmOptions {
  std::string slug;
  bool force = false;
  bool force_live_tabs = false;
  std::filesystem::path cwd;
};

struct WorktreeRmReport {
  std::filesystem::path worktree_dir;
  std::string branch;
  // Where the main checkout holds the plans of the worktree now.
  std::vector<std::filesystem::path> saved_plans;
  // With `force`: the last commit of the branch, and how many of its commits no other branch or
  // remote has, with the newest ten of them.
  std::string last_commit;
  std::int64_t lost_commit_count = 0;
  std::vector<std::string> lost_commits;
  bool removed_worktree = false;
  bool deleted_branch = false;
};

struct WorktreeAuditEntry {
  std::optional<std::string> branch;
  std::optional<std::filesystem::path> worktree;
  std::string head;
  std::string status;
  std::string detail;
  std::string merged_into;
  int local_only = 0;
  double age_days = 0.0;
  std::optional<bool> dirty;
  // Days since the newest changed or untracked file was written. Unset without changes, and when
  // it is unknown, for example because files were only deleted.
  std::optional<double> dirty_age_days;
  bool locked = false;
  bool prunable = false;
};

struct WorktreeStash {
  std::string commit;
  std::string subject;
  double age_days = 0.0;
};

struct WorktreePruneReport {
  std::vector<std::string> done;
  std::vector<std::string> kept;
  std::vector<std::string> failed;
};

struct WorktreeAuditOptions {
  std::filesystem::path repo;
  std::optional<std::string> base;
  bool prune_merged = false;
  bool doctor = false;
  double stale_days = 3.0;
  double budget_s = 45.0;
};

struct WorktreeAuditReport {
  std::filesystem::path main_root;
  std::vector<WorktreeAuditEntry> entries;
  std::optional<WorktreePruneReport> prune;
  std::vector<std::string> doctor_warnings;
  std::string doctor_summary;
  // The stashes of the repository, newest first. Unset when they were not read (`--doctor`), so
  // that an empty list always means that there are none.
  std::optional<std::vector<WorktreeStash>> stashes;
};

inline constexpr std::string_view kWorktreeRootEnv = "SHIPKIT_WORKTREE_ROOT";

// The layers a worktree root can come from. `resolve_worktree_root` applies them in this
// precedence order: flag, env, config. An unset layer is std::nullopt.
struct WorktreeRootInput {
  std::optional<std::string> flag = std::nullopt; // `worktree new --root <dir>`
  std::optional<std::string> env =
    std::nullopt; // $SHIPKIT_WORKTREE_ROOT; an empty or blank value means unset (warns)
  std::optional<std::string> config = std::nullopt; // `.shipkit.toml` `[worktree] root`
  std::optional<std::string> home = std::nullopt; // $HOME, for a leading `~/`
};

struct WorktreeRoot {
  // Absolute, normalized root, or std::nullopt when no layer set one (sibling layout).
  std::optional<std::filesystem::path> root;
  std::string source; // "--root", "SHIPKIT_WORKTREE_ROOT", ".shipkit.toml [worktree] root" or ""
  std::vector<std::string> warnings;
};

// Pick and validate the worktree root. Rejects (check_failed) an empty flag or config value, a
// relative path after `~/` expansion, the filesystem root, and the repository or anything inside
// it. An empty env value is treated as unset and warns.
[[nodiscard]] auto resolve_worktree_root(WorktreeRootInput const &input,
                                         std::filesystem::path const &main_root)
  -> Result<WorktreeRoot>;

// Resolve the root for `main_root` from the real environment ($SHIPKIT_WORKTREE_ROOT, $HOME) and
// `<main_root>/.shipkit.toml`; `flag` is the `--root` value if given.
[[nodiscard]] auto current_worktree_root(std::filesystem::path const &main_root,
                                         std::optional<std::string> const &flag = std::nullopt)
  -> Result<WorktreeRoot>;

// The one place a worktree's path is computed. Root set: `<root>/<repo-dir-name>/<slug>`;
// unset: the sibling `<parent>/<repo-dir-name>-<slug>`.
[[nodiscard]] auto worktree_dir_for(std::filesystem::path const &main_root, std::string_view slug,
                                    std::optional<std::filesystem::path> const &root)
  -> std::filesystem::path;

// Every path a shipkit-managed `wt/<slug>` worktree may sit at, `worktree_dir_for` first. With a
// root set this also lists the legacy sibling `<parent>/<repo>-<slug>` and
// `<parent>/<repo>.worktrees/<slug>`; with no root only the sibling.
[[nodiscard]] auto worktree_known_paths(std::filesystem::path const &main_root,
                                        std::string_view slug,
                                        std::optional<std::filesystem::path> const &root)
  -> std::vector<std::filesystem::path>;

// An error message when `wt_dir` equals or sits inside any of `registered` (the main checkout and
// every other registered worktree), else std::nullopt.
[[nodiscard]] auto worktree_nesting_conflict(std::filesystem::path const &wt_dir,
                                             std::vector<std::filesystem::path> const &registered)
  -> std::optional<std::string>;

[[nodiscard]] auto run_worktree_new(ProcessRunner &runner, WorktreeNewOptions const &opts,
                                    std::ostream &out, std::ostream &err_out)
  -> Result<WorktreeNewReport>;

[[nodiscard]] auto run_worktree_rm(ProcessRunner &runner, WorktreeRmOptions const &opts,
                                   std::ostream &out) -> Result<WorktreeRmReport>;

[[nodiscard]] auto
audit_worktrees(ProcessRunner &runner, std::filesystem::path const &repo,
                std::optional<std::string> const &base = std::nullopt, bool check_dirty = true,
                std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt)
  -> Result<std::vector<WorktreeAuditEntry>>;

[[nodiscard]] auto prune_merged_worktrees(ProcessRunner &runner, std::filesystem::path const &repo,
                                          std::vector<WorktreeAuditEntry> const &entries,
                                          std::filesystem::path const &caller_cwd)
  -> Result<WorktreePruneReport>;

[[nodiscard]] auto run_worktree_audit_doctor(ProcessRunner &runner,
                                             std::filesystem::path const &repo, double stale_days,
                                             double budget_s, std::ostream &out) -> int;

[[nodiscard]] auto run_worktree_audit(ProcessRunner &runner, WorktreeAuditOptions const &opts,
                                      std::ostream &out, std::ostream &err_out)
  -> Result<WorktreeAuditReport>;

} // namespace shipkit
