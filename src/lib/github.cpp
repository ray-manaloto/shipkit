#include "shipkit/github.hpp"

#include <cctype>
#include <charconv>
#include <chrono>
#include <glaze/glaze.hpp>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "shipkit/util.hpp"

namespace shipkit {
namespace detail {

struct GhRepoViewJson {
  std::string nameWithOwner;
  struct DefaultBranch {
    std::string name;
  };
  std::optional<DefaultBranch> defaultBranchRef;
  std::optional<bool> autoMergeAllowed;
};

struct GhUserJson {
  std::optional<std::int64_t> id;
  std::optional<std::string> login;
};

struct GhPrListEntry {
  int number = 0;
};

struct GhPrViewJson {
  std::string state;
  std::optional<std::string> url;
  std::string headRefName;
  std::string baseRefName;
  std::string headRefOid;
  struct MergeCommit {
    std::optional<std::string> oid;
  };
  std::optional<MergeCommit> mergeCommit;
  struct CommitEntry {
    std::optional<std::string> committedDate;
  };
  std::vector<CommitEntry> commits;
  std::optional<glz::raw_json> autoMergeRequest;
};

struct GhIssueViewJson {
  int number = 0;
  std::string title;
  std::string url;
};

struct GhBranchRuleJson {
  std::string type;
  struct Params {
    struct StatusCheck {
      std::string context;
    };
    std::vector<StatusCheck> required_status_checks;
  };
  std::optional<Params> parameters;
};

struct GhWorkflowItemJson {
  std::string name;
  std::string state;
  std::string path;
};

struct GhWorkflowsPageJson {
  std::vector<GhWorkflowItemJson> workflows;
};

struct GhCheckRunItemJson {
  std::string name;
  std::string status;
  std::optional<std::string> conclusion;
};

struct GhCheckRunsPageJson {
  std::vector<GhCheckRunItemJson> check_runs;
};

struct GhPrCommentJson {
  struct User {
    std::string login;
    std::string type;
  };
  std::optional<User> user;
  std::optional<std::string> commit_id;
  std::optional<std::string> path;
  std::optional<int> line;
  std::optional<int> original_line;
  std::optional<std::string> html_url;
};

} // namespace detail

namespace {

auto retry_sleep_seconds() -> int {
  if (auto no_sleep = util::getenv_opt("SHIPKIT_NO_SLEEP");
      no_sleep.has_value() && *no_sleep == "1") {
    return 0;
  }
  if (auto raw = util::getenv_opt("PR_SHIP_RETRY_SLEEP"); raw.has_value()) {
    int v = 5;
    auto [ptr, ec] = std::from_chars(raw->data(), raw->data() + raw->size(), v);
    if (ec == std::errc{} && ptr == raw->data() + raw->size() && v >= 0) {
      return v;
    }
  }
  return 5;
}

auto is_http_403_or_404(std::string_view stderr_text) -> bool {
  return stderr_text.find("HTTP 403") != std::string_view::npos
         || stderr_text.find("403 Forbidden") != std::string_view::npos
         || stderr_text.find("HTTP 404") != std::string_view::npos
         || stderr_text.find("Upgrade to GitHub Pro") != std::string_view::npos;
}

auto is_valid_github_login(std::string_view login) -> bool {
  if (login.empty()) {
    return false;
  }
  for (char ch : login) {
    auto uc = static_cast<unsigned char>(ch);
    if (std::isalnum(uc) == 0 && ch != '-') {
      return false;
    }
  }
  return true;
}

auto parse_issue_url_num(std::string_view url) -> std::optional<int> {
  std::string_view rest = url;
  if (rest.starts_with("https://github.com/")) {
    rest.remove_prefix(std::string_view("https://github.com/").size());
  } else if (rest.starts_with("http://github.com/")) {
    rest.remove_prefix(std::string_view("http://github.com/").size());
  } else {
    return std::nullopt;
  }
  auto s1 = rest.find('/');
  if (s1 == std::string_view::npos || s1 == 0) {
    return std::nullopt;
  }
  auto s2 = rest.find('/', s1 + 1);
  if (s2 == std::string_view::npos || s2 == s1 + 1) {
    return std::nullopt;
  }
  auto tail = rest.substr(s2 + 1);
  if (!tail.starts_with("issues/")) {
    return std::nullopt;
  }
  tail.remove_prefix(std::string_view("issues/").size());
  if (tail.empty() || tail.front() < '1' || tail.front() > '9') {
    return std::nullopt;
  }
  int num = 0;
  auto [ptr, ec] = std::from_chars(tail.data(), tail.data() + tail.size(), num);
  if (ec != std::errc{} || ptr != tail.data() + tail.size() || num <= 0) {
    return std::nullopt;
  }
  return num;
}

auto collapse_whitespace(std::string_view in) -> std::string {
  std::string out;
  bool in_ws = true;
  for (char ch : in) {
    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      if (!in_ws && !out.empty()) {
        out.push_back(' ');
      }
      in_ws = true;
    } else {
      out.push_back(ch);
      in_ws = false;
    }
  }
  if (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

auto strip_yaml_quotes(std::string_view s) -> std::string_view {
  s = util::trim(s);
  if (s.size() >= 2
      && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
    s.remove_prefix(1);
    s.remove_suffix(1);
  }
  return util::trim(s);
}

} // namespace

GitHubClient::GitHubClient(ProcessRunner &runner, std::filesystem::path cwd)
  : runner_(runner), cwd_(std::move(cwd)) {}

auto GitHubClient::gh_once(std::vector<std::string> args) const -> Result<std::string> {
  std::vector<std::string> full{"gh"};
  full.insert(full.end(), args.begin(), args.end());
  ProcessSpec spec;
  spec.argv = std::move(full);
  spec.cwd = cwd_;
  spec.timeout = std::chrono::seconds{60};
  auto res = runner_.run(spec);
  if (res.exit_code != 0) {
    std::string sub =
      args.size() >= 2 ? (args[0] + " " + args[1]) : (args.empty() ? "gh" : args[0]);
    std::string detail =
      util::truncate_for_error(res.stderr_str.empty() ? res.stdout_str : res.stderr_str);
    return err(ExitCode::api_unavailable, "gh " + sub + " failed: " + detail);
  }
  return res.stdout_str;
}

auto GitHubClient::gh_retry(std::vector<std::string> args) const -> Result<std::string> {
  int const sleep_base = retry_sleep_seconds();
  for (int attempt = 1; attempt <= 3; ++attempt) {
    auto res = gh_once(args);
    if (res.has_value()) {
      return res;
    }
    if (attempt < 3 && sleep_base > 0) {
      std::this_thread::sleep_for(std::chrono::seconds{attempt * sleep_base});
    }
  }
  std::string sub = args.size() >= 2 ? (args[0] + " " + args[1]) : (args.empty() ? "gh" : args[0]);
  return err(ExitCode::api_unavailable, "gh " + sub + " failed 3 times; GitHub API unavailable");
}

auto GitHubClient::detect_repo() const -> Result<RepoInfo> {
  auto out =
    gh_retry({"repo", "view", "--json", "nameWithOwner,defaultBranchRef,autoMergeAllowed"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  detail::GhRepoViewJson parsed;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  if (glz::read<kOpts>(parsed, *out) || parsed.nameWithOwner.empty()) {
    return err(ExitCode::api_unavailable, "could not parse gh repo view output");
  }
  RepoInfo info;
  info.name_with_owner = std::move(parsed.nameWithOwner);
  info.default_branch =
    (parsed.defaultBranchRef.has_value() && !parsed.defaultBranchRef->name.empty())
      ? parsed.defaultBranchRef->name
      : "main";
  info.allow_auto_merge = parsed.autoMergeAllowed.value_or(false);
  return info;
}

auto GitHubClient::detect_noreply_email() const -> Result<std::string> {
  auto out = gh_retry({"api", "user"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  detail::GhUserJson user;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  if (glz::read<kOpts>(user, *out) || !user.id.has_value() || *user.id <= 0
      || !user.login.has_value() || !is_valid_github_login(*user.login)) {
    return err(ExitCode::refused, "gh api user gave no valid account id and login");
  }
  return std::to_string(*user.id) + "+" + *user.login + "@users.noreply.github.com";
}

auto GitHubClient::find_open_pr(std::string_view repo, std::string_view branch) const
  -> Result<std::optional<int>> {
  auto out = gh_retry({"pr", "list", "-R", std::string(repo), "--head", std::string(branch),
                       "--state", "open", "--json", "number"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  std::vector<detail::GhPrListEntry> list;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  if (glz::read<kOpts>(list, *out)) {
    return err(ExitCode::api_unavailable, "invalid JSON from gh pr list");
  }
  if (list.empty() || list[0].number <= 0) {
    return std::nullopt;
  }
  return list[0].number;
}

auto GitHubClient::find_merged_pr(std::string_view repo, std::string_view branch) const
  -> Result<std::optional<int>> {
  auto out = gh_once({"pr", "list", "-R", std::string(repo), "--head", std::string(branch),
                      "--state", "merged", "--json", "number"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  std::vector<detail::GhPrListEntry> list;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  if (glz::read<kOpts>(list, *out)) {
    return err(ExitCode::api_unavailable, "invalid JSON from gh pr list");
  }
  if (list.empty() || list[0].number <= 0) {
    return std::nullopt;
  }
  return list[0].number;
}

auto GitHubClient::create_pr(std::string_view repo, std::string_view base, std::string_view branch,
                             std::string_view title, std::filesystem::path const &body_file) const
  -> Result<int> {
  auto created = gh_once({"pr", "create", "-R", std::string(repo), "--base", std::string(base),
                          "--head", std::string(branch), "--title", std::string(title),
                          "--body-file", body_file.string()});
  if (!created.has_value()) {
    return err(ExitCode::refused, created.error().message);
  }
  auto pr = find_open_pr(repo, branch);
  if (!pr.has_value()) {
    return std::unexpected(pr.error());
  }
  if (!pr->has_value()) {
    return err(ExitCode::api_unavailable, "gh pr create succeeded but open PR was not found");
  }
  return **pr;
}

auto GitHubClient::view_pr(std::string_view repo, int pr_number) const -> Result<PrInfo> {
  auto out =
    gh_retry({"pr", "view", std::to_string(pr_number), "-R", std::string(repo), "--json",
              "state,url,headRefName,baseRefName,headRefOid,mergeCommit,commits,autoMergeRequest"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  detail::GhPrViewJson parsed;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  if (glz::read<kOpts>(parsed, *out)) {
    return err(ExitCode::api_unavailable, "invalid JSON from gh pr view");
  }
  PrInfo info;
  info.number = pr_number;
  info.state = std::move(parsed.state);
  info.url = parsed.url.value_or("https://github.com/" + std::string(repo) + "/pull/"
                                 + std::to_string(pr_number));
  info.head_ref_name = std::move(parsed.headRefName);
  info.base_ref_name = std::move(parsed.baseRefName);
  info.head_ref_oid = std::move(parsed.headRefOid);
  if (parsed.mergeCommit.has_value() && parsed.mergeCommit->oid.has_value()) {
    info.merge_commit_oid = *parsed.mergeCommit->oid;
  }
  if (!parsed.commits.empty() && parsed.commits[0].committedDate.has_value()) {
    info.first_commit_at = *parsed.commits[0].committedDate;
  } else {
    info.first_commit_at = "1970-01-01T00:00:00Z";
  }
  if (parsed.autoMergeRequest.has_value() && !parsed.autoMergeRequest->str.empty()
      && parsed.autoMergeRequest->str != "null") {
    info.auto_merge_enabled = true;
  }
  return info;
}

auto GitHubClient::view_issue(int issue_number) const -> Result<IssueInfo> {
  auto out = gh_once({"issue", "view", std::to_string(issue_number), "--json", "number,title,url"});
  if (!out.has_value()) {
    return err(ExitCode::refused, "failed to fetch GitHub issue #" + std::to_string(issue_number)
                                    + ": " + out.error().message);
  }
  detail::GhIssueViewJson parsed;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  if (glz::read<kOpts>(parsed, *out)) {
    return err(ExitCode::refused, "invalid JSON from gh issue view");
  }
  std::string title = collapse_whitespace(parsed.title);
  std::string url = std::string(util::trim(parsed.url));
  auto parsed_num = parse_issue_url_num(url);
  if (parsed.number <= 0 || title.empty() || !parsed_num.has_value()
      || *parsed_num != parsed.number) {
    return err(
      ExitCode::refused,
      "incomplete or invalid issue metadata from gh issue view (need number, title, /issues/{num} url)");
  }
  return IssueInfo{parsed.number, std::move(title), std::move(url)};
}

auto GitHubClient::read_required_checks(std::string_view repo, std::string_view base_branch,
                                        std::vector<std::string> const &declared_checks) const
  -> Result<RequiredChecks> {
  std::string endpoint =
    "repos/" + std::string(repo) + "/rules/branches/" + std::string(base_branch);
  int const sleep_base = retry_sleep_seconds();
  bool rules_inaccessible = false;
  std::string rules_stdout;

  for (int attempt = 1; attempt <= 3; ++attempt) {
    ProcessSpec spec;
    spec.argv = {"gh", "api", endpoint};
    spec.cwd = cwd_;
    spec.timeout = std::chrono::seconds{60};
    auto res = runner_.run(spec);
    if (res.exit_code == 0) {
      rules_stdout = std::move(res.stdout_str);
      break;
    }
    if (is_http_403_or_404(res.stderr_str) || is_http_403_or_404(res.stdout_str)) {
      rules_inaccessible = true;
      break;
    }
    if (attempt == 3) {
      return err(ExitCode::api_unavailable,
                 "gh api " + endpoint + " failed 3 times; GitHub API unavailable");
    }
    if (sleep_base > 0) {
      std::this_thread::sleep_for(std::chrono::seconds{attempt * sleep_base});
    }
  }

  if (!rules_inaccessible && !rules_stdout.empty()) {
    std::vector<detail::GhBranchRuleJson> rules;
    constexpr glz::opts kOpts{.error_on_unknown_keys = false};
    if (!glz::read<kOpts>(rules, rules_stdout)) {
      std::vector<std::string> contexts;
      std::unordered_set<std::string> seen;
      for (auto const &r : rules) {
        if (r.type != "required_status_checks" || !r.parameters.has_value()) {
          continue;
        }
        for (auto const &chk : r.parameters->required_status_checks) {
          if (!chk.context.empty() && seen.insert(chk.context).second) {
            contexts.push_back(chk.context);
          }
        }
      }
      if (!contexts.empty()) {
        return RequiredChecks{RequiredChecks::Source::rulesets, std::move(contexts)};
      }
    }
  }

  if (!declared_checks.empty()) {
    return RequiredChecks{RequiredChecks::Source::repo_declared, declared_checks};
  }
  return RequiredChecks{RequiredChecks::Source::head_check_runs, {}};
}

auto extract_workflow_job_names(std::string_view yaml_text) -> std::vector<std::string> {
  std::vector<std::string> names;
  for (auto const &line : util::split_lines(yaml_text)) {
    std::string_view sv = line;
    // Job-level indented `name: ...` (step names start with `- `).
    if (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
      auto trimmed = util::trim(sv);
      if (trimmed.starts_with("name:")) {
        auto val = strip_yaml_quotes(trimmed.substr(5));
        if (!val.empty()) {
          names.emplace_back(val);
        }
      }
    }
    // Bare two-space job key: `  job_id:`
    if (sv.size() > 3 && sv[0] == ' ' && sv[1] == ' ' && sv[2] != ' ' && sv[2] != '-') {
      auto trimmed_right = util::trim(sv.substr(2));
      if (!trimmed_right.empty() && trimmed_right.back() == ':') {
        auto key = trimmed_right.substr(0, trimmed_right.size() - 1);
        bool valid_key = !key.empty();
        for (char ch : key) {
          auto uc = static_cast<unsigned char>(ch);
          if (std::isalnum(uc) == 0 && ch != '_' && ch != '-') {
            valid_key = false;
            break;
          }
        }
        if (valid_key) {
          names.emplace_back(key);
        }
      }
    }
  }
  return names;
}

auto GitHubClient::find_disabled_workflow_blockers(std::string_view repo, GitClient const &git,
                                                   std::string_view head_sha,
                                                   std::vector<std::string> const &required) const
  -> Result<std::vector<std::string>> {
  if (required.empty()) {
    return std::vector<std::string>{};
  }
  auto out = gh_retry({"api", "--paginate", "--slurp",
                       "repos/" + std::string(repo) + "/actions/workflows?per_page=100"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::vector<detail::GhWorkflowsPageJson> pages;
  if (glz::read<kOpts>(pages, *out)) {
    detail::GhWorkflowsPageJson single;
    if (glz::read<kOpts>(single, *out)) {
      return err(ExitCode::api_unavailable, "invalid JSON from actions/workflows");
    }
    pages.push_back(std::move(single));
  }

  std::vector<std::string> blockers;
  for (auto const &page : pages) {
    for (auto const &wf : page.workflows) {
      if (wf.state != "disabled_manually" && wf.state != "disabled_inactivity") {
        continue;
      }
      auto yaml = git.show_file_at_commit(head_sha, wf.path).value_or(std::string{});
      auto jobs = extract_workflow_job_names(yaml);
      for (auto const &ctx : required) {
        bool matches = (ctx == wf.name);
        if (!matches) {
          for (auto const &j : jobs) {
            if (j == ctx) {
              matches = true;
              break;
            }
          }
        }
        if (matches) {
          blockers.push_back(wf.name + " (" + wf.path + ") is " + wf.state
                             + " and produces required check '" + ctx + "'");
        }
      }
    }
  }
  return blockers;
}

auto GitHubClient::fetch_check_runs(std::string_view repo, std::string_view head_sha) const
  -> Result<std::vector<CheckRun>> {
  auto out = gh_retry({"api", "--paginate", "--slurp",
                       "repos/" + std::string(repo) + "/commits/" + std::string(head_sha)
                         + "/check-runs?per_page=100"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::vector<detail::GhCheckRunsPageJson> pages;
  if (glz::read<kOpts>(pages, *out)) {
    detail::GhCheckRunsPageJson single;
    if (glz::read<kOpts>(single, *out)) {
      return err(ExitCode::api_unavailable, "invalid JSON from check-runs");
    }
    pages.push_back(std::move(single));
  }
  std::vector<CheckRun> runs;
  for (auto const &page : pages) {
    for (auto const &cr : page.check_runs) {
      runs.push_back(CheckRun{cr.name, cr.status, cr.conclusion.value_or("")});
    }
  }
  return runs;
}

auto GitHubClient::listen_pr_events(std::string_view pr_url, std::string_view timeout) const
  -> int {
  ProcessSpec spec;
  spec.argv = {
    "gh",
    "event",
    "listen",
    "--resource",
    std::string(pr_url),
    "--event",
    "com.github.pull_request.check_suite.status.changed.v1,com.github.pull_request.head.changed.v1,com.github.pull_request.state.changed.v1",
    "--timeout",
    std::string(timeout),
  };
  spec.cwd = cwd_;
  auto dur = parse_duration_seconds(timeout);
  if (dur.has_value()) {
    spec.timeout = *dur + std::chrono::seconds{30};
  }
  return runner_.run(spec).exit_code;
}

auto GitHubClient::fetch_bot_comments(std::string_view repo, int pr_number) const
  -> Result<std::vector<BotComment>> {
  auto out = gh_once({"api", "--paginate", "--slurp",
                      "repos/" + std::string(repo) + "/pulls/" + std::to_string(pr_number)
                        + "/comments?per_page=100"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::vector<std::vector<detail::GhPrCommentJson>> nested;
  if (glz::read<kOpts>(nested, *out)) {
    std::vector<detail::GhPrCommentJson> flat;
    if (glz::read<kOpts>(flat, *out)) {
      return err(ExitCode::api_unavailable, "invalid JSON from pull comments");
    }
    nested.push_back(std::move(flat));
  }
  std::vector<BotComment> bots;
  for (auto const &page : nested) {
    for (auto const &c : page) {
      if (!c.user.has_value() || c.user->type != "Bot") {
        continue;
      }
      BotComment b;
      b.login = c.user->login;
      b.commit_id = c.commit_id.value_or("");
      b.path = c.path.value_or("");
      b.line = c.line.value_or(c.original_line.value_or(0));
      b.html_url = c.html_url.value_or("");
      bots.push_back(std::move(b));
    }
  }
  return bots;
}

auto source_label(RequiredChecks::Source src) noexcept -> std::string_view {
  switch (src) {
  case RequiredChecks::Source::rulesets:
    return "rulesets";
  case RequiredChecks::Source::repo_declared:
    return "repo-declared";
  case RequiredChecks::Source::head_check_runs:
    return "head-check-runs";
  }
  return "unknown";
}

} // namespace shipkit
