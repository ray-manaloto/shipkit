#include "shipkit/git.hpp"

#include <charconv>
#include <string>
#include <utility>
#include <vector>

#include "shipkit/util.hpp"

namespace shipkit {
namespace {

auto git_unset_env() -> std::vector<std::string> {
  return {
    "GIT_DIR",
    "GIT_WORK_TREE",
    "GIT_INDEX_FILE",
    "GIT_COMMON_DIR",
    "GIT_PREFIX",
    "GIT_OBJECT_DIRECTORY",
    "GIT_ALTERNATE_OBJECT_DIRECTORIES",
  };
}

auto git_set_env() -> std::vector<std::pair<std::string, std::string>> {
  return {
    {"GIT_OPTIONAL_LOCKS", "0"},
    {"LC_ALL", "C"},
    {"GIT_TERMINAL_PROMPT", "0"},
  };
}

} // namespace

GitClient::GitClient(ProcessRunner &runner, std::filesystem::path repo_path,
                     std::optional<std::chrono::steady_clock::time_point> deadline)
  : runner_(runner), repo_path_(std::move(repo_path)), deadline_(deadline) {}

void GitClient::set_deadline(
  std::optional<std::chrono::steady_clock::time_point> deadline) noexcept {
  deadline_ = deadline;
}

auto GitClient::run_raw(std::vector<std::string> args, std::string stdin_data,
                        std::optional<std::filesystem::path> override_cwd) const -> ProcessResult {
  if (deadline_.has_value()) {
    auto const now = std::chrono::steady_clock::now();
    if (now >= *deadline_) {
      ProcessResult timed_out;
      timed_out.exit_code = 124;
      timed_out.stderr_str = "TimeoutError: time budget used up";
      timed_out.timed_out = true;
      return timed_out;
    }
  }
  std::vector<std::string> argv;
  argv.reserve(args.size() + 3);
  argv.emplace_back("git");
  auto const target = override_cwd.value_or(repo_path_);
  if (!target.empty()) {
    argv.emplace_back("-C");
    argv.emplace_back(target.string());
  }
  for (auto &arg : args) {
    argv.push_back(std::move(arg));
  }
  ProcessSpec spec;
  spec.argv = std::move(argv);
  spec.stdin_data = std::move(stdin_data);
  spec.unset_env = git_unset_env();
  spec.set_env = git_set_env();
  if (deadline_.has_value()) {
    auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
      *deadline_ - std::chrono::steady_clock::now());
    if (rem.count() <= 0) {
      rem = std::chrono::milliseconds{1};
    }
    spec.timeout = rem;
  }
  return runner_.run(spec);
}

auto GitClient::git(std::vector<std::string> args, std::string stdin_data,
                    std::optional<std::filesystem::path> override_cwd) const
  -> Result<std::string> {
  auto joined_args = util::join(args, " ");
  auto res = run_raw(std::move(args), std::move(stdin_data), std::move(override_cwd));
  if (res.timed_out) {
    return err(ExitCode::timeout, "TimeoutError: time budget used up");
  }
  if (res.exit_code != 0) {
    std::string detail = res.stderr_str.empty() ? ("exit " + std::to_string(res.exit_code))
                                                : std::string(util::trim(res.stderr_str));
    return err(ExitCode::refused, "git " + joined_args + ": " + detail);
  }
  return std::string(util::trim(res.stdout_str));
}

auto GitClient::ok(std::vector<std::string> args,
                   std::optional<std::filesystem::path> override_cwd) const -> bool {
  return run_raw(std::move(args), {}, std::move(override_cwd)).exit_code == 0;
}

