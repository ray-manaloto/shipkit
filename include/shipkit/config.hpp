#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "shipkit/process.hpp"
#include "shipkit/types.hpp"

namespace shipkit {

struct ShipConfig {
  std::vector<std::string> required_checks;
  bool allow_skipped_checks = false;
  std::string author_email;
  std::string base_branch;
  std::string wait_timeout = "10m";
  int max_waits = 12;
  std::string ship_gates_hook;
  std::string land_post_hook;
  std::string worktree_post_hook;
  // [worktree] root: directory that holds every worktree as <root>/<repo>/<slug>.
  std::optional<std::string> worktree_root;
  // The names when allow_skipped_checks in .shipkit.toml is a list. Only these may be skipped or
  // neutral.
  std::vector<std::string> allowed_skips;
};

[[nodiscard]] auto load_repo_config(std::filesystem::path const &repo_root) -> Result<ShipConfig>;

[[nodiscard]] auto discover_mise_hook(ProcessRunner &runner, std::filesystem::path const &repo_root,
                                      std::vector<std::string_view> const &candidates)
  -> std::optional<std::string>;

[[nodiscard]] auto read_mise_local_plan_id(std::filesystem::path const &worktree_root)
  -> std::string;

[[nodiscard]] auto split_declared_checks(std::string_view raw) -> std::vector<std::string>;

} // namespace shipkit
