#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "shipkit/process.hpp"
#include "shipkit/types.hpp"

namespace shipkit {

struct HerdrTerminal {
  std::string address;
  std::string agent;
  std::string status;
  std::string cwd;
  std::string where;
  std::string state{};
};

struct OccupiedTab {
  std::string address;
  std::string label;
  int pid = 0;
  int terminal_pid = 0;
};

struct LiveAgents {
  std::vector<OccupiedTab> occupied;
  std::string self_tab;
  std::size_t native_occupants = 0;
  int self_pid = 0;
  int terminal_pid = 0;
  std::vector<std::string> problems;
};

[[nodiscard]] auto is_managed_agent(std::string_view agent) -> bool;
[[nodiscard]] auto process_cwd(int pid) -> Result<std::filesystem::path>;
void scan_agent_processes(ProcessRunner &runner, std::filesystem::path const &root, bool allow_self,
                          LiveAgents &scan);
[[nodiscard]] auto scan_live_agents(ProcessRunner &runner, std::filesystem::path const &root,
                                    bool allow_self) -> LiveAgents;

[[nodiscard]] auto guard_worktree_removal(ProcessRunner &runner, std::filesystem::path const &root,
                                          std::ostream *land_output, bool force_live_tabs = false,
                                          std::function<Result<void>()> const &preflight = {})
  -> Result<void>;

// Variables the self-land handoff passes to the independent Herdr landing terminal with `env`.
[[nodiscard]] auto land_handoff_env_names() -> std::vector<std::string_view> const &;
[[nodiscard]] auto supervise_land(ProcessRunner &runner, std::filesystem::path const &root,
                                  std::vector<std::string> const &command)
  -> Result<std::optional<int>>;

struct HerdrTidyCandidate {
  HerdrTerminal terminal;
  std::string reason;
};

struct HerdrTidyOptions {
  bool apply = false;
  std::optional<std::filesystem::path> cwd;
  std::vector<std::string> keep;
  std::string me_id;
};

struct HerdrTidyReport {
  std::vector<HerdrTidyCandidate> planned;
  std::vector<std::string> closed;
  std::vector<std::string> failed;
};

[[nodiscard]] auto tab_name_from_where(std::string_view where) -> std::string;

[[nodiscard]] auto
plan_herdr_tidy(std::vector<HerdrTerminal> const &terms,
                std::optional<std::filesystem::path> const &cwd,
                std::vector<std::string> const &keep, std::string_view me_id,
                std::function<bool(std::filesystem::path const &)> const &exists_fn = nullptr)
  -> std::vector<HerdrTidyCandidate>;

[[nodiscard]] auto run_herdr_tidy(ProcessRunner &runner, HerdrTidyOptions const &opts,
                                  std::ostream &out, std::ostream &err_out)
  -> Result<HerdrTidyReport>;

} // namespace shipkit
