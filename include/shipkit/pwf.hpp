#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "shipkit/github.hpp"
#include "shipkit/process.hpp"
#include "shipkit/types.hpp"

namespace shipkit {

struct PwfInitResult {
  std::string plan_id;
  std::filesystem::path plan_dir;
  std::string doctor_output;
  std::string verified_at;
};

[[nodiscard]] auto
format_ns_timestamp(std::chrono::system_clock::time_point tp = std::chrono::system_clock::now())
  -> std::string;

[[nodiscard]] auto resolve_pwf_scripts_dir() -> Result<std::filesystem::path>;

[[nodiscard]] auto rewrite_task_plan_for_issue(std::filesystem::path const &task_plan_path,
                                               IssueInfo const &issue) -> Result<void>;

[[nodiscard]] auto init_worktree_plan(ProcessRunner &runner, std::filesystem::path const &wt_dir,
                                      std::string_view slug, std::optional<IssueInfo> const &issue)
  -> Result<PwfInitResult>;

[[nodiscard]] auto run_plan_doctor(ProcessRunner &runner, std::filesystem::path const &wt_dir,
                                   std::string_view plan_id) -> Result<std::string>;

[[nodiscard]] auto write_worktree_evidence(std::filesystem::path const &evidence_path,
                                           std::filesystem::path const &wt_dir,
                                           std::string_view branch, std::string_view plan_id,
                                           std::optional<IssueInfo> const &issue)
  -> Result<std::string>;

} // namespace shipkit
