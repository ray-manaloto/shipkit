#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "shipkit/git.hpp"
#include "shipkit/process.hpp"
#include "shipkit/types.hpp"

namespace shipkit {

// What the CI wait listens for.
inline constexpr std::string_view kPrEventTypes =
  "com.github.pull_request.check_suite.status.changed.v1,"
  "com.github.pull_request.head.changed.v1,"
  "com.github.pull_request.state.changed.v1";

// Every PR event the service accepts where it refuses the check event (HTTP 422). The CI wait
// and the post-push head wait always ask for the same list, so gh reuses one subscription per PR.
inline constexpr std::string_view kPrNoCheckEventTypes =
  "com.github.pull_request.review.submitted.v1,"
  "com.github.pull_request.head.changed.v1,"
  "com.github.pull_request.state.changed.v1,"
  "com.github.pull_request.merge_conflict.v1";

// The least time between two CI re-reads: a listener that returns at once must not spend the
// API rate limit, which every agent on the token shares.
inline constexpr std::chrono::seconds kMinRereadInterval{10};

// The longest one wait lasts when no event can report that CI finished.
inline constexpr std::chrono::seconds kRefusedCheckWait{60};

struct RepoInfo {
  std::string name_with_owner;
  std::string default_branch;
  bool allow_auto_merge = false;
};

struct RequiredChecks {
  enum class Source {
    rulesets,
    repo_declared,
    head_check_runs,
  };

  Source source = Source::rulesets;
  std::vector<std::string> checks;
};

enum class DocsOnlyVerdict { pending, failed, passed };

struct CheckRun {
  std::string name;
  std::string status;
  std::string conclusion;
  std::int64_t id = 0;
  bool github_actions = false;
  std::string url = {};
  std::int64_t suite = 0;
};

/// A run of a GitHub Actions workflow.
struct WorkflowRun {
  std::int64_t workflow = 0;
  std::string path;
  bool finished = false; // Its newest attempt.
};

struct PrInfo {
  int number = 0;
  std::string state;
  std::string url;
  std::string head_ref_name;
  std::string base_ref_name;
  std::string head_ref_oid;
  std::string merge_commit_oid;
  std::string first_commit_at;
  bool auto_merge_enabled = false;
};

struct BotComment {
  std::string login;
  std::string commit_id;
  std::string path;
  int line = 0;
  std::string html_url;
  bool issue_comment = false;
};

struct IssueInfo {
  int number = 0;
  std::string title;
  std::string url;
};

class GitHubClient {
public:
  GitHubClient(ProcessRunner &runner, std::filesystem::path cwd, std::string executable = "gh");

  [[nodiscard]] auto gh_retry(std::vector<std::string> args) const -> Result<std::string>;
  [[nodiscard]] auto gh_once(std::vector<std::string> args) const -> Result<std::string>;

  [[nodiscard]] auto detect_repo() const -> Result<RepoInfo>;
  // Noreply author email from `gh api user`. A GitHub App installation token can never read
  // GET /user; on that 403 the email falls back to `git config user.email` when it is a GitHub
  // noreply address, and otherwise the call refuses and names the explicit overrides.
  [[nodiscard]] auto detect_noreply_email(GitClient const &git) const -> Result<std::string>;
  [[nodiscard]] auto find_open_pr(std::string_view repo, std::string_view branch) const
    -> Result<std::optional<int>>;
  [[nodiscard]] auto find_merged_pr(std::string_view repo, std::string_view branch) const
    -> Result<std::optional<int>>;
  [[nodiscard]] auto create_pr(std::string_view repo, std::string_view base,
                               std::string_view branch, std::string_view title,
                               std::filesystem::path const &body_file) const -> Result<int>;
  [[nodiscard]] auto view_pr(std::string_view repo, int pr_number) const -> Result<PrInfo>;
  // Single bounded `gh pr view` without gh_retry (safe to call from an event callback).
  [[nodiscard]] auto view_pr_once(std::string_view repo, int pr_number) const -> Result<PrInfo>;
  // Wait until the PR head equals `expected_head` after a push. `stale_head` is the head the
  // PR reported before waiting; any other head, a non-OPEN state or auto-merge fails fast.
  [[nodiscard]] auto wait_for_pr_head(std::string_view repo, int pr_number, std::string_view pr_url,
                                      std::string_view expected_head, std::string_view stale_head,
                                      std::chrono::seconds budget, std::ostream &log) const
    -> Result<PrInfo>;
  [[nodiscard]] auto view_issue(int issue_number) const -> Result<IssueInfo>;

  [[nodiscard]] auto read_required_checks(std::string_view repo, std::string_view base_branch,
                                          std::vector<std::string> const &declared_checks) const
    -> Result<RequiredChecks>;

  [[nodiscard]] auto find_disabled_workflow_blockers(std::string_view repo, GitClient const &git,
                                                     std::string_view head_sha,
                                                     std::vector<std::string> const &required) const
    -> Result<std::vector<std::string>>;

  /// The check runs of a commit, the newest first. GitHub leaves out the attempts that a rerun
  /// replaced, unless `with_replaced` is set.
  [[nodiscard]] auto fetch_check_runs(std::string_view repo, std::string_view head_sha,
                                      bool with_replaced = false) const
    -> Result<std::vector<CheckRun>>;

  /// The workflow run of each check suite of a commit. One that cannot be read is missing.
  [[nodiscard]] auto fetch_workflow_runs(std::string_view repo, std::string_view head_sha) const
    -> std::map<std::int64_t, WorkflowRun>;

  [[nodiscard]] auto docs_only_verdict(std::string_view repo, std::string_view head_sha,
                                       CheckRun const &check) const -> DocsOnlyVerdict;

  // Waits for a PR event and returns gh's exit code. Once the check event is refused, listens
  // without it for at most kRefusedCheckWait, so the caller re-reads the checks each time.
  [[nodiscard]] auto listen_pr_events(std::string_view pr_url, std::string_view timeout,
                                      std::ostream *log = nullptr) const -> int;
  // Records a refused check event from gh's result, saying so (with gh's stderr) once.
  auto note_check_refusal(ProcessResult const &res, std::ostream *log) const -> bool;
  [[nodiscard]] auto check_events_refused() const noexcept -> bool { return check_events_refused_; }

  [[nodiscard]] auto fetch_bot_comments(std::string_view repo, int pr_number) const
    -> Result<std::vector<BotComment>>;

private:
  ProcessRunner &runner_;
  std::filesystem::path cwd_;
  std::string executable_;
  mutable bool check_events_refused_ = false;
};

[[nodiscard]] auto extract_workflow_job_names(std::string_view yaml_text)
  -> std::vector<std::string>;
[[nodiscard]] auto source_label(RequiredChecks::Source src) noexcept -> std::string_view;

} // namespace shipkit
