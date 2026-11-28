#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "shipkit/types.hpp"

namespace shipkit {

struct ProcessSpec {
  std::vector<std::string> argv;
  std::optional<std::filesystem::path> cwd;
  std::string stdin_data;
  std::vector<std::string> unset_env;
  std::vector<std::pair<std::string, std::string>> set_env;
  std::optional<std::chrono::milliseconds> timeout;
  bool merge_stderr_to_stdout = false;
  bool stream_output = false;
};

struct ProcessResult {
  int exit_code = -1;
  std::string stdout_str;
  std::string stderr_str;
  bool timed_out = false;
};

class ProcessRunner {
public:
  virtual ~ProcessRunner() = default;

  [[nodiscard]] virtual auto run(ProcessSpec const &spec) -> ProcessResult = 0;
  [[nodiscard]] virtual auto find_in_path(std::string_view exe) const
    -> std::optional<std::filesystem::path> = 0;
};

class SystemProcessRunner final : public ProcessRunner {
public:
  [[nodiscard]] auto run(ProcessSpec const &spec) -> ProcessResult override;
  [[nodiscard]] auto find_in_path(std::string_view exe) const
    -> std::optional<std::filesystem::path> override;
};

[[nodiscard]] auto parse_duration_seconds(std::string_view spec) -> Result<std::chrono::seconds>;

} // namespace shipkit
