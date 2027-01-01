#include "shipkit/git.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <glaze/glaze.hpp>
#include <ranges>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "shipkit/util.hpp"
#include "shipkit/herdr_tidy.hpp"

namespace shipkit {
namespace detail {

// The fields of a GIT_TRACE2_EVENT line that identify a hook and its exit code.
struct GitTraceEvent {
  std::string event;
  std::string sid;
  std::string child_class;
  std::string hook_name;
  int child_id = -1;
  int code = 0;
};

} // namespace detail

namespace {

// The exit code of a pre-push hook that failed in the traced push, if one did. Only the first
// process's events count: hooks and a local remote append their own git runs to the same file.
auto failed_pre_push_hook(std::string const &trace) -> std::optional<int> {
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::string top;
  std::set<int> hooks;
  for (auto const &line : util::split_lines(trace)) {
    detail::GitTraceEvent event;
    if (glz::read<kOpts>(event, line)) {
      continue;
    }
    if (top.empty()) {
      top = event.sid;
    }
    if (event.sid != top) {
      continue;
    }
    if (event.event == "child_start" && event.child_class == "hook"
        && event.hook_name == "pre-push") {
      hooks.insert(event.child_id);
    } else if (event.event == "child_exit" && event.code != 0 && hooks.contains(event.child_id)) {
      return event.code;
    }
  }
  return std::nullopt;
}

// Who stopped a failed push.
struct PushRefusal {
  std::string reason;
  // Only a remote rejection is known to carry no local hook's failure output.
  bool by_remote = false;
};

auto push_refusal(std::string const &trace, std::string_view stderr_text) -> PushRefusal {
  if (auto code = failed_pre_push_hook(trace); code.has_value()) {
    return {"a local pre-push hook failed (exit " + std::to_string(*code) + "); nothing was sent"};
  }
  if (stderr_text.contains("[remote rejected]")) {
    return {"the remote refused the update", !trace.empty()};
  }
  if (stderr_text.contains("[rejected]")) {
    return {"git refused the update before sending it; see the reason below"};
  }
  if (trace.empty()) {
    return {"no ref was rejected, and there is no trace to show whether a hook failed"};
  }
  return {"no pre-push hook failed and no ref was rejected; check the connection and credentials"};
}

// The last lines of a failed push, each cut short, for a terminal or a transcript.
auto output_tail(std::string_view text) -> std::string {
  constexpr std::size_t kLines = 20;
  constexpr std::size_t kWidth = 500;
  auto const lines = util::split_lines(text);
  std::string out;
  for (std::size_t i = lines.size() > kLines ? lines.size() - kLines : 0; i < lines.size(); ++i) {
    auto cut = std::min(lines[i].size(), kWidth);
    // Back up over UTF-8 continuation bytes so the cut never splits a character.
    while (cut < lines[i].size() && cut > 0
           && (static_cast<unsigned char>(lines[i][cut]) & 0xC0U) == 0x80U) {
      --cut;
    }
    out += "\n" + lines[i].substr(0, cut);
  }
  return out;
}

// Writes the whole output where only its owner can read it, under the user's state directory.
auto save_push_output(std::string_view text) -> std::optional<std::string> {
  std::filesystem::path base;
  if (auto xdg = util::getenv_opt("XDG_STATE_HOME");
      xdg.has_value() && std::filesystem::path(*xdg).is_absolute()) {
    base = *xdg;
  } else if (auto home = util::getenv_opt("HOME"); home.has_value()) {
    base = std::filesystem::path(*home) / ".local" / "state";
  } else {
    return std::nullopt;
  }
  auto const dir = base / "shipkit" / "push";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    return std::nullopt;
  }
  auto name = (dir / "failed-XXXXXX").string();
  int const fd = ::mkstemp(name.data()); // mode 0600
  if (fd < 0) {
    return std::nullopt;
  }
  bool ok = true;
  while (ok && !text.empty()) {
    auto const n = ::write(fd, text.data(), text.size());
    ok = n > 0;
    if (ok) {
      text.remove_prefix(static_cast<std::size_t>(n));
    }
  }
  ok = ::close(fd) == 0 && ok;
  if (!ok) {
    std::filesystem::remove(name, ec);
    return std::nullopt;
  }
  return name;
}

// An empty temporary file for git to append its trace to; removed with the object.
struct TraceFile {
  std::string path;

