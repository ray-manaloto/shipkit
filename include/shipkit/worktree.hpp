#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

#include "shipkit/process.hpp"
#include "shipkit/types.hpp"

namespace shipkit {

struct WorktreeNewOptions {
  std::string slug;
  std::string base = "HEAD";
  std::optional<int> issue;
  std::filesystem::path cwd;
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
  bool locked = false;
  bool prunable = false;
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
};

[[nodiscard]] auto run_worktree_new(ProcessRunner &runner, WorktreeNewOptions const &opts,
                                    std::ostream &out, std::ostream &err_out)
  -> Result<WorktreeNewReport>;

[[nodiscard]] auto run_worktree_rm(ProcessRunner &runner, WorktreeRmOptions const &opts)
  -> Result<WorktreeRmReport>;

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
