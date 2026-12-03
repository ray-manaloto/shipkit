#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

#include "shipkit/github.hpp"
#include "shipkit/process.hpp"
#include "shipkit/types.hpp"

namespace shipkit {

struct PrShipOptions {
  std::optional<std::string> title;
  std::optional<std::filesystem::path> body_file;
  bool skip_local_gates = false;
  std::optional<std::string> wait_timeout;
  std::optional<int> max_waits;
  std::vector<std::string> required_checks;
  bool allow_skipped_checks = false;
  std::optional<std::string> author_email;
  std::optional<std::string> base_branch;
  std::optional<std::chrono::seconds> head_wait;
  std::filesystem::path cwd;
  bool stream_output = true;
  std::optional<std::vector<std::string>> docs_only_skip_checks;
};

struct PrShipReport {
  std::string repo;
  std::string branch;
  std::string base_branch;
  std::string head_sha;
  int pr_number = 0;
  std::string pr_url;
  std::string author_email;
  std::string required_source;
  std::string verdict;
  std::string ready_command;
  std::vector<BotComment> bot_comments;
  std::vector<std::string> failed_checks;
  std::vector<std::string> not_started_checks;
};

[[nodiscard]] auto run_pr_ship(ProcessRunner &runner, PrShipOptions const &opts, std::ostream &out,
                               std::ostream &err_out) -> Result<PrShipReport>;

} // namespace shipkit