  TraceFile() {
    std::error_code ec;
    auto name = (std::filesystem::temp_directory_path(ec) / "shipkit-push-XXXXXX").string();
    if (ec) {
      return;
    }
    if (int const fd = ::mkstemp(name.data()); fd >= 0) {
      ::close(fd);
      path = std::move(name);
    }
  }
  TraceFile(TraceFile const &) = delete;
  auto operator=(TraceFile const &) -> TraceFile & = delete;
  ~TraceFile() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
  }

  [[nodiscard]] auto read() const -> std::string {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  }
};

auto git_unset_env() -> std::vector<std::string> {
  return {
    "GIT_DIR",
    "GIT_WORK_TREE",
    "GIT_IMPLICIT_WORK_TREE",
    "GIT_INDEX_FILE",
    "GIT_COMMON_DIR",
    "GIT_PREFIX",
    "GIT_OBJECT_DIRECTORY",
    "GIT_ALTERNATE_OBJECT_DIRECTORIES",
    "GIT_CONFIG",
    "GIT_CONFIG_PARAMETERS",
    "GIT_CONFIG_COUNT",
    "GIT_GRAFT_FILE",
    "GIT_SHALLOW_FILE",
    "GIT_NO_REPLACE_OBJECTS",
    "GIT_REPLACE_REF_BASE",
    "GIT_QUARANTINE_PATH",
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
                        std::optional<std::filesystem::path> override_cwd,
                        std::vector<std::pair<std::string, std::string>> const &extra_env) const
  -> ProcessResult {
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
  spec.set_env.insert(spec.set_env.end(), extra_env.begin(), extra_env.end());
  if (deadline_.has_value()) {
    auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
      *deadline_ - std::chrono::steady_clock::now());
    if (rem.count() <= 0) {
      ProcessResult timed_out;
      timed_out.exit_code = 124;
      timed_out.stderr_str = "TimeoutError: time budget used up";
      timed_out.timed_out = true;
      return timed_out;
    }
    spec.timeout = rem;
  }
  return runner_.run(spec);
}

auto GitClient::git(std::vector<std::string> args, std::string stdin_data,
                    std::optional<std::filesystem::path> override_cwd) const
  -> Result<std::string> {
  auto joined_args = util::redact_secrets(util::join(args, " "));
  auto res = run_raw(std::move(args), std::move(stdin_data), std::move(override_cwd));
  if (res.timed_out) {
    return err(ExitCode::timeout, "TimeoutError: time budget used up");
  }
  if (res.exit_code != 0) {
    std::string detail = res.stderr_str.empty() ? ("exit " + std::to_string(res.exit_code))
                                                : util::redact_secrets(util::trim(res.stderr_str));
    return err(ExitCode::refused, "git " + joined_args + ": " + detail);
  }
  return std::string(util::trim(res.stdout_str));
}

auto GitClient::ok(std::vector<std::string> args,
                   std::optional<std::filesystem::path> override_cwd) const -> bool {
  return ok_checked(std::move(args), std::move(override_cwd)).value_or(false);
}

auto GitClient::ok_checked(std::vector<std::string> args,
                           std::optional<std::filesystem::path> override_cwd) const
  -> Result<bool> {
  auto res = run_raw(std::move(args), {}, std::move(override_cwd));
  if (res.timed_out) {
    return err(ExitCode::timeout, "TimeoutError: time budget used up");
  }
  return res.exit_code == 0;
}

