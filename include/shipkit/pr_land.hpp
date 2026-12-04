#pragma once

#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

#include "shipkit/process.hpp"
#include "shipkit/types.hpp"

namespace shipkit {

struct PrLandOptions {
  std::optional<int> pr_number;
  bool skip_learn_check = false;
  bool force_live_tabs = false;
  std::optional<std::string> base_branch;
  bool no_herdr_tidy = false;
  bool no_audit_warn = false;
  std::filesystem::path cwd;
  bool stream_output = true;
};

struct PrLandReport {
  std::string repo;
  int pr_number = 0;
  std::string slug;
  std::string branch;
  std::string base_branch;
  std::string merge_commit;
  std::filesystem::path main_root;
  std::string plan_id;
  std::optional<std::filesystem::path> kept_plan_dir;
  std::vector<std::string> warnings;
};

[[nodiscard]] auto run_pr_land(ProcessRunner &runner, PrLandOptions const &opts, std::ostream &out,
                               std::ostream &err_out) -> Result<PrLandReport>;

} // namespace shipkit
