#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "shipkit/process.hpp"
#include "shipkit/types.hpp"

namespace shipkit {

struct WorktreeEntry {
  std::filesystem::path path;
  std::string head;
  std::optional<std::string> branch;
  bool locked = false;
  bool prunable = false;
  bool bare = false;
};

struct BranchRef {
  std::string name;
  std::string tip;
  std::string upstream;
  std::string track;
  std::int64_t committer_unix = 0;
};

class GitClient {
public:
  GitClient(ProcessRunner &runner, std::filesystem::path repo_path,
            std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt);

  void set_deadline(std::optional<std::chrono::steady_clock::time_point> deadline) noexcept;
  [[nodiscard]] auto deadline() const noexcept
    -> std::optional<std::chrono::steady_clock::time_point> const & {
    return deadline_;
  }

  [[nodiscard]] auto
  run_raw(std::vector<std::string> args, std::string stdin_data = {},
          std::optional<std::filesystem::path> override_cwd = std::nullopt,
          std::vector<std::pair<std::string, std::string>> const &extra_env = {}) const
    -> ProcessResult;

  [[nodiscard]] auto git(std::vector<std::string> args, std::string stdin_data = {},
                         std::optional<std::filesystem::path> override_cwd = std::nullopt) const
    -> Result<std::string>;

  [[nodiscard]] auto ok(std::vector<std::string> args,
                        std::optional<std::filesystem::path> override_cwd = std::nullopt) const
    -> bool;
  [[nodiscard]] auto
  ok_checked(std::vector<std::string> args,
             std::optional<std::filesystem::path> override_cwd = std::nullopt) const
    -> Result<bool>;

  [[nodiscard]] auto toplevel() const -> Result<std::filesystem::path>;
  [[nodiscard]] auto common_dir() const -> Result<std::filesystem::path>;
  [[nodiscard]] auto main_root() const -> Result<std::filesystem::path>;
  [[nodiscard]] auto current_branch() const -> Result<std::string>;
  [[nodiscard]] auto head_sha() const -> Result<std::string>;
  [[nodiscard]] auto status_porcelain(bool include_untracked) const -> Result<std::string>;
  [[nodiscard]] auto list_worktrees() const -> Result<std::vector<WorktreeEntry>>;
  [[nodiscard]] auto remotes() const -> Result<std::vector<std::string>>;
  [[nodiscard]] auto show_ref_exists(std::string_view ref) const -> bool;
  [[nodiscard]] auto show_ref_exists_checked(std::string_view ref) const -> Result<bool>;
  [[nodiscard]] auto rev_parse(std::string_view rev) const -> Result<std::string>;
  [[nodiscard]] auto is_ancestor(std::string_view ancestor, std::string_view descendant) const
    -> bool;
  [[nodiscard]] auto is_ancestor_checked(std::string_view ancestor,
                                         std::string_view descendant) const -> Result<bool>;
  [[nodiscard]] auto merge_base(std::string_view a, std::string_view b) const
    -> std::optional<std::string>;
  [[nodiscard]] auto merge_base_checked(std::string_view a, std::string_view b) const
    -> Result<std::optional<std::string>>;
  [[nodiscard]] auto merge_base_octopus(std::vector<std::string> const &refs) const
    -> std::optional<std::string>;
  [[nodiscard]] auto merge_base_octopus_checked(std::vector<std::string> const &refs) const
    -> Result<std::optional<std::string>>;
  [[nodiscard]] auto rev_list_first_parent(std::string_view ref) const
    -> Result<std::vector<std::string>>;
  [[nodiscard]] auto rev_list_count(std::vector<std::string> args) const -> Result<std::int64_t>;
  [[nodiscard]] auto patch_ids(std::string_view diff_bytes) const
    -> Result<std::vector<std::pair<std::string, std::string>>>;
  [[nodiscard]] auto for_each_branch() const -> Result<std::vector<BranchRef>>;
  [[nodiscard]] auto show_commit_unix(std::string_view rev) const -> Result<std::int64_t>;
  [[nodiscard]] auto show_file_at_commit(std::string_view rev, std::string_view path) const
    -> std::optional<std::string>;
  [[nodiscard]] auto show_file_at_commit_checked(std::string_view rev, std::string_view path) const
    -> Result<std::optional<std::string>>;
  // Value of `git ls-remote <remote> <ref>` for the exact ref, or nullopt when absent.
  [[nodiscard]] auto ls_remote_ref(std::string_view remote, std::string_view ref) const
    -> Result<std::optional<std::string>>;
  [[nodiscard]] auto worktree_prune() const -> Result<void>;
  [[nodiscard]] auto log_oneline(std::string_view range) const -> Result<std::string>;
  [[nodiscard]] auto pull_ff_only(std::string_view remote, std::string_view branch) const
    -> Result<void>;
  [[nodiscard]] auto fetch_ff_only(std::string_view remote, std::string_view branch) const
    -> Result<void>;
  [[nodiscard]] auto push_head(std::string_view remote, std::string_view branch) const
    -> Result<void>;
  [[nodiscard]] auto
  worktree_add(std::filesystem::path const &wt_dir, std::string_view branch,
               std::optional<std::string_view> new_branch_base = std::nullopt) const
    -> Result<void>;
  // With `plan_archive`, every plan of the worktree is saved there first, once all checks of the
  // removal have passed, and compared again directly before Git removes the worktree. Returns the
  // saved plan folders. A file directly in `.planning` that Git tracks may go when it is unchanged,
  // unless `refuse_tracked` says that the commits of the worktree may go too. `last` runs directly
  // before Git removes the worktree.
  [[nodiscard]] auto
  worktree_remove(std::filesystem::path const &wt_dir, bool force,
                  std::ostream *land_output = nullptr, bool force_live_tabs = false,
                  std::function<Result<void>()> const &verify = {},
                  std::optional<std::filesystem::path> const &plan_archive = std::nullopt,
                  bool refuse_tracked = false, std::function<Result<void>()> const &last = {}) const
    -> Result<std::vector<std::filesystem::path>>;
  [[nodiscard]] auto branch_delete(std::string_view branch, bool force) const -> Result<void>;
  [[nodiscard]] auto update_ref_delete(std::string_view ref, std::string_view old_val) const
    -> Result<void>;
  void config_remove_section(std::string_view section) const;

  [[nodiscard]] auto repo_path() const noexcept -> std::filesystem::path const & {
    return repo_path_;
  }

private:
  ProcessRunner &runner_;
  std::filesystem::path repo_path_;
  std::optional<std::chrono::steady_clock::time_point> deadline_;
};

// Refuse when a worktree other than `target` has `branch`, or a rebase or bisect uses it. `target`
// has to be on `branch` at `head`. Only reads, so it can run directly before `update_ref_delete`.
[[nodiscard]] auto check_land_worktrees(GitClient const &git, std::filesystem::path const &common,
                                        std::string const &branch, std::string const &head,
                                        std::optional<std::filesystem::path> const &target)
  -> Result<void>;

} // namespace shipkit