auto GitClient::toplevel() const -> Result<std::filesystem::path> {
  auto out = git({"rev-parse", "--show-toplevel"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return util::normalize_path(std::filesystem::path(*out));
}

auto GitClient::common_dir() const -> Result<std::filesystem::path> {
  auto out = git({"rev-parse", "--path-format=absolute", "--git-common-dir"});
  if (out.has_value()) {
    return util::normalize_path(std::filesystem::path(*out));
  }
  if (out.error().code == ExitCode::timeout) {
    return std::unexpected(out.error());
  }
  auto rel = git({"rev-parse", "--git-common-dir"});
  if (!rel.has_value()) {
    return std::unexpected(rel.error());
  }
  std::filesystem::path p(*rel);
  if (p.is_relative()) {
    std::error_code ec;
    auto base = repo_path_.empty() ? std::filesystem::current_path(ec) : repo_path_;
    if (ec) {
      return std::unexpected(
        err(ExitCode::refused, "cannot resolve repository working directory").error());
    }
    p = base / p;
  }
  return util::normalize_path(p);
}

auto GitClient::main_root() const -> Result<std::filesystem::path> {
  auto trees = list_worktrees();
  if (trees.has_value() && !trees->empty()) {
    return util::normalize_path(trees->front().path);
  }
  if (!trees.has_value() && trees.error().code == ExitCode::timeout) {
    return std::unexpected(trees.error());
  }
  auto cd = common_dir();
  if (!cd.has_value()) {
    return std::unexpected(cd.error());
  }
  if (cd->filename() == ".git") {
    return util::normalize_path(cd->parent_path());
  }
  return *cd;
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
  return show_ref_exists_checked(ref).value_or(false);
}

auto GitClient::show_ref_exists_checked(std::string_view ref) const -> Result<bool> {
  return ok_checked({"show-ref", "--verify", "--quiet", std::string(ref)});
}

auto GitClient::rev_parse(std::string_view rev) const -> Result<std::string> {
  return git({"rev-parse", "--verify", "--quiet", std::string(rev)});
}

auto GitClient::is_ancestor(std::string_view ancestor, std::string_view descendant) const -> bool {
  return is_ancestor_checked(ancestor, descendant).value_or(false);
}

auto GitClient::is_ancestor_checked(std::string_view ancestor, std::string_view descendant) const
  -> Result<bool> {
  return ok_checked(
    {"merge-base", "--is-ancestor", std::string(ancestor), std::string(descendant)});
}

auto GitClient::merge_base(std::string_view a, std::string_view b) const
  -> std::optional<std::string> {
  return merge_base_checked(a, b).value_or(std::nullopt);
}

auto GitClient::merge_base_checked(std::string_view a, std::string_view b) const
  -> Result<std::optional<std::string>> {
  auto res = run_raw({"merge-base", std::string(a), std::string(b)});
  if (res.timed_out) {
    return err(ExitCode::timeout, "TimeoutError: time budget used up");
  }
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
  return merge_base_octopus_checked(refs).value_or(std::nullopt);
}

auto GitClient::merge_base_octopus_checked(std::vector<std::string> const &refs) const
  -> Result<std::optional<std::string>> {
  if (refs.empty()) {
    return std::nullopt;
  }
  if (refs.size() == 1) {
    return refs[0];
  }
  std::vector<std::string> args{"merge-base", "--octopus"};
  args.insert(args.end(), refs.begin(), refs.end());
  auto res = run_raw(std::move(args));
  if (res.timed_out) {
    return err(ExitCode::timeout, "TimeoutError: time budget used up");
  }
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
  if (ec != std::errc{} || ptr != out->data() + out->size()) {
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
  return show_file_at_commit_checked(rev, path).value_or(std::nullopt);
}

auto GitClient::show_file_at_commit_checked(std::string_view rev, std::string_view path) const
  -> Result<std::optional<std::string>> {
  auto res = run_raw({"show", std::string(rev) + ":" + std::string(path)});
  if (res.timed_out) {
    return err(ExitCode::timeout, "TimeoutError: time budget used up");
  }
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

auto GitClient::fetch_ff_only(std::string_view remote, std::string_view branch) const
  -> Result<void> {
  auto const ref = "refs/heads/" + std::string(branch);
  if (auto valid = git({"check-ref-format", ref}); !valid) {
    return std::unexpected(valid.error());
  }
  // No force prefix. Git refuses non-fast-forwards and checked-out branches. Explicit
  // destinations also refresh the tracking ref in clones with a narrow fetch refspec.
  auto fetched = git({"-c", "core.hooksPath=/dev/null", "fetch", "-q", "--atomic", "--no-tags",
                      "--no-recurse-submodules", "--no-write-fetch-head",
                      "--refmap=", std::string(remote), ref + ":" + ref,
                      ref + ":refs/remotes/" + std::string(remote) + "/" + std::string(branch)});
  if (!fetched) {
    return std::unexpected(fetched.error());
  }
  return {};
}

auto GitClient::push_head(std::string_view remote, std::string_view branch) const -> Result<void> {
  // Traced through the environment, not arguments: callers may match the exact push command.
  TraceFile const trace;
  std::vector<std::pair<std::string, std::string>> env;
  // A caller's own trace destination wins; the failure then says less about hooks.
  if (!trace.path.empty() && !util::getenv_opt("GIT_TRACE2_EVENT").has_value()) {
    env.emplace_back("GIT_TRACE2_EVENT", trace.path);
  }
  auto res = run_raw({"push", std::string(remote), "HEAD:refs/heads/" + std::string(branch)}, {},
                     std::nullopt, env);
  if (res.timed_out) {
    return err(ExitCode::timeout, "git push timed out");
  }
  if (res.exit_code != 0) {
    auto const refusal = push_refusal(trace.read(), res.stderr_str);
    std::string message =
      "git push failed (exit " + std::to_string(res.exit_code) + "): " + refusal.reason;
    // git's own closing lines are on stderr, so it goes last and survives the cut.
    std::string output;
    for (auto const *text : {&res.stdout_str, &res.stderr_str}) {
      if (auto const safe = util::redact_secrets(util::trim(*text)); !safe.empty()) {
        output += output.empty() ? safe : "\n" + safe;
      }
    }
    if (refusal.by_remote) {
      message += "\n" + output;
    } else if (!output.empty()) {
      // A failing local check can print what it found: keep it out of the transcript.
      message += "\nlast lines of the output:" + output_tail(output);
      auto const saved = save_push_output(output + "\n");
      message += saved.has_value() ? "\nfull output (only you can read it): " + *saved
                                   : "\nthe full output could not be saved";
    }
    return err(ExitCode::refused, std::move(message));
  }
  return {};
}

auto GitClient::ls_remote_ref(std::string_view remote, std::string_view ref) const
  -> Result<std::optional<std::string>> {
  auto out = git({"ls-remote", std::string(remote), std::string(ref)});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  std::string const suffix = "\t" + std::string(ref);
  for (auto const &line : util::split_lines(*out)) {
    if (line.size() > suffix.size()
        && line.compare(line.size() - suffix.size(), suffix.size(), suffix) == 0) {
      return line.substr(0, line.size() - suffix.size());
    }
  }
  return std::optional<std::string>{};
}

auto GitClient::worktree_prune() const -> Result<void> {
  auto out = git({"worktree", "prune"});
  if (!out.has_value()) {
    return std::unexpected(out.error());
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

namespace {

// Git itself creates these with O_EXCL, so the file existing is the lock (an aborted git process
// leaves it behind and git refuses until it is removed).
// `path` is relative to the gitdir, so a repository stored under a directory named refs/ or logs/
// is not misread.
auto is_git_exclusive_lock(std::filesystem::path const &path) -> bool {
  static constexpr std::array<std::string_view, 8> names{
    "index.lock",   "HEAD.lock",      "config.lock",     "packed-refs.lock",
    "shallow.lock", "ORIG_HEAD.lock", "MERGE_HEAD.lock", "FETCH_HEAD.lock"};
  auto const name = path.filename().string();
  if (std::ranges::find(names, name) != names.end()) {
    return true;
  }
  return std::ranges::any_of(path.parent_path(), [](auto const &part) {
    return part == "refs" || part == "logs" || part == "modules";
  });
}

// Any other *.lock file is a persistent flock(2) lock file (hk's output.lock, dotfiles-local gate
// locks): the file stays on disk after its holder exits, so only a live flock holder counts.
// hk takes it with Rust's File::lock (flock LOCK_EX) and the gate receipts with fcntl.flock, both
// flock(2). A non-blocking LOCK_EX probe on a read-only descriptor detects either, and is dropped
// at once. A POSIX (fcntl) record lock is probed with F_GETLK, which also names the holder.
struct LockProbe {
  bool held = false;
  bool unverifiable = false;
  std::optional<long> pid;
};

auto probe_flock_holder(std::filesystem::path const &path, ProcessRunner &runner) -> LockProbe {
  struct stat lst{};
  if (::lstat(path.c_str(), &lst) != 0) {
    // A holder's lock file that vanished mid-scan holds nothing.
    return {.unverifiable = errno != ENOENT};
  }
  if (!S_ISREG(lst.st_mode)) {
    return {.unverifiable = true};
  }
  int const fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    return {.unverifiable = errno != ENOENT};
  }
  // The path may have been swapped for a FIFO or device between lstat and open.
  struct stat ost{};
  if (::fstat(fd, &ost) != 0 || !S_ISREG(ost.st_mode)) {
    ::close(fd);
    return {.unverifiable = true};
  }
  LockProbe probe;
  struct flock fl{};
  fl.l_type = F_WRLCK;
  fl.l_whence = SEEK_SET;
  if (::fcntl(fd, F_GETLK, &fl) == 0 && fl.l_type != F_UNLCK) {
    probe.held = true;
    if (fl.l_pid > 0) {
      probe.pid = fl.l_pid;
    }
  }
  if (!probe.held) {
    if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
      (void)::flock(fd, LOCK_UN);
    } else if (errno == EWOULDBLOCK) {
      probe.held = true;
    } else {
      probe.unverifiable = true;
    }
  }
  ::close(fd);
  if (probe.held && !probe.pid) {
    // flock(2) records no owner; ask lsof (best effort) which process has the file open.
    auto res = runner.run(
      {.argv = {"lsof", "-t", "--", path.string()}, .timeout = std::chrono::milliseconds{3000}});
    long value = 0;
    auto const &out = res.stdout_str;
    auto parsed = std::from_chars(out.data(), out.data() + out.size(), value);
    if (res.exit_code == 0 && parsed.ec == std::errc{} && value > 0) {
      probe.pid = value;
    }
  }
  return probe;
}

auto lock_age(std::filesystem::path const &path) -> std::string {
  std::error_code ec;
  auto const mtime = std::filesystem::last_write_time(path, ec);
  if (ec) {
    return "unknown age";
  }
  auto const secs = std::chrono::duration_cast<std::chrono::seconds>(
                      std::filesystem::file_time_type::clock::now() - mtime)
                      .count();
  return std::to_string(secs) + "s old";
}

// `entries` are lines of `ls-files --stage -z` for files with a mark that tells Git not to look for
// edits. Here Git compares them all the same, in an index of our own: it has neither the marks nor
// the file times, so Git reads every file, and the index of the worktree stays as it is.
auto check_hidden_edits(GitClient const &git, std::filesystem::path const &root,
                        std::string const &entries) -> Result<void> {
  if (entries.empty()) {
    return {};
  }
  std::error_code ec;
  util::detail::StagingFolder const folder(std::filesystem::temp_directory_path(ec));
  if (ec || !folder.ready()) {
    return err(ExitCode::refused,
               "cannot look for hidden edits: " + (ec ? ec.message() : folder.ready().error()));
  }
  ProcessResult edited;
  for (auto const &args : std::initializer_list<std::vector<std::string>>{
         {"update-index", "-z", "--index-info"},
         {"update-index", "-q", "--refresh"}, // With -q, a file that differs is no failure.
         // Without -z, Git quotes unusual names, so that each one is a line that can be printed.
         {"diff-files", "--name-only"}}) {
    // ignoreStat would set the mark again. The others can run a hook or write to the Git folder.
    std::vector<std::string> all{"-c", "core.ignoreStat=false", "-c", "core.hooksPath=/dev/null",
                                 "-c", "core.fsmonitor=false",  "-c", "core.splitIndex=false"};
    all.insert(all.end(), args.begin(), args.end());
    edited = git.run_raw(std::move(all), args.back() == "--index-info" ? entries : "", root,
                         {{"GIT_INDEX_FILE", (folder.path() / "index").string()}});
    // diff-files leaves out a file that it cannot look at, and only prints why.
    if (edited.exit_code != 0 || (args.front() == "diff-files" && !edited.stderr_str.empty())) {
      return err(ExitCode::refused, "cannot look for hidden edits in " + root.string() + ": "
                                      + util::truncate_for_error(edited.stderr_str));
    }
  }
  if (edited.stdout_str.empty()) {
    return {};
  }
  auto names = util::split_lines(edited.stdout_str);
  std::size_t const more = names.size() > 3 ? names.size() - 3 : 0;
  names.resize(names.size() - more);
  return err(
    ExitCode::refused,
    root.string() + " has edits that git status does not show, because the files are marked: "
      + util::join(names, ", ") + (more > 0 ? " and " + std::to_string(more) + " more" : "")
      + ". To see them there, run git update-index --no-assume-unchanged <file> or "
        "git update-index --no-skip-worktree <file>");
}

auto preflight_retirement(GitClient const &git, ProcessRunner &runner,
                          std::filesystem::path const &root, bool force, bool saves_plans)
  -> Result<void> {
  auto entries = git.list_worktrees();
  if (!entries || entries->empty()) {
    return err(ExitCode::refused, "cannot list the registered worktrees: "
                                    + (entries ? "git names none" : entries.error().message));
  }
  auto match = std::ranges::find_if(*entries, [&](auto const &entry) {
    return util::normalize_path(entry.path) == util::normalize_path(root);
  });
  std::string const must =
    "target must be a registered, unlocked linked worktree: " + root.string();
  if (match == entries->end() || match == entries->begin() || match->bare) {
    return err(ExitCode::refused, must + " is not registered as one");
  }
  if (match->locked) {
    return err(ExitCode::refused, must
                                    + " is locked. When nobody needs it, run git worktree unlock "
                                    + root.string() + " and try again");
  }
  if (match->prunable) {
    return err(ExitCode::refused,
               must
                 + " has no valid .git file. Keep what you need from the folder, "
                   "delete it and try again");
  }
  auto admin = git.git({"rev-parse", "--absolute-git-dir"}, {}, root);
  auto common = git.common_dir();
  if (!admin || !common || std::filesystem::path(*admin).parent_path() != *common / "worktrees") {
    return err(ExitCode::refused, "cannot verify target worktree administration directory");
  }
  std::error_code ec;
  auto writable = [](auto const &dir) { return access(dir.c_str(), W_OK | X_OK) == 0; };
  for (auto const &tree : {root, std::filesystem::path(*admin)}) {
    if (!writable(tree.parent_path()) || !writable(tree)) {
      return err(ExitCode::refused, "cannot remove directory: " + tree.string());
    }
    for (std::filesystem::recursive_directory_iterator it(tree, ec), end; it != end && !ec;
         it.increment(ec)) {
      auto const &path = it->path();
      if (tree != root && path.filename() == "locked") {
        return err(ExitCode::refused, "Git lock prevents retirement: " + path.string());
      }
      if (tree != root && path.extension() == ".lock") {
        if (is_git_exclusive_lock(path.lexically_relative(tree))) {
          return err(ExitCode::refused, "Git lock prevents retirement: " + path.string() + " ("
                                          + lock_age(path) + ")");
        }
        auto const probe = probe_flock_holder(path, runner);
        if (probe.held || probe.unverifiable) {
          return err(ExitCode::refused,
                     std::string(probe.held ? "Git lock prevents retirement: held by a running "
                                              "process"
                                            : "Git lock prevents retirement: cannot verify holder")
                       + (probe.pid ? " (pid " + std::to_string(*probe.pid) + ")" : "") + ": "
                       + path.string());
        }
      }
      auto status = it->symlink_status(ec);
      if (ec || (std::filesystem::is_directory(status) && !writable(path))) {
        return err(ExitCode::refused, "cannot inspect or remove directory: " + path.string());
      }
    }
    if (ec) {
      return err(ExitCode::refused, "cannot inspect directory before removal: " + ec.message());
    }
  }
  for (auto const *lock : {"index.lock", "config.lock", "packed-refs.lock", "HEAD.lock"}) {
    if (std::filesystem::exists(*common / lock, ec) || ec) {
      return err(ExitCode::refused, "Git lock prevents retirement: "
                                      + (std::filesystem::path(*common) / lock).string());
    }
  }
  if (!force) {
    // Git keeps the stash and the start of such an operation only in this folder.
    for (std::string const state :
         {"MERGE_HEAD", "rebase-merge", "rebase-apply", "CHERRY_PICK_HEAD", "REVERT_HEAD",
          "sequencer", "BISECT_LOG", "MERGE_AUTOSTASH"}) {
      if (std::filesystem::exists(std::filesystem::path(*admin) / state, ec) || ec
          || (state == "MERGE_AUTOSTASH" // With reftable, it is not a file.
              && git.run_raw({"rev-parse", "-q", "--verify", state}, {}, root).exit_code != 1)) {
        return err(ExitCode::refused, root.string() + " is in the middle of a Git operation ("
                                        + state
                                        + "). Finish or abort it, see git status there. git merge "
                                          "--abort ends a merge, --quit one with --squash");
      }
    }
    auto dirty = git.git(
      {"status", "--porcelain", "--untracked-files=all", "--ignore-submodules=none"}, {}, root);
    if (!dirty) {
      return err(ExitCode::refused, "cannot read the Git status of " + root.string());
    }
    if (!dirty->empty()) {
      return err(ExitCode::refused, root.string() + " has modified or untracked files");
    }
    if (std::filesystem::is_directory(std::filesystem::path(*admin) / "modules", ec)) {
      return err(ExitCode::refused, "worktree has a submodule administration directory");
    }
    if (ec && ec != std::errc::no_such_file_or_directory) {
      return err(ExitCode::refused,
                 "cannot inspect submodule administration directory: " + ec.message());
    }
    // With -v, the mark of the file and a space come first.
    auto index = git.git({"ls-files", "-v", "--stage", "-z"}, {}, root);
    if (!index) {
      return std::unexpected(index.error());
    }
    std::string marked;
    for (auto bytes : std::views::split(*index, '\0')) {
      std::string_view entry(bytes.begin(), bytes.end());
      if (entry.empty()) {
        continue; // After the last one.
      }
      auto tab = entry.find('\t');
      if (tab == entry.npos || tab < 2 || tab + 1 == entry.size()) {
        return err(ExitCode::refused, "cannot read a path from the Git index");
      }
      // assume-unchanged is a small letter, skip-worktree an S. Submodules are checked below, and
      // git status shows a merge conflict (a stage other than 0) in any case.
      bool const hides = entry.front() == 'S' || (entry.front() >= 'a' && entry.front() <= 'z');
      entry.remove_prefix(2);
      tab -= 2;
      if (!entry.starts_with("160000 ")) {
        auto const name = entry.substr(tab + 1);
        // Marked files in `.planning` are saved with the plans or refused there. A file that is
        // not there, as in a sparse checkout, holds no edit.
        if (hides && entry.substr(0, tab).ends_with(" 0")
            && !(saves_plans && name.starts_with(".planning/"))
            && std::filesystem::symlink_status(root / name, ec).type()
                 != std::filesystem::file_type::not_found) {
          marked.append(entry).push_back('\0');
        }
        continue;
      }
      if (std::filesystem::exists(root / entry.substr(tab + 1) / ".git", ec) || ec) {
        return err(ExitCode::refused,
                   "cannot remove a worktree with a populated or unreadable submodule gitlink");
      }
    }
    return check_hidden_edits(git, root, marked);
  }
  return {};
}

// What Git tracks in `.planning` and compares with the working tree. `ls-files -v` marks these files
// with H. A file with another mark, such as assume-unchanged, can hold an edit that `git status`
// does not show.
auto tracked_planning_files(GitClient const &git, std::filesystem::path const &root)
  -> Result<std::set<std::string>> {
  auto const index = git.git({"ls-files", "-v", "-z", "--", ".planning"}, {}, root);
  if (!index) {
    return err(ExitCode::refused,
               "cannot ask which files in .planning Git tracks: " + index.error().message);
  }
  std::set<std::string> files;
  for (auto bytes : std::views::split(*index, '\0')) {
    std::string_view const entry(bytes.begin(), bytes.end());
    if (entry.starts_with("H ")) {
      files.emplace(entry.substr(2));
    }
  }
  return files;
}

} // namespace

auto GitClient::worktree_remove(std::filesystem::path const &wt_dir, bool force,
                                std::ostream *land_output, bool force_live_tabs,
                                std::function<Result<void>()> const &verify,
                                std::optional<std::filesystem::path> const &plan_archive,
                                bool refuse_tracked,
                                std::function<Result<void>()> const &last) const
  -> Result<std::vector<std::filesystem::path>> {
  std::vector<std::filesystem::path> saved_plans;
  // A saved plan is never deleted, so an error has to say where it is.
  auto refuse = [&](Error error) -> std::unexpected<Error> {
    for (std::string_view before = ". Already saved: "; auto const &plan : saved_plans) {
      error.message.append(before).append(plan.string());
      before = ", ";
    }
    if (!saved_plans.empty()) {
      error.message += ". The next run skips them as long as they are the same";
    }
    return std::unexpected(std::move(error));
  };
  auto refuse_plans = [&](std::string const &reason) {
    return refuse({ExitCode::refused, "cannot preserve the plans: " + reason});
  };
  auto tracked_files = [&]() -> Result<std::optional<std::set<std::string>>> {
    if (refuse_tracked) {
      return std::nullopt;
    }
    return tracked_planning_files(*this, wt_dir);
  };
  auto preflight = [&]() -> Result<void> {
    if (auto ready = preflight_retirement(*this, runner_, wt_dir, force, plan_archive.has_value());
        !ready) {
      return ready;
    }
    if (plan_archive) {
      auto const tracked = tracked_files();
      if (!tracked) {
        return std::unexpected(tracked.error());
      }
      if (auto plans = util::check_plans(wt_dir, *plan_archive, *tracked); !plans) {
        return refuse_plans(plans.error());
      }
    }
    return verify ? verify() : Result<void>{};
  };
  if (plan_archive) {
    // The guard runs these checks only before it closes tabs. Run them here in any case, because a
    // refusal must not leave a saved plan, and before the scan, because they can take a while.
    if (auto ready = preflight(); !ready) {
      return std::unexpected(ready.error());
    }
  }
  if (auto guard = guard_worktree_removal(runner_, wt_dir, land_output, force_live_tabs, preflight);
      !guard) {
    return std::unexpected(guard.error());
  }
  // A branch can move while we scan or retire tabs.
  if (verify) {
    if (auto ready = verify(); !ready) {
      return std::unexpected(ready.error());
    }
  }
  if (plan_archive) {
    auto const tracked = tracked_files();
    if (!tracked) {
      return std::unexpected(tracked.error());
    }
    if (auto saved = util::save_plans(wt_dir, *plan_archive, *tracked, saved_plans); !saved) {
      return refuse_plans(saved.error());
    }
    // The worktree, the branch and the plans can also change while we save.
    auto ready = preflight_retirement(*this, runner_, wt_dir, force, true);
    ready = ready && verify ? verify() : ready;
    if (!ready) {
      return refuse(ready.error());
    }
    // A file may have been marked as unchanged meanwhile. Git does not notice its edits.
    auto const tracked_now = tracked_files();
    if (!tracked_now) {
      return refuse(tracked_now.error());
    }
    if (auto same = util::plans_are_saved(wt_dir, *plan_archive, *tracked_now); !same) {
      return refuse_plans(same.error());
    }
  }
  std::vector<std::string> args{"worktree", "remove"};
  if (force) {
    args.emplace_back("--force");
  }
  args.emplace_back(wt_dir.string());
  if (auto ready = last ? last() : Result<void>{}; !ready) {
    return refuse(ready.error());
  }
  auto out = git(std::move(args));
  if (!out.has_value()) {
    return refuse(out.error());
  }
  return saved_plans;
}

auto GitClient::branch_delete(std::string_view branch, bool force) const -> Result<void> {
  // Without Git's advice to delete a branch that is not merged with -D.
  auto out = git(
    {"-c", "advice.forceDeleteBranch=false", "branch", force ? "-D" : "-d", std::string(branch)});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return {};
}

auto GitClient::update_ref_delete(std::string_view ref, std::string_view old_val) const
  -> Result<void> {
  // Never follow a symbolic ref substituted for the branch we verified.
  auto out = git({"update-ref", "--no-deref", "-d", std::string(ref), std::string(old_val)});
  if (!out.has_value()) {
    return std::unexpected(out.error());
  }
  return {};
}

void GitClient::config_remove_section(std::string_view section) const {
  (void)run_raw({"config", "--remove-section", std::string(section)});
}

namespace {
auto check_branch_operation(std::filesystem::path const &admin, std::string const &branch)
  -> Result<void> {
  for (auto const *name : {"BISECT_START", "rebase-apply/head-name", "rebase-merge/head-name",
                           "rebase-merge/update-refs"}) {
    auto const file = admin / name;
    std::error_code ec;
    auto const status = std::filesystem::symlink_status(file, ec);
    if (status.type() == std::filesystem::file_type::not_found) {
      continue;
    }
    if (ec || !std::filesystem::is_regular_file(status)) {
      return err(ExitCode::refused, "cannot inspect " + file.string());
    }
    std::ifstream input(file);
    for (std::string line; std::getline(input, line);) {
      if (line == branch || line == "refs/heads/" + branch) {
        return err(ExitCode::refused, branch + " is in use by " + file.string());
      }
    }
    if (!input.eof() || input.bad()) {
      return err(ExitCode::refused, "cannot read " + file.string());
    }
  }
  return {};
}
} // namespace

auto check_land_worktrees(GitClient const &git, std::filesystem::path const &common,
                          std::string const &branch, std::string const &head,
                          std::optional<std::filesystem::path> const &target) -> Result<void> {
  auto trees = git.list_worktrees();
  if (!trees || trees->empty()) {
    return err(ExitCode::refused, "cannot verify worktrees using " + branch);
  }
  bool found = false;
  for (auto const &tree : *trees) {
    if (target && util::normalize_path(tree.path) == *target) {
      if (found || tree.locked || tree.prunable || tree.bare || &tree == &trees->front()) {
        return err(ExitCode::refused, "target must be a registered, unlocked linked worktree");
      }
      if (tree.branch != branch || tree.head != head) {
        return err(ExitCode::refused, "worktree no longer on " + branch + " at " + head);
      }
      found = true;
    } else if (tree.branch == branch) {
      return err(ExitCode::refused, branch + " is checked out in " + tree.path.string());
    }
  }
  if (target && !found) {
    return err(ExitCode::refused, "cannot find registered worktree " + target->string());
  }
  if (auto check = check_branch_operation(common, branch); !check) {
    return check;
  }
  std::error_code ec;
  std::filesystem::directory_iterator it(common / "worktrees", ec), end;
  if (ec == std::errc::no_such_file_or_directory && trees->size() == 1) {
    return {};
  }
  for (; !ec && it != end; it.increment(ec)) {
    if (auto check = check_branch_operation(it->path(), branch); !check) {
      return check;
    }
  }
  if (ec) {
    return err(ExitCode::refused, "cannot inspect worktree operations: " + ec.message());
  }
  return {};
}

} // namespace shipkit
