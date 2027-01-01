#pragma once

#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>

#include "shipkit/process.hpp"

namespace shipkit {

struct PrMergedOptions {
  int pr_number = 0;
  std::string head_sha;
  std::optional<std::string> base_branch;
  std::string wait = "0s";
  std::filesystem::path cwd = ".";
};

// The fields of the result line, in this order.
struct PrMergedReport {
  int pr = 0;
  std::string repo;
  std::string sha;
  std::string result = "unknown"; // merged, refused, left-queue, queued or unknown
  std::string merge_commit;
  std::string run; // The failed run of the merge queue.
  std::string reason;
  int exit = static_cast<int>(ExitCode::unknown);
};

// Whether a pull request is merged at `head_sha`. Only reads, never merges. `confirmed` gets the
// report that holds from then on: first "unknown", at the end the one that is returned.
[[nodiscard]] auto run_pr_merged(ProcessRunner &runner, PrMergedOptions const &opts,
                                 std::ostream &log,
                                 std::function<void(PrMergedReport const &)> const &confirmed)
  -> PrMergedReport;

// The report as one line of JSON.
[[nodiscard]] auto to_json_line(PrMergedReport const &report) -> std::string;

} // namespace shipkit
