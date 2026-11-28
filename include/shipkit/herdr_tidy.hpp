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
};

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
