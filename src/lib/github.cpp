#include "shipkit/github.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <glaze/glaze.hpp>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "shipkit/learn.hpp"
#include "shipkit/util.hpp"

namespace shipkit {
namespace detail {

struct GhRepoViewJson {
  std::string nameWithOwner;
  struct DefaultBranch {
    std::string name;
  };
  std::optional<DefaultBranch> defaultBranchRef;
};

struct GhRepoApiJson {
  std::optional<bool> allow_auto_merge;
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
  std::optional<std::vector<GhWorkflowItemJson>> workflows;
};

struct GhCheckRunItemJson {
  struct App {
    std::string slug;
  };
  struct Suite {
    std::int64_t id = 0;
  };
  std::optional<App> app;
  std::optional<Suite> check_suite;
  std::int64_t id = 0;
  std::string name;
  std::string status;
  std::optional<std::string> conclusion;
};

struct GhCheckRunsPageJson {
  std::optional<std::vector<GhCheckRunItemJson>> check_runs;
};

struct WorkflowRunsPage {
  struct Run {
    std::int64_t check_suite_id = 0;
    std::int64_t workflow_id = 0;
    std::string path;
  };
  std::vector<Run> workflow_runs;
};

struct ActionsJob {
  std::int64_t id = 0;
  std::int64_t run_id = 0;
  std::int64_t run_attempt = 0;
  std::string head_sha;
  std::string name;
  std::string status;
  std::optional<std::string> conclusion;
};

struct ActionsAttempt {
  std::int64_t id = 0;
  std::int64_t run_attempt = 0;
  std::string head_sha;
  std::string status;
  std::optional<std::string> conclusion;
};

struct ActionsJobsPage {
  std::vector<ActionsJob> jobs;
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

auto ascii_lower(std::string_view text) -> std::string {
  std::string out(text);
  for (auto &c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

// Accepts only `<scheme>://<gh host>/<owner>/<name>/pull/<n>` for exactly this repo.
auto pr_number_from_create_output(std::string_view out, std::string_view repo)
  -> std::optional<int> {
  std::string host = "github.com";
  if (auto gh_host = util::getenv_opt("GH_HOST"); gh_host.has_value()) {
    host = *gh_host;
  }
  auto const want_host = ascii_lower(host);
  auto const want_repo = ascii_lower(repo);
  for (auto const &raw : util::split_lines(out)) {
    std::string_view line = util::trim(raw);
    if (line.starts_with("https://")) {
      line.remove_prefix(8);
    } else if (line.starts_with("http://")) {
      line.remove_prefix(7);
    } else {
      continue;
    }
    auto const slash = line.find('/');
    if (slash == std::string_view::npos || ascii_lower(line.substr(0, slash)) != want_host) {
      continue;
    }
    auto path = line.substr(slash + 1);
    if (path.size() <= want_repo.size() + 6
        || ascii_lower(path.substr(0, want_repo.size())) != want_repo
        || path.substr(want_repo.size(), 6) != "/pull/") {
      continue;
    }
    auto digits = path.substr(want_repo.size() + 6);
    int value = 0;
    auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
    if (ec == std::errc{} && ptr == digits.data() + digits.size() && value > 0) {
      return value;
    }
  }
  return std::nullopt;
}

auto pr_view_args(std::string_view repo, int pr_number) -> std::vector<std::string> {
  return {"pr",
          "view",
          std::to_string(pr_number),
          "-R",
          std::string(repo),
          "--json",
          "state,url,headRefName,baseRefName,headRefOid,mergeCommit,commits,autoMergeRequest"};
}

auto parse_pr_view_json(std::string const &json, std::string_view repo, int pr_number)
  -> Result<PrInfo> {
  detail::GhPrViewJson parsed;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  if (glz::read<kOpts>(parsed, json)) {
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
  std::optional<std::int64_t> min_ns;
  for (auto const &c : parsed.commits) {
    if (!c.committedDate.has_value()) {
      continue;
    }
    auto ns = parse_iso8601_utc_ns(*c.committedDate);
    if (ns.has_value() && (!min_ns.has_value() || *ns < *min_ns)) {
      min_ns = *ns;
      info.first_commit_at = *c.committedDate;
    }
  }
  if (parsed.autoMergeRequest.has_value() && !parsed.autoMergeRequest->str.empty()
      && parsed.autoMergeRequest->str != "null") {
    info.auto_merge_enabled = true;
  }
  return info;
}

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

auto is_http_403_rulesets_denied(std::string_view stderr_text) -> bool {
  return stderr_text.find("HTTP 403") != std::string_view::npos
         || stderr_text.find("403 Forbidden") != std::string_view::npos
         || stderr_text.find("Upgrade to GitHub Pro") != std::string_view::npos;
}

auto is_permanent_gh_error(int exit_code, std::string_view msg) -> bool {
  if (exit_code == 126 || exit_code == 127 || exit_code == 4) {
    return true;
  }
  return msg.find("HTTP 400") != std::string_view::npos
         || msg.find("HTTP 401") != std::string_view::npos
         || msg.find("HTTP 403") != std::string_view::npos
         || msg.find("HTTP 404") != std::string_view::npos
         || msg.find("HTTP 422") != std::string_view::npos
         || msg.find("403 Forbidden") != std::string_view::npos
         || msg.find("Could not resolve") != std::string_view::npos
         || msg.find("not found") != std::string_view::npos
         || msg.find("already exists") != std::string_view::npos
         || msg.find("Unknown JSON field") != std::string_view::npos
         || msg.find("not logged into any GitHub hosts") != std::string_view::npos;
}

auto percent_encode_component(std::string_view s) -> std::string {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size());
  for (char raw : s) {
    auto c = static_cast<unsigned char>(raw);
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'
        || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0x0F]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

auto strip_yaml_comment(std::string_view line) -> std::string_view {
  bool in_double = false;
  bool in_single = false;
  bool escaped = false;
  for (std::size_t i = 0; i < line.size(); ++i) {
    char ch = line[i];
    if (in_double) {
      if (escaped) {
        escaped = false;
      } else if (ch == '\\') {
        escaped = true;
      } else if (ch == '"') {
        in_double = false;
      }
    } else if (in_single) {
      if (ch == '\'') {
        in_single = false;
      }
    } else {
      if (ch == '"') {
        in_double = true;
      } else if (ch == '\'') {
        in_single = true;
      } else if (ch == '#') {
        return line.substr(0, i);
      }
    }
  }
  return line;
}

auto leading_spaces(std::string_view line) -> std::size_t {
  std::size_t n = 0;
  while (n < line.size() && line[n] == ' ') {
    ++n;
  }
  return n;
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

// `<login>@`, `<id>+<login>@` or `<id>+<app-slug>[bot]@users.noreply.github.com`.
auto is_github_noreply_email(std::string_view email) -> bool {
  constexpr std::string_view kDomain = "@users.noreply.github.com";
  if (!email.ends_with(kDomain)) {
    return false;
  }
  std::string_view local = email.substr(0, email.size() - kDomain.size());
  if (auto plus = local.find('+'); plus != std::string_view::npos) {
    std::string_view id = local.substr(0, plus);
    if (id.empty() || !std::ranges::all_of(id, [](char ch) {
          return std::isdigit(static_cast<unsigned char>(ch)) != 0;
        })) {
      return false;
    }
    local = local.substr(plus + 1);
  }
  if (local.ends_with("[bot]")) {
    local.remove_suffix(std::string_view("[bot]").size());
  }
  return is_valid_github_login(local);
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

GitHubClient::GitHubClient(ProcessRunner &runner, std::filesystem::path cwd, std::string executable)
  : runner_(runner), cwd_(std::move(cwd)), executable_(std::move(executable)) {}

auto GitHubClient::gh_once(std::vector<std::string> args) const -> Result<std::string> {
  ProcessSpec spec;
  spec.argv.emplace_back(executable_);
  spec.argv.insert(spec.argv.end(), args.begin(), args.end());
  spec.cwd = cwd_;
  spec.timeout = std::chrono::seconds{60};
  auto res = runner_.run(spec);
  if (res.timed_out) {
    std::string sub =
      args.size() >= 2 ? (args[0] + " " + args[1]) : (args.empty() ? "gh" : args[0]);
    return err(ExitCode::api_unavailable, "gh " + sub + " timed out");
  }
  if (res.exit_code != 0) {
    // Only the helper's own first line is a public diagnostic. Never forward gh output.
    if (executable_ == "shipkit-land-gh" && res.stderr_str.starts_with("shipkit-land-gh:")) {
      auto const line =
        std::string_view(res.stderr_str).substr(0, res.stderr_str.find_first_of("\r\n"));
      return err(ExitCode::refused, util::truncate_for_error(line));
    }
    std::string sub =
      args.size() >= 2 ? (args[0] + " " + args[1]) : (args.empty() ? "gh" : args[0]);
    std::string const &raw_err = res.stderr_str.empty() ? res.stdout_str : res.stderr_str;
    std::string detail = executable_ == "gh" ? util::truncate_for_error(raw_err)
                                             : "scoped credential helper exited with status "
                                                 + std::to_string(res.exit_code);
    ExitCode code =
      is_permanent_gh_error(res.exit_code, raw_err) ? ExitCode::refused : ExitCode::api_unavailable;
    return err(code, "gh " + sub + " failed: " + detail);
  }
  return res.stdout_str;
}

auto GitHubClient::gh_retry(std::vector<std::string> args) const -> Result<std::string> {
  int const sleep_base = retry_sleep_seconds();
  std::string last_err;
  for (int attempt = 1; attempt <= 3; ++attempt) {
    auto res = gh_once(args);
    if (res.has_value()) {
      return res;
    }
    if (res.error().code == ExitCode::refused) {
      return std::unexpected(res.error());
    }
    last_err = res.error().message;
    if (attempt < 3 && sleep_base > 0) {
      std::this_thread::sleep_for(std::chrono::seconds{attempt * sleep_base});
    }
  }
  std::string sub = args.size() >= 2 ? (args[0] + " " + args[1]) : (args.empty() ? "gh" : args[0]);
  return err(ExitCode::api_unavailable,
             "gh " + sub + " failed 3 times; GitHub API unavailable (" + last_err + ")");
}

auto GitHubClient::detect_repo() const -> Result<RepoInfo> {
  auto out = gh_retry({"repo", "view", "--json", "nameWithOwner,defaultBranchRef"});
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
  auto api_out = gh_retry({"api", "repos/" + info.name_with_owner});
  if (!api_out.has_value()) {
    return std::unexpected(api_out.error());
  }
  detail::GhRepoApiJson api_parsed;
  if (glz::read<kOpts>(api_parsed, *api_out)) {
    return err(ExitCode::api_unavailable, "could not parse gh api repos output");
  }
  info.allow_auto_merge = api_parsed.allow_auto_merge.value_or(false);
  return info;
}

auto GitHubClient::detect_noreply_email(GitClient const &git) const -> Result<std::string> {
  auto out = gh_retry({"api", "user"});
  if (!out.has_value()) {
    // Only GitHub's answer to an App token. Any other failure, also another 403, refuses.
    auto const &said = out.error().message;
    if (!said.contains("Resource not accessible by integration") || !said.contains("HTTP 403")) {
      return std::unexpected(out.error());
    }
    auto configured = git.git({"config", "--get", "user.email"});
    if (configured.has_value() && is_github_noreply_email(*configured)) {
      return *configured;
    }
    return err(ExitCode::refused,
               "gh api user is not readable by a GitHub App installation token and git config "
               "user.email is not a GitHub noreply address; pass --author-email or set "
               "author_email in .shipkit.toml");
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
  auto out = gh_retry({"pr", "list", "-R", std::string(repo), "--head", std::string(branch),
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
    return std::unexpected(created.error());
  }
  // gh prints the new PR URL on stdout; trust it over find_open_pr, which lags on new PRs.
  if (auto num = pr_number_from_create_output(*created, repo); num.has_value()) {
    return *num;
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
  auto out = gh_retry(pr_view_args(repo, pr_number));
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return parse_pr_view_json(*out, repo, pr_number);
}

auto GitHubClient::view_pr_once(std::string_view repo, int pr_number) const -> Result<PrInfo> {
  auto out = gh_once(pr_view_args(repo, pr_number));
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return parse_pr_view_json(*out, repo, pr_number);
}

auto GitHubClient::wait_for_pr_head(std::string_view repo, int pr_number, std::string_view pr_url,
                                    std::string_view expected_head, std::string_view stale_head,
                                    std::chrono::seconds budget, std::ostream &log) const
  -> Result<PrInfo> {
  using clock = std::chrono::steady_clock;
  constexpr int kMaxListenSlices = 64;
  constexpr int kMaxNoSleepReads = 8;
  constexpr std::chrono::seconds kMaxSlice{15};
  constexpr std::chrono::seconds kMaxBackoff{8};

  auto const deadline = clock::now() + budget;
  std::string const tag = "#" + std::to_string(pr_number);
  auto const sha7 = [](std::string_view sha) {
    return std::string(sha.substr(0, std::min<std::size_t>(7, sha.size())));
  };
  bool const no_sleep = [] {
    auto v = util::getenv_opt("SHIPKIT_NO_SLEEP");
    return v.has_value() && *v == "1";
  }();

  std::string last_head{stale_head};
  std::string last_read_error;
  std::optional<Result<PrInfo>> decided;

  // nullopt keeps waiting; otherwise the wait is over (converged or failed closed).
  bool any_read = false;
  auto judge = [&](Result<PrInfo> read) -> std::optional<Result<PrInfo>> {
    any_read = true;
    if (!read.has_value()) {
      last_read_error = read.error().message;
      return std::nullopt;
    }
    last_head = read->head_ref_oid;
    if (read->state != "OPEN") {
      return err(ExitCode::refused,
                 tag + " became " + read->state + " while waiting for head " + sha7(expected_head));
    }
    if (read->auto_merge_enabled) {
      return err(ExitCode::refused, "auto-merge was enabled on " + tag);
    }
    if (read->head_ref_oid == expected_head) {
      return std::move(*read);
    }
    if (read->head_ref_oid != stale_head) {
      return err(ExitCode::refused, tag + " head moved to " + sha7(read->head_ref_oid)
                                      + " while waiting for " + sha7(expected_head));
    }
    return std::nullopt;
  };

  bool stream_ok = true;
  for (int slice_no = 0;
       !decided.has_value() && stream_ok && slice_no < kMaxListenSlices && clock::now() < deadline;
       ++slice_no) {
    auto const remaining_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now());
    auto const remaining_s = std::chrono::seconds{(remaining_ms.count() + 999) / 1000};
    auto const slice = std::clamp(remaining_s, std::chrono::seconds{1}, kMaxSlice);

    ProcessSpec spec;
    spec.argv = {executable_,
                 "event",
                 "listen",
                 "--resource",
                 std::string(pr_url),
                 "--event",
                 std::string(check_events_refused_ ? kPrNoCheckEventTypes : kPrEventTypes),
                 "--timeout",
                 std::to_string(slice.count()) + "s"};
    spec.cwd = cwd_;
    spec.timeout = slice + std::chrono::seconds{10};
    // Events before the stream attaches are never replayed, so read the PR once as soon
    // as gh reports it is listening, then keep listening if it still lags.
    spec.on_stderr_line = [&](std::string_view line) {
      if (decided.has_value()) {
        return false;
      }
      if (line.find("Listening for events") == std::string_view::npos) {
        return true;
      }
      decided = judge(view_pr_once(repo, pr_number));
      return !decided.has_value();
    };
    auto const res = runner_.run(spec);
    if (decided.has_value()) {
      break;
    }
    if (note_check_refusal(res, &log)) {
      continue; // listen again on the accepted events
    }
    if (res.timed_out || (res.exit_code != 0 && res.exit_code != 8)) {
      log << "pr:ship: gh event listen exited " << res.exit_code
          << " (event streams unavailable?); falling back to bounded backoff re-reads\n";
      if (auto const said = util::redact_secrets(util::trim(res.stderr_str)); !said.empty()) {
        log << "pr:ship: gh said: " << said << '\n';
      }
      stream_ok = false;
      break;
    }
    decided = judge(view_pr_once(repo, pr_number));
  }

  if (!decided.has_value() && !stream_ok) {
    auto delay = std::chrono::seconds{1};
    for (int reads = 0;
         !decided.has_value() && clock::now() < deadline && (!no_sleep || reads < kMaxNoSleepReads);
         ++reads) {
      decided = judge(view_pr_once(repo, pr_number));
      if (decided.has_value() || no_sleep) {
        continue;
      }
      auto const left = deadline - clock::now();
      if (left <= clock::duration::zero()) {
        break;
      }
      std::this_thread::sleep_for(std::min<clock::duration>(delay, left));
      delay = std::min(delay * 2, kMaxBackoff);
    }
  }

  if (!decided.has_value() && !any_read) {
    // A zero budget (or a listener that never attached) still gets one read.
    decided = judge(view_pr_once(repo, pr_number));
  }
  if (decided.has_value()) {
    return std::move(*decided);
  }
  std::string msg = tag + " head is " + sha7(last_head) + ", expected " + sha7(expected_head)
                    + " after waiting " + std::to_string(budget.count()) + "s";
  if (!last_read_error.empty()) {
    msg += "; last read error: " + last_read_error;
  }
  return err(ExitCode::refused, std::move(msg));
}

auto GitHubClient::view_issue(int issue_number) const -> Result<IssueInfo> {
  auto out = gh_once({"issue", "view", std::to_string(issue_number), "--json", "number,title,url"});
  if (!out.has_value()) {
    return err(out.error().code, "failed to fetch GitHub issue #" + std::to_string(issue_number)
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
    "repos/" + std::string(repo) + "/rules/branches/" + percent_encode_component(base_branch);
  int const sleep_base = retry_sleep_seconds();
  bool rules_inaccessible = false;
  std::string rules_stdout;

  for (int attempt = 1; attempt <= 3; ++attempt) {
    ProcessSpec spec;
    spec.argv = {executable_, "api", "--paginate", "--slurp", endpoint};
    spec.cwd = cwd_;
    spec.timeout = std::chrono::seconds{60};
    auto res = runner_.run(spec);
    if (res.exit_code == 0 && !res.timed_out) {
      rules_stdout = std::move(res.stdout_str);
      break;
    }
    if (is_http_403_rulesets_denied(res.stderr_str)
        || is_http_403_rulesets_denied(res.stdout_str)) {
      rules_inaccessible = true;
      break;
    }
    std::string const &raw_err = res.stderr_str.empty() ? res.stdout_str : res.stderr_str;
    if (!res.timed_out && is_permanent_gh_error(res.exit_code, raw_err)) {
      return err(ExitCode::refused,
                 "gh api " + endpoint + " failed: " + util::truncate_for_error(raw_err));
    }
    if (attempt == 3) {
      return err(ExitCode::api_unavailable,
                 "gh api " + endpoint + " failed 3 times; GitHub API unavailable");
    }
    if (sleep_base > 0) {
      std::this_thread::sleep_for(std::chrono::seconds{attempt * sleep_base});
    }
  }

  if (!rules_inaccessible) {
    if (util::trim(rules_stdout).empty()) {
      return err(ExitCode::api_unavailable, "empty JSON from " + endpoint);
    }
    constexpr glz::opts kOpts{.error_on_unknown_keys = false};
    std::vector<std::vector<detail::GhBranchRuleJson>> nested;
    if (glz::read<kOpts>(nested, rules_stdout)) {
      std::vector<detail::GhBranchRuleJson> flat;
      if (glz::read<kOpts>(flat, rules_stdout)) {
        return err(ExitCode::api_unavailable, "invalid JSON from " + endpoint);
      }
      nested.push_back(std::move(flat));
    }
    std::vector<std::string> contexts;
    std::unordered_set<std::string> seen;
    for (auto const &page : nested) {
      for (auto const &r : page) {
        if (r.type != "required_status_checks" || !r.parameters.has_value()) {
          continue;
        }
        for (auto const &chk : r.parameters->required_status_checks) {
          if (!chk.context.empty() && seen.insert(chk.context).second) {
            contexts.push_back(chk.context);
          }
        }
      }
    }
    if (!contexts.empty()) {
      return RequiredChecks{RequiredChecks::Source::rulesets, std::move(contexts)};
    }
  }

  if (!declared_checks.empty()) {
    return RequiredChecks{RequiredChecks::Source::repo_declared, declared_checks};
  }
  return RequiredChecks{RequiredChecks::Source::head_check_runs, {}};
}

auto extract_workflow_job_names(std::string_view yaml_text) -> std::vector<std::string> {
  std::vector<std::string> names;
  bool in_jobs = false;
  std::optional<std::size_t> job_indent;
  std::optional<std::size_t> job_prop_indent;
  bool in_job_steps = false;

  for (auto const &raw_line : util::split_lines(yaml_text)) {
    std::string_view no_comment = strip_yaml_comment(raw_line);
    if (util::trim(no_comment).empty()) {
      continue;
    }
    std::size_t const indent = leading_spaces(no_comment);
    std::string_view trimmed = util::trim(no_comment);

    if (indent == 0) {
      in_jobs = (trimmed == "jobs:");
      job_indent.reset();
      job_prop_indent.reset();
      in_job_steps = false;
      continue;
    }
    if (!in_jobs) {
      continue;
    }
    if (!job_indent.has_value()) {
      if (trimmed.front() == '-') {
        continue;
      }
      job_indent = indent;
    }
    if (indent < *job_indent) {
      in_jobs = false;
      job_indent.reset();
      job_prop_indent.reset();
      in_job_steps = false;
      continue;
    }
    if (indent == *job_indent && trimmed.back() == ':' && trimmed.front() != '-') {
      auto key = util::trim(trimmed.substr(0, trimmed.size() - 1));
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
        job_prop_indent.reset();
        in_job_steps = false;
      }
      continue;
    }
    if (indent > *job_indent) {
      if (!job_prop_indent.has_value() || indent < *job_prop_indent) {
        job_prop_indent = indent;
        in_job_steps = false;
      }
      if (indent == *job_prop_indent) {
        if (trimmed.starts_with("steps:")) {
          in_job_steps = true;
        } else {
          in_job_steps = false;
          if (trimmed.starts_with("name:")) {
            auto val = strip_yaml_quotes(trimmed.substr(5));
            if (!val.empty()) {
              names.emplace_back(val);
            }
          }
        }
      } else if (in_job_steps) {
        continue;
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
  if (util::trim(*out).empty()) {
    return err(ExitCode::api_unavailable, "empty JSON from actions/workflows");
  }
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::vector<detail::GhWorkflowsPageJson> pages;
  if (glz::read<kOpts>(pages, *out)) {
    detail::GhWorkflowsPageJson single;
    if (glz::read<kOpts>(single, *out) || !single.workflows.has_value()) {
      return err(ExitCode::api_unavailable, "invalid JSON from actions/workflows");
    }
    pages.push_back(std::move(single));
  }
  for (auto const &page : pages) {
    if (!page.workflows.has_value()) {
      return err(ExitCode::api_unavailable, "missing workflows array from actions/workflows");
    }
  }

  std::vector<std::string> blockers;
  for (auto const &page : pages) {
    for (auto const &wf : *page.workflows) {
      if (wf.state != "disabled_manually" && wf.state != "disabled_inactivity") {
        continue;
      }
      auto yaml_res = git.show_file_at_commit_checked(head_sha, wf.path);
      if (!yaml_res.has_value()) {
        return std::unexpected(yaml_res.error());
      }
      auto jobs = extract_workflow_job_names(yaml_res->value_or(std::string{}));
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

auto GitHubClient::fetch_check_runs(std::string_view repo, std::string_view head_sha,
                                    bool with_replaced) const -> Result<std::vector<CheckRun>> {
  auto out = gh_retry({"api", "--paginate", "--slurp",
                       "repos/" + std::string(repo) + "/commits/" + std::string(head_sha)
                         + "/check-runs?per_page=100" + (with_replaced ? "&filter=all" : "")});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  if (util::trim(*out).empty()) {
    return err(ExitCode::api_unavailable, "empty JSON from check-runs");
  }
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::vector<detail::GhCheckRunsPageJson> pages;
  if (glz::read<kOpts>(pages, *out)) {
    detail::GhCheckRunsPageJson single;
    if (glz::read<kOpts>(single, *out) || !single.check_runs.has_value()) {
      return err(ExitCode::api_unavailable, "invalid JSON from check-runs");
    }
    pages.push_back(std::move(single));
  }
  for (auto const &page : pages) {
    if (!page.check_runs.has_value()) {
      return err(ExitCode::api_unavailable, "missing check_runs array from check-runs");
    }
  }
  std::vector<CheckRun> runs;
  for (auto const &page : pages) {
    for (auto const &cr : *page.check_runs) {
      runs.push_back(CheckRun{cr.name,
                              cr.status,
                              cr.conclusion.value_or(""),
                              cr.id,
                              cr.app && cr.app->slug == "github-actions",
                              cr.check_suite ? cr.check_suite->id : 0,
                              0,
                              {}});
    }
  }
  // A check run names its suite but not its workflow. Without the answer each suite counts alone.
  std::map<std::string_view, std::int64_t> suites;
  if (std::ranges::any_of(runs, [&](CheckRun const &run) {
        return suites.try_emplace(run.name, run.suite).first->second != run.suite;
      })) {
    auto const listed =
      gh_retry({"api", "--paginate", "--slurp",
                "repos/" + std::string(repo)
                  + "/actions/runs?per_page=100&head_sha=" + std::string(head_sha)});
    std::vector<detail::WorkflowRunsPage> workflows;
    if (listed && !glz::read<kOpts>(workflows, *listed)) {
      for (auto const &from : workflows
                                | std::views::transform(&detail::WorkflowRunsPage::workflow_runs)
                                | std::views::join) {
        for (auto &run : runs) {
          if (run.suite == from.check_suite_id) {
            run.workflow = from.workflow_id;
            run.workflow_path = from.path;
          }
        }
      }
    }
  }
  return runs;
}

auto GitHubClient::docs_only_verdict(std::string_view repo, std::string_view head_sha,
                                     CheckRun const &check) const -> DocsOnlyVerdict {
  if (!check.github_actions) {
    return DocsOnlyVerdict::failed;
  }
  if (check.id <= 0) {
    return DocsOnlyVerdict::pending;
  }
  auto const actions = "repos/" + std::string(repo) + "/actions/";
  // The job lookup supplies the identifiers needed to read the workflow attempt.
  auto job_json = gh_once({"api", actions + "jobs/" + std::to_string(check.id)});
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  detail::ActionsJob job;
  if (!job_json || glz::read<kOpts>(job, *job_json) || job.run_id <= 0 || job.run_attempt <= 0) {
    return DocsOnlyVerdict::pending;
  }
  auto const run = std::to_string(job.run_id);
  auto const attempt = std::to_string(job.run_attempt);
  auto const attempt_path = actions + "runs/" + run + "/attempts/" + attempt;
  auto attempt_json = gh_once({"api", attempt_path});
  detail::ActionsAttempt workflow;
  if (!attempt_json || glz::read<kOpts>(workflow, *attempt_json) || workflow.status != "completed"
      || !workflow.conclusion || workflow.conclusion->empty() || workflow.id != job.run_id
      || workflow.run_attempt != job.run_attempt || workflow.head_sha != head_sha) {
    return DocsOnlyVerdict::pending;
  }
  if (check.status != "completed" || job.status != check.status || job.id != check.id
      || job.name != check.name || job.head_sha != head_sha || check.conclusion != "skipped"
      || job.conclusion != check.conclusion) {
    return DocsOnlyVerdict::pending;
  }
  auto jobs = gh_once({"api", "--paginate", "--slurp", attempt_path + "/jobs?per_page=100"});
  std::vector<detail::ActionsJobsPage> pages;
  if (!jobs || glz::read<kOpts>(pages, *jobs)) {
    return DocsOnlyVerdict::pending;
  }
  bool matched_job = false;
  detail::ActionsJob const *changes = nullptr;
  for (auto const &page : pages) {
    for (auto const &candidate : page.jobs) {
      if (candidate.id <= 0 || candidate.run_id != job.run_id
          || candidate.run_attempt != job.run_attempt || candidate.head_sha != head_sha
          || candidate.status != "completed" || !candidate.conclusion
          || candidate.conclusion->empty()) {
        return DocsOnlyVerdict::pending;
      }
      if (candidate.id == check.id) {
        if (matched_job || candidate.name != check.name || candidate.conclusion != job.conclusion) {
          return DocsOnlyVerdict::pending;
        }
        matched_job = true;
      }
      if (candidate.name == "Changes") {
        if (changes != nullptr) {
          return DocsOnlyVerdict::pending;
        }
        changes = &candidate;
      }
    }
  }
  if (!matched_job || changes == nullptr) {
    return DocsOnlyVerdict::pending;
  }
  if (changes->conclusion != "success") {
    return DocsOnlyVerdict::failed;
  }
  auto const changes_id = changes->id;
  auto logs = gh_once({"run", "view", run, "--repo", std::string(repo), "--attempt", attempt,
                       "--job", std::to_string(changes_id), "--log"});
  if (!logs || logs->empty()) {
    return DocsOnlyVerdict::pending;
  }
  // The Changes job echoes its classifier output as one timestamped, standalone record.
  bool found = false;
  for (auto const &raw : util::split_lines(*logs)) {
    std::string_view line(raw);
    constexpr std::string_view classifier = "Changes\tClassify changed paths\t";
    if (!line.starts_with(classifier)) {
      continue;
    }
    line.remove_prefix(classifier.size());
    auto const space = line.find(' ');
    if (space == std::string_view::npos) {
      continue;
    }
    auto const record = line.substr(space + 1);
    if (!record.starts_with("docs_only=")) {
      continue;
    }
    auto const timestamp = line.substr(0, space);
    if (found || record != "docs_only=true" || !timestamp.ends_with("Z")
        || !parse_iso8601_utc_ns(timestamp)) {
      return DocsOnlyVerdict::failed;
    }
    found = true;
  }
  return found ? DocsOnlyVerdict::passed : DocsOnlyVerdict::failed;
}

auto GitHubClient::note_check_refusal(ProcessResult const &res, std::ostream *log) const -> bool {
  if (check_events_refused_ || !res.stderr_str.contains("Unsupported event types")) {
    return false;
  }
  check_events_refused_ = true;
  if (log != nullptr) {
    *log << "pr:ship: GitHub refused the check event, so CI finishing cannot wake the wait; "
            "re-reading at least every "
         << kRefusedCheckWait.count() << "s. gh said:\n"
         << util::redact_secrets(util::trim(res.stderr_str)) << '\n';
  }
  return true;
}

auto GitHubClient::listen_pr_events(std::string_view pr_url, std::string_view timeout,
                                    std::ostream *log) const -> int {
  auto const asked = parse_duration_seconds(timeout);
  auto listen = [&](std::string_view types, std::string const &limit) {
    ProcessSpec spec;
    spec.argv = {
      executable_,        "event",     "listen", "--resource", std::string(pr_url), "--event",
      std::string(types), "--timeout", limit};
    spec.cwd = cwd_;
    if (auto dur = parse_duration_seconds(limit); dur.has_value()) {
      // A stalled listener must not stretch the short re-read interval by much.
      spec.timeout = *dur + std::chrono::seconds{check_events_refused_ ? 10 : 30};
    }
    return runner_.run(spec);
  };
  auto report = [&](ProcessResult const &res) {
    if (res.exit_code != 0 && res.exit_code != 8 && log != nullptr && !res.stderr_str.empty()) {
      *log << "pr:ship: gh said: " << util::redact_secrets(util::trim(res.stderr_str)) << '\n';
    }
  };

  if (!check_events_refused_) {
    auto const res = listen(kPrEventTypes, std::string(timeout));
    if (!note_check_refusal(res, log)) {
      report(res);
      return res.exit_code;
    }
  }
  auto const limit = asked.has_value() ? std::min(*asked, kRefusedCheckWait) : kRefusedCheckWait;
  auto const res = listen(kPrNoCheckEventTypes, std::to_string(limit.count()) + "s");
  report(res);
  return res.exit_code;
}

auto GitHubClient::fetch_bot_comments(std::string_view repo, int pr_number) const
  -> Result<std::vector<BotComment>> {
  std::vector<BotComment> bots;
  // Inline review comments, then conversation (issue) comments such as the
  // "Advisory OpenAI review" posted by github-actions[bot].
  for (bool const issue_comments : {false, true}) {
    auto out = gh_once({"api", "--paginate", "--slurp",
                        "repos/" + std::string(repo) + (issue_comments ? "/issues/" : "/pulls/")
                          + std::to_string(pr_number) + "/comments?per_page=100"});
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
        b.issue_comment = issue_comments;
        bots.push_back(std::move(b));
      }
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
