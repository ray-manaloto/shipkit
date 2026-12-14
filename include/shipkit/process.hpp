#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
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
  // With merge_stderr_to_stdout the child stderr arrives on stdout, so on_stderr_line never fires.
  bool merge_stderr_to_stdout = false;
  bool stream_output = false;
  // Called once per complete stderr line (a trailing partial line is flushed at EOF).
  // Returning false cancels the child cleanly (SIGTERM, then SIGKILL after 200ms) and
  // sets ProcessResult::cancelled; timed_out stays false.
  std::function<bool(std::string_view)> on_stderr_line;
};

struct ProcessResult {
  int exit_code = -1;
  std::string stdout_str;
  std::string stderr_str;
  bool timed_out = false;
  bool cancelled = false;
};

class ProcessRunner {
public:
  virtual ~ProcessRunner() = default;

  [[nodiscard]] virtual auto run(ProcessSpec const &spec) -> ProcessResult = 0;
  [[nodiscard]] virtual auto find_in_path(std::string_view exe) const
    -> std::optional<std::filesystem::path> = 0;
  // The clock and the pause of polling loops, virtual so a test can simulate time.
  // SHIPKIT_NO_SLEEP=1 skips the pause.
  [[nodiscard]] virtual auto now() const -> std::chrono::steady_clock::time_point;
  virtual void pause_until(std::chrono::steady_clock::time_point until);
};

class SystemProcessRunner final : public ProcessRunner {
  bool landing_;

public:
  explicit SystemProcessRunner(bool landing = false) : landing_(landing) {}
  [[nodiscard]] auto run(ProcessSpec const &spec) -> ProcessResult override;
  [[nodiscard]] auto find_in_path(std::string_view exe) const
    -> std::optional<std::filesystem::path> override;
};

// Install SIGINT/SIGTERM/SIGHUP handlers that kill every live child process group, then
// _exit(128 + signal). Call once from main(); the library never installs them itself.
void install_signal_forwarding();
// Send SIGTERM to every registered live child process group (exposed for tests).
void terminate_registered_children() noexcept;
[[nodiscard]] auto registered_child_count() noexcept -> std::size_t;

[[nodiscard]] auto parse_duration_seconds(std::string_view spec) -> Result<std::chrono::seconds>;

} // namespace shipkit