auto GitClient::toplevel() const -> Result<std::filesystem::path> {
  auto out = git({"rev-parse", "--show-toplevel"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return std::filesystem::path(*out);
}

auto GitClient::common_dir() const -> Result<std::filesystem::path> {
  auto out = git({"rev-parse", "--path-format=absolute", "--git-common-dir"});
  if (out.has_value()) {
    return util::normalize_path(std::filesystem::path(*out));
  }
  auto rel = git({"rev-parse", "--git-common-dir"});
  if (!rel.has_value()) {
    return std::unexpected(rel.error());
  }
  std::filesystem::path p(*rel);
  if (p.is_relative()) {
    auto top = toplevel();
    if (!top.has_value()) {
      return std::unexpected(top.error());
    }
    p = *top / p;
  }
  return util::normalize_path(p);
}

auto GitClient::main_root() const -> Result<std::filesystem::path> {
  auto cd = common_dir();
  if (!cd.has_value()) {
    return std::unexpected(cd.error());
  }
  return util::normalize_path(cd->parent_path());
}

auto GitClient::current_branch() const -> Result<std::string> {
  return git({"rev-parse", "--abbrev-ref", "HEAD"});
}

auto GitClient::head_sha() const -> Result<std::string> { return git({"rev-parse", "HEAD"}); }

auto GitClient::status_porcelain(bool include_untracked) const -> Result<std::string> {
  return git({"status", "--porcelain",
              include_untracked ? "--untracked-files=normal" : "--untracked-files=no"});
}

auto GitClient::list_worktrees() const -> Result<std::vector<WorktreeEntry>> {
  auto out = git({"worktree", "list", "--porcelain"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  auto lines = util::split_lines(*out);
  lines.emplace_back();
  std::vector<WorktreeEntry> entries;
  std::optional<WorktreeEntry> cur;
  for (auto const &line : lines) {
    if (line.empty()) {
      if (cur.has_value()) {
        entries.push_back(std::move(*cur));
        cur.reset();
      }
      continue;
    }
    auto sp = line.find(' ');
    std::string_view key =
      (sp == std::string::npos) ? std::string_view(line) : std::string_view(line).substr(0, sp);
    std::string_view val =
      (sp == std::string::npos) ? std::string_view{} : std::string_view(line).substr(sp + 1);
    if (key == "worktree") {
      cur = WorktreeEntry{};
      cur->path = std::filesystem::path(val);
    } else if (cur.has_value()) {
      if (key == "HEAD") {
        cur->head = std::string(val);
      } else if (key == "branch") {
        std::string_view prefix = "refs/heads/";
        if (val.starts_with(prefix)) {
          val.remove_prefix(prefix.size());
        }
        cur->branch = std::string(val);
      } else if (key == "locked") {
        cur->locked = true;
      } else if (key == "prunable") {
        cur->prunable = true;
      } else if (key == "bare") {
        cur->bare = true;
      }
    }
  }
  return entries;
}

auto GitClient::remotes() const -> Result<std::vector<std::string>> {
  auto out = git({"remote"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  std::vector<std::string> list;
  for (auto const &line : util::split_lines(*out)) {
    auto t = util::trim(line);
    if (!t.empty()) {
      list.emplace_back(t);
    }
  }
  return list;
}

auto GitClient::show_ref_exists(std::string_view ref) const -> bool {
  return ok({"show-ref", "--verify", "--quiet", std::string(ref)});
}

auto GitClient::rev_parse(std::string_view rev) const -> Result<std::string> {
  return git({"rev-parse", "--verify", "--quiet", std::string(rev)});
}

auto GitClient::is_ancestor(std::string_view ancestor, std::string_view descendant) const -> bool {
  return ok({"merge-base", "--is-ancestor", std::string(ancestor), std::string(descendant)});
}

auto GitClient::merge_base(std::string_view a, std::string_view b) const
  -> std::optional<std::string> {
  auto res = run_raw({"merge-base", std::string(a), std::string(b)});
  if (res.exit_code != 0) {
    return std::nullopt;
  }
  auto trimmed = util::trim(res.stdout_str);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  return std::string(trimmed);
}

auto GitClient::merge_base_octopus(std::vector<std::string> const &refs) const
  -> std::optional<std::string> {
  if (refs.empty()) {
    return std::nullopt;
  }
  if (refs.size() == 1) {
    return refs[0];
  }
  std::vector<std::string> args{"merge-base", "--octopus"};
  args.insert(args.end(), refs.begin(), refs.end());
  auto res = run_raw(std::move(args));
  if (res.exit_code != 0) {
    return std::nullopt;
  }
  auto trimmed = util::trim(res.stdout_str);
  return trimmed.empty() ? std::nullopt : std::optional<std::string>(trimmed);
}

auto GitClient::rev_list_first_parent(std::string_view ref) const
  -> Result<std::vector<std::string>> {
  auto out = git({"rev-list", "--first-parent", std::string(ref)});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  std::vector<std::string> shas;
  for (auto const &line : util::split_lines(*out)) {
    auto t = util::trim(line);
    if (!t.empty()) {
      shas.emplace_back(t);
    }
  }
  return shas;
}

auto GitClient::rev_list_count(std::vector<std::string> args) const -> Result<std::int64_t> {
  std::vector<std::string> full{"rev-list", "--count"};
  full.insert(full.end(), args.begin(), args.end());
  auto out = git(std::move(full));
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  std::int64_t val = 0;
  auto [ptr, ec] = std::from_chars(out->data(), out->data() + out->size(), val);
  if (ec != std::errc{}) {
    return err(ExitCode::refused, "invalid rev-list count: " + *out);
  }
  return val;
}

auto GitClient::patch_ids(std::string_view diff_bytes) const
  -> Result<std::vector<std::pair<std::string, std::string>>> {
  if (util::trim(diff_bytes).empty()) {
    return std::vector<std::pair<std::string, std::string>>{};
  }
  auto out = git({"patch-id", "--stable"}, std::string(diff_bytes));
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  std::vector<std::pair<std::string, std::string>> pairs;
  for (auto const &line : util::split_lines(*out)) {
    auto sp = line.find(' ');
    if (sp == std::string::npos) {
      continue;
    }
    auto pid = line.substr(0, sp);
    auto commit = line.substr(sp + 1);
    if (!pid.empty()) {
      pairs.emplace_back(std::move(pid), std::move(commit));
    }
  }
  return pairs;
}

auto GitClient::for_each_branch() const -> Result<std::vector<BranchRef>> {
  auto out = git(
    {"for-each-ref",
     "--format=%(refname)%00%(objectname)%00%(upstream:short)%00%(upstream:track)%00%(committerdate:unix)",
     "refs/heads"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  std::vector<BranchRef> refs;
  for (auto const &line : util::split_lines(*out)) {
    if (line.empty()) {
      continue;
    }
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos <= line.size()) {
      auto nul = line.find('\0', pos);
      if (nul == std::string::npos) {
        parts.emplace_back(std::string_view(line).substr(pos));
        break;
      }
      parts.emplace_back(std::string_view(line).substr(pos, nul - pos));
      pos = nul + 1;
    }
    if (parts.size() < 5) {
      continue;
    }
    BranchRef b;
    std::string_view name = parts[0];
    if (name.starts_with("refs/heads/")) {
      name.remove_prefix(std::string_view("refs/heads/").size());
    }
    b.name = std::string(name);
    b.tip = std::string(parts[1]);
    b.upstream = std::string(parts[2]);
    b.track = std::string(parts[3]);
    std::int64_t when = 0;
    if (!parts[4].empty()) {
      (void)std::from_chars(parts[4].data(), parts[4].data() + parts[4].size(), when);
    }
    b.committer_unix = when;
    refs.push_back(std::move(b));
  }
  return refs;
}

auto GitClient::show_commit_unix(std::string_view rev) const -> Result<std::int64_t> {
  auto out = git({"show", "-s", "--format=%ct", std::string(rev)});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  std::int64_t when = 0;
  if (!out->empty()) {
    (void)std::from_chars(out->data(), out->data() + out->size(), when);
  }
  return when;
}

auto GitClient::show_file_at_commit(std::string_view rev, std::string_view path) const
  -> std::optional<std::string> {
  auto res = run_raw({"show", std::string(rev) + ":" + std::string(path)});
  if (res.exit_code != 0) {
    return std::nullopt;
  }
  return res.stdout_str;
}

auto GitClient::log_oneline(std::string_view range) const -> Result<std::string> {
  return git({"log", "--oneline", std::string(range)});
}

auto GitClient::pull_ff_only(std::string_view remote, std::string_view branch) const
  -> Result<void> {
  auto out = git({"-c", "core.hooksPath=/dev/null", "pull", "-q", "--ff-only", std::string(remote),
                  std::string(branch)});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return {};
}

auto GitClient::push_head(std::string_view remote, std::string_view branch) const -> Result<void> {
  auto res = run_raw({"push", std::string(remote), "HEAD:refs/heads/" + std::string(branch)});
  if (res.exit_code != 0) {
    return err(ExitCode::refused, "git push failed: "
                                    + util::truncate_for_error(
                                      res.stderr_str.empty() ? res.stdout_str : res.stderr_str));
  }
  return {};
}

auto GitClient::worktree_add(std::filesystem::path const &wt_dir, std::string_view branch,
                             std::optional<std::string_view> new_branch_base) const
  -> Result<void> {
  std::vector<std::string> args{"worktree", "add"};
  if (new_branch_base.has_value()) {
    args.emplace_back("-b");
    args.emplace_back(branch);
    args.emplace_back(wt_dir.string());
    args.emplace_back(*new_branch_base);
  } else {
    args.emplace_back(wt_dir.string());
    args.emplace_back(branch);
  }
  auto out = git(std::move(args));
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return {};
}

auto GitClient::worktree_remove(std::filesystem::path const &wt_dir, bool force) const
  -> Result<void> {
  std::vector<std::string> args{"worktree", "remove"};
  if (force) {
    args.emplace_back("--force");
  }
  args.emplace_back(wt_dir.string());
  auto out = git(std::move(args));
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return {};
}

auto GitClient::branch_delete(std::string_view branch, bool force) const -> Result<void> {
  auto out = git({"branch", force ? "-D" : "-d", std::string(branch)});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return {};
}

auto GitClient::update_ref_delete(std::string_view ref, std::string_view old_val) const
  -> Result<void> {
  auto out = git({"update-ref", "-d", std::string(ref), std::string(old_val)});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return {};
}

void GitClient::config_remove_section(std::string_view section) const {
  (void)run_raw({"config", "--remove-section", std::string(section)});
}

} // namespace shipkit
