#include "shipkit/worktree.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <ranges>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "shipkit/config.hpp"
#include "shipkit/git.hpp"
#include "shipkit/github.hpp"
#include "shipkit/learn.hpp"
#include "shipkit/pwf.hpp"
#include "shipkit/util.hpp"

namespace shipkit {
namespace {

constexpr double kDaySeconds = 86400.0;
constexpr std::string_view kNeedsOwner = "merged (not pruned: needs owner approval)";

auto deadline_expired(std::optional<std::chrono::steady_clock::time_point> const &deadline)
  -> bool {
  return deadline.has_value() && std::chrono::steady_clock::now() >= *deadline;
}

struct BaseResolution {
  std::string name;
  std::vector<std::string> refs;
};

auto resolve_bases(GitClient const &git, std::optional<std::string> const &base)
  -> Result<BaseResolution> {
  if (deadline_expired(git.deadline())) {
    return err(ExitCode::timeout, "TimeoutError: time budget used up");
  }
  auto remotes_res = git.remotes();
  if (!remotes_res.has_value()) {
    return std::unexpected(remotes_res.error());
  }
  std::string remote;
  if (std::find(remotes_res->begin(), remotes_res->end(), "origin") != remotes_res->end()) {
    remote = "origin";
  } else if (!remotes_res->empty()) {
    remote = remotes_res->front();
  }

  if (base.has_value() && !base->empty()) {
    auto rp = git.rev_parse(*base + "^{commit}");
    if (!rp.has_value()) {
      if (rp.error().code == ExitCode::timeout) {
        return std::unexpected(rp.error());
      }
      return err(ExitCode::timeout, "--base " + *base + " is not a commit");
    }
    std::string name = *base;
    if (!remote.empty()) {
      std::string prefix = remote + "/";
      if (name.starts_with(prefix)) {
        name.erase(0, prefix.size());
      }
    }
    return BaseResolution{std::move(name), {*base}};
  }

  std::string name;
  if (!remote.empty()) {
    auto sym =
      git.run_raw({"symbolic-ref", "--quiet", "--short", "refs/remotes/" + remote + "/HEAD"});
    if (sym.timed_out) {
      return err(ExitCode::timeout, "TimeoutError: time budget used up");
    }
    if (sym.exit_code == 0) {
      auto s = util::trim(sym.stdout_str);
      std::string prefix = remote + "/";
      if (s.starts_with(prefix)) {
        s.remove_prefix(prefix.size());
      }
      name = std::string(s);
    }
  }
  if (name.empty()) {
    for (std::string_view cand : {"main", "master"}) {
      auto local_ex = git.show_ref_exists_checked("refs/heads/" + std::string(cand));
      if (!local_ex.has_value()) {
        return std::unexpected(local_ex.error());
      }
      if (*local_ex) {
        name = std::string(cand);
        break;
      }
      if (!remote.empty()) {
        auto rem_ex =
          git.show_ref_exists_checked("refs/remotes/" + remote + "/" + std::string(cand));
        if (!rem_ex.has_value()) {
          return std::unexpected(rem_ex.error());
        }
        if (*rem_ex) {
          name = std::string(cand);
          break;
        }
      }
    }
  }
  if (name.empty()) {
    return err(ExitCode::timeout,
               "no default branch found (no <remote>/HEAD, main or master); pass --base");
  }

  std::vector<std::string> candidates{"refs/heads/" + name};
  if (!remote.empty()) {
    candidates.push_back("refs/remotes/" + remote + "/" + name);
  }
  std::vector<std::string> refs;
  for (auto const &r : candidates) {
    auto ex = git.show_ref_exists_checked(r);
    if (!ex.has_value()) {
      return std::unexpected(ex.error());
    }
    if (*ex) {
      refs.push_back(r);
    }
  }
  if (refs.empty()) {
    return err(ExitCode::timeout, "base branch '" + name + "' has no local or remote ref");
  }
  return BaseResolution{std::move(name), std::move(refs)};
}

class BasesCache {
public:
  BasesCache(GitClient const &git, BaseResolution base_res)
    : git_(git), name_(std::move(base_res.name)), refs_(std::move(base_res.refs)) {}

  [[nodiscard]] auto init() -> Result<void> {
    std::unordered_set<std::string> seen_shas;
    for (auto const &ref : refs_) {
      if (deadline_expired(git_.deadline())) {
        return err(ExitCode::timeout, "TimeoutError: time budget used up");
      }
      auto sha = git_.rev_parse(ref + "^{commit}");
      if (!sha.has_value()) {
        if (sha.error().code == ExitCode::timeout) {
          return std::unexpected(sha.error());
        }
        continue;
      }
      if (seen_shas.insert(*sha).second) {
        distinct_.push_back(ref);
      }
    }
    return {};
  }

  [[nodiscard]] auto name() const noexcept -> std::string const & { return name_; }
  [[nodiscard]] auto refs() const noexcept -> std::vector<std::string> const & { return refs_; }

  [[nodiscard]] auto in_mainline(std::string const &tip) -> Result<bool> {
    if (!mainline_loaded_) {
      for (auto const &ref : distinct_) {
        if (deadline_expired(git_.deadline())) {
          return err(ExitCode::timeout, "TimeoutError: time budget used up");
        }
        auto shas = git_.rev_list_first_parent(ref);
        if (!shas.has_value()) {
          return std::unexpected(shas.error());
        }
        mainline_.insert(shas->begin(), shas->end());
      }
      mainline_loaded_ = true;
    }
    return mainline_.contains(tip);
  }

  [[nodiscard]] auto merged_into(std::string const &tip) -> Result<std::string> {
    if (auto it = merged_cache_.find(tip); it != merged_cache_.end()) {
      return it->second;
    }
    std::string found;
    for (auto const &b : refs_) {
      if (deadline_expired(git_.deadline())) {
        return err(ExitCode::timeout, "TimeoutError: time budget used up");
      }
      auto is_and = git_.is_ancestor_checked(tip, b);
      if (!is_and.has_value()) {
        return std::unexpected(is_and.error());
      }
      if (*is_and) {
        found = b;
        break;
      }
    }
    merged_cache_.emplace(tip, found);
    return found;
  }

  [[nodiscard]] auto fork(std::string const &base, std::string const &tip) -> Result<std::string> {
    std::string key = base + '\0' + tip;
    if (auto it = forks_cache_.find(key); it != forks_cache_.end()) {
      return it->second;
    }
    if (deadline_expired(git_.deadline())) {
      return err(ExitCode::timeout, "TimeoutError: time budget used up");
    }
    auto mb = git_.merge_base_checked(base, tip);
    if (!mb.has_value()) {
      return std::unexpected(mb.error());
    }
    std::string val = mb->value_or(std::string{});
    forks_cache_.emplace(std::move(key), val);
    return val;
  }

  [[nodiscard]] auto load_patches(std::vector<std::string> const &tips) -> Result<void> {
    if (tips.empty()) {
      return {};
    }
    for (auto const &base : distinct_) {
      if (deadline_expired(git_.deadline())) {
        return err(ExitCode::timeout, "TimeoutError: time budget used up");
      }
      std::set<std::string> fork_set;
      for (auto const &t : tips) {
        auto f = fork(base, t);
        if (!f.has_value()) {
          return std::unexpected(f.error());
        }
        if (!f->empty()) {
          fork_set.insert(*f);
        }
      }
      if (fork_set.empty()) {
        continue;
      }
      std::vector<std::string> fork_list(fork_set.begin(), fork_set.end());
      std::string floor_sha = fork_list[0];
      if (fork_list.size() > 1) {
        auto oct = git_.merge_base_octopus_checked(fork_list);
        if (!oct.has_value()) {
          return std::unexpected(oct.error());
        }
        floor_sha = oct->value_or(std::string{});
      }
      std::string range = floor_sha.empty() ? base : (floor_sha + ".." + base);
      auto log_res = git_.run_raw(
        {"log", "--no-merges", "--no-ext-diff", "--no-color", "-p", "--format=commit %H", range});
      if (log_res.timed_out || deadline_expired(git_.deadline())) {
        return err(ExitCode::timeout, "TimeoutError: time budget used up");
      }
      auto pairs_res = git_.patch_ids(log_res.stdout_str);
      if (!pairs_res.has_value()) {
        if (pairs_res.error().code == ExitCode::timeout) {
          return std::unexpected(pairs_res.error());
        }
        continue;
      }
      auto &index = patches_[base];
      for (auto const &[pid, commit] : *pairs_res) {
        index.try_emplace(pid, commit);
      }
    }
    return {};
  }

  [[nodiscard]] auto squash_merged(std::string const &tip) -> Result<std::string> {
    for (auto const &base : distinct_) {
      if (deadline_expired(git_.deadline())) {
        return err(ExitCode::timeout, "TimeoutError: time budget used up");
      }
      auto fk_res = fork(base, tip);
      if (!fk_res.has_value()) {
        return std::unexpected(fk_res.error());
      }
      std::string const &fk = *fk_res;
      if (fk.empty()) {
        continue;
      }
      auto base_it = patches_.find(base);
      if (base_it == patches_.end() || base_it->second.empty()) {
        continue;
      }
      auto landed = [&](std::string const &pid) -> Result<std::string> {
        auto it = base_it->second.find(pid);
        if (it == base_it->second.end()) {
          return std::string{};
        }
        auto is_and = git_.is_ancestor_checked(it->second, fk);
        if (!is_and.has_value()) {
          return std::unexpected(is_and.error());
        }
        if (!*is_and) {
          return it->second;
        }
        return std::string{};
      };
      auto count_res = git_.rev_list_count({"--no-merges", fk + ".." + tip});
      if (!count_res.has_value()) {
        if (count_res.error().code == ExitCode::timeout) {
          return std::unexpected(count_res.error());
        }
        continue;
      }
      auto const count = static_cast<std::size_t>(*count_res);
      auto mine_log = git_.run_raw({"log", "--no-merges", "--no-ext-diff", "--no-color", "-p",
                                    "--format=commit %H", fk + ".." + tip});
      if (mine_log.timed_out || deadline_expired(git_.deadline())) {
        return err(ExitCode::timeout, "TimeoutError: time budget used up");
      }
      auto mine_res = git_.patch_ids(mine_log.stdout_str);
      if (!mine_res.has_value()) {
        if (mine_res.error().code == ExitCode::timeout) {
          return std::unexpected(mine_res.error());
        }
      } else if (!mine_res->empty() && mine_res->size() == count) {
        bool all_landed = true;
        for (auto const &[pid, _] : *mine_res) {
          auto lres = landed(pid);
          if (!lres.has_value()) {
            return std::unexpected(lres.error());
          }
          if (lres->empty()) {
            all_landed = false;
            break;
          }
        }
        if (all_landed) {
          return "all " + std::to_string(count) + " commit(s) cherry-picked into " + base;
        }
      }
      auto whole_diff = git_.run_raw({"diff", "--no-ext-diff", "--no-color", fk, tip});
      if (whole_diff.timed_out || deadline_expired(git_.deadline())) {
        return err(ExitCode::timeout, "TimeoutError: time budget used up");
      }
      auto whole_res = git_.patch_ids(whole_diff.stdout_str);
      if (!whole_res.has_value()) {
        if (whole_res.error().code == ExitCode::timeout) {
          return std::unexpected(whole_res.error());
        }
        continue;
      }
      if (!whole_res->empty()) {
        auto lres = landed((*whole_res)[0].first);
        if (!lres.has_value()) {
          return std::unexpected(lres.error());
        }
        if (!lres->empty()) {
          return "squash of " + std::to_string(count) + " commit(s) matches " + base + " "
                 + lres->substr(0, std::min<std::size_t>(9, lres->size())) + " (patch-id)";
        }
      }
    }
    return std::string{};
  }

private:
  GitClient const &git_;
  std::string name_;
  std::vector<std::string> refs_;
  std::vector<std::string> distinct_;
  bool mainline_loaded_ = false;
  std::unordered_set<std::string> mainline_;
  std::unordered_map<std::string, std::string> merged_cache_;
  std::unordered_map<std::string, std::string> forks_cache_;
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>> patches_;
};

auto check_dirty_path(ProcessRunner &runner, std::filesystem::path const &wt_path)
  -> std::optional<bool> {
  if (!std::filesystem::is_directory(wt_path)) {
    return std::nullopt;
  }
  GitClient wt_git(runner, wt_path);
  auto res = wt_git.run_raw({"status", "--porcelain", "--untracked-files=normal"});
  return res.exit_code != 0 || !util::trim(res.stdout_str).empty();
}

auto unix_now() -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::seconds>(
           std::chrono::system_clock::now().time_since_epoch())
    .count();
}

auto days_since(std::int64_t when, std::int64_t now) -> double {
  return std::max(0.0, static_cast<double>(now - when) / kDaySeconds);
}

// Cut the text up to the next NUL off `rest`.
auto take_field(std::string_view &rest) -> std::string_view {
  auto const field = rest.substr(0, rest.find('\0'));
  rest.remove_prefix(std::min(field.size() + 1, rest.size()));
  return field;
}

// Raise `newest` to the time of the last write to a file below `folder`, without links and `.git`.
auto add_folder_writes(std::filesystem::path const &folder, std::optional<std::int64_t> &newest)
  -> bool {
  std::error_code ec;
  for (std::filesystem::recursive_directory_iterator it(folder, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (it->path().filename() == ".git") {
      it.disable_recursion_pending();
      continue;
    }
    struct stat st{};
    if (::lstat(it->path().c_str(), &st) != 0) {
      return false;
    }
    if (!S_ISDIR(st.st_mode)) {
      newest = std::max(newest.value_or(st.st_mtime), std::int64_t{st.st_mtime});
    }
  }
  return !ec;
}

// Raise `newest` to the time of the last write to a changed or untracked file of the worktree at
// `root`. Links count themselves and are not followed. A file that is gone changes nothing. False
// when something that is there cannot be read.
auto add_last_writes(ProcessRunner &runner, std::filesystem::path const &root,
                     std::vector<WorktreeEntry> const &trees, std::optional<std::int64_t> &newest)
  -> bool {
  auto const res =
    GitClient(runner, root).run_raw({"status", "--porcelain=v2", "-z", "--untracked-files=all"});
  // Git skips a folder that it may not read, with only a warning.
  if (res.exit_code != 0 || res.stderr_str.contains("could not open directory")) {
    return false;
  }
  for (std::string_view rest = res.stdout_str; !rest.empty();) {
    // "? name", "1 XY sub ..." with 8 fields before the name, "2 XY sub ..." with 9 and the old
    // name in a record of its own, "u XY sub ..." with 10.
    auto name = take_field(rest);
    char const kind = name.front();
    if (kind == '#') {
      continue; // A header that the user's settings ask for.
    }
    if (kind == '2') {
      (void)take_field(rest);
    }
    // "S.MU" is a submodule with changed and untracked files. Git has looked into it already.
    bool const changed_submodule =
      kind != '?' && name.size() > 8 && name[5] == 'S' && (name[7] == 'M' || name[8] == 'U');
    int const fields = kind == '?' ? 1 : kind == '1' ? 8 : kind == '2' ? 9 : 10;
    for (int i = 0; i < fields; ++i) {
      auto const space = name.find(' ');
      if (space == std::string_view::npos) {
        return false;
      }
      name.remove_prefix(space + 1);
    }
    auto at = root;
    struct stat st{};
    st.st_mode = S_IFDIR;
    bool there = true;
    for (auto const &part : std::filesystem::path(name)) {
      if (part.empty()) {
        continue; // The end of "folder/".
      }
      // A deleted file is gone, also when its folder is now a file or a link.
      if (!S_ISDIR(st.st_mode)) {
        there = false;
        break;
      }
      at /= part;
      if (::lstat(at.c_str(), &st) != 0) {
        if (errno != ENOENT) {
          return false;
        }
        there = false;
        break;
      }
    }
    if (!there) {
      continue;
    }
    if (!S_ISDIR(st.st_mode)) {
      newest = std::max(newest.value_or(st.st_mtime), std::int64_t{st.st_mtime});
      continue;
    }
    // Git lists the files of a new folder one by one, so a folder is another repository here.
    if (changed_submodule) {
      if (!add_last_writes(runner, at, trees, newest)) {
        return false;
      }
    } else if (kind != '?') {
      continue; // A submodule with only a new commit, or a file replaced by a folder.
    } else if (!std::ranges::contains(trees, at, &WorktreeEntry::path)
               && !add_folder_writes(at, newest)) {
      // A worktree of this repository has an entry of its own. Git must not run in any other
      // repository, because its settings can name commands. So all its files count.
      return false;
    }
  }
  return true;
}

auto read_dirty_age(ProcessRunner &runner, std::filesystem::path const &wt_path,
                    std::vector<WorktreeEntry> const &trees) -> std::optional<double> {
  std::optional<std::int64_t> newest;
  if (!add_last_writes(runner, wt_path, trees, newest) || !newest.has_value()) {
    return std::nullopt;
  }
  return days_since(*newest, unix_now());
}

// `text` as it can go to a terminal and into JSON: a control character becomes a space and a byte
// that is not UTF-8 a question mark.
auto printable(std::string_view text) -> std::string {
  std::string out;
  while (!text.empty()) {
    auto const lead = static_cast<unsigned char>(text.front());
    std::size_t const size = lead < 0x80   ? 1
                             : lead < 0xC0 ? 0
                             : lead < 0xE0 ? 2
                             : lead < 0xF0 ? 3
                                           : 4;
    std::uint32_t code = size < 2 ? lead : lead & (0x7FU >> size);
    bool valid = size != 0 && size <= text.size() && lead < 0xF8;
    for (std::size_t i = 1; valid && i < size; ++i) {
      auto const next = static_cast<unsigned char>(text[i]);
      valid = (next & 0xC0U) == 0x80U;
      code = (code << 6U) | (next & 0x3FU);
    }
    // Too long a form, a surrogate or beyond the last character.
    valid = valid && !(size == 2 && code < 0x80) && !(size == 3 && code < 0x800)
            && !(size == 4 && code < 0x10000) && !(code >= 0xD800 && code < 0xE000)
            && code <= 0x10FFFF;
    if (!valid) {
      out += '?';
      text.remove_prefix(1);
      continue;
    }
    if (code < 0x20 || (code >= 0x7F && code < 0xA0)) {
      out += ' ';
    } else {
      out += text.substr(0, size);
    }
    text.remove_prefix(size);
  }
  return out;
}

// `git stash list` needs a work tree. It also prints nothing and succeeds when refs/stash is broken
// or has lost its log, and leaves out a stash whose commit is missing. Those are errors here.
auto read_stashes(GitClient const &git) -> Result<std::vector<WorktreeStash>> {
  auto fail = [](std::string_view why) {
    return err(ExitCode::refused, "cannot read the stashes: " + util::truncate_for_error(why));
  };
  // The pattern also matches refs below refs/stash, which are no stashes.
  auto const ref = git.run_raw({"for-each-ref", "--format=%(refname) %(objectname)", "refs/stash"});
  std::string newest(util::trim(ref.stdout_str));
  std::vector<WorktreeStash> stashes;
  if (ref.exit_code != 0 || ref.stderr_str.contains("broken ref refs/stash\n")) {
    return fail(ref.stderr_str); // A broken ref is only a warning for git.
  }
  constexpr std::string_view stash_ref = "refs/stash ";
  if (!newest.starts_with(stash_ref)) {
    return stashes;
  }
  newest.erase(0, stash_ref.size());
  auto const log = git.run_raw({"log", "-z", "-g", "--first-parent", "--no-show-signature",
                                "--format=%gd%x00%H%x00%ct%x00%gs", "refs/stash", "--"});
  if (log.exit_code != 0) {
    return fail(log.stderr_str);
  }
  auto const now = unix_now();
  for (std::string_view rest = log.stdout_str; !rest.empty();) {
    if (take_field(rest) != std::format("stash@{{{}}}", stashes.size())) {
      return fail(std::format("the commit of stash@{{{}}} is missing", stashes.size()));
    }
    WorktreeStash stash;
    stash.commit = take_field(rest);
    auto const when = take_field(rest);
    std::int64_t seconds = 0;
    if (std::from_chars(when.data(), when.data() + when.size(), seconds).ec != std::errc{}) {
      return fail("unexpected output of git log");
    }
    stash.age_days = days_since(seconds, now);
    stash.subject = printable(take_field(rest));
    stashes.push_back(std::move(stash));
  }
  if (stashes.empty()) {
    return fail("refs/stash has no log, so git lists none"); // Also in a mirror clone.
  }
  if (stashes.front().commit != newest) {
    return fail("the newest stash is missing in the log of refs/stash");
  }
  // The oldest one leaves no gap when its commit is missing. Exit 1 is an entry without a commit,
  // 128 no further entry.
  auto const next = std::format("refs/stash@{{{}}}", stashes.size());
  if (git.run_raw({"cat-file", "-e", next}).exit_code == 1) {
    return fail(std::format("the commit of stash@{{{}}} is missing", stashes.size()));
  }
  return stashes;
}

// The last commit of `branch`. Empty when there is no such branch.
auto branch_tip(GitClient const &git, std::string const &branch) -> Result<std::string> {
  auto const ref = "refs/heads/" + branch;
  // Without %(if), a branch `<branch>/more` would answer too.
  auto const out = git.run_raw(
    {"for-each-ref", "--format=%(if:equals=" + ref + ")%(refname)%(then)%(objectname)%(end)", ref});
  std::string tip(util::trim(out.stdout_str));
  // For a broken branch, Git prints only a warning.
  if (out.exit_code != 0 || (tip.empty() && !out.stderr_str.empty())) {
    return err(ExitCode::refused, "git cannot read " + branch);
  }
  return tip;
}

// The commits that a worktree and its branch hold. Both can be empty.
struct Tips {
  std::string branch;
  std::string detached; // HEAD, also during a rebase or bisect.
  // `<file> <id>`: what a Git operation in progress stashed, and where it began.
  std::vector<std::string> operation;
  auto operator==(Tips const &) const -> bool = default;
};

// Refuses when another worktree has `branch` too.
auto worktree_tips(GitClient const &git, std::filesystem::path const &wt_dir,
                   std::string const &branch) -> Result<Tips> {
  auto const trees = git.list_worktrees();
  if (!trees) {
    return std::unexpected(trees.error());
  }
  Tips tips;
  for (auto const &tree : *trees) {
    if (util::normalize_path(tree.path) != util::normalize_path(wt_dir)) {
      if (tree.branch == branch) {
        return err(ExitCode::refused, branch + " is also checked out in " + tree.path.string());
      }
    } else if (!tree.branch) {
      tips.detached = tree.head;
    }
  }
  auto tip = branch_tip(git, branch);
  if (!tip) {
    return std::unexpected(tip.error());
  }
  tips.branch = std::move(*tip);
  auto const admin = git.git({"rev-parse", "--absolute-git-dir"}, {}, wt_dir);
  if (!admin) {
    return std::unexpected(admin.error());
  }
  for (std::string const name :
       {"MERGE_AUTOSTASH", "rebase-merge/autostash", "rebase-apply/autostash",
        "rebase-merge/orig-head", "rebase-apply/orig-head", "BISECT_START"}) {
    auto const file = std::filesystem::path(*admin) / name;
    std::string id;
    std::getline(std::ifstream(file), id);
    if (name == "MERGE_AUTOSTASH" && id.empty()) { // With reftable, it is not a file.
      auto const ref = git.run_raw({"rev-parse", "-q", "--verify", name}, {}, wt_dir);
      id = ref.exit_code == 1 ? "" : ref.exit_code == 0 ? util::trim(ref.stdout_str) : "unknown";
    }
    if (std::error_code ec; id.empty() && !std::filesystem::exists(file, ec) && !ec) {
      continue;
    }
    if (id.size() < 40 || id.find_first_not_of("0123456789abcdef") != std::string::npos) {
      if (name != "BISECT_START" || id.empty()) { // There, it can be a branch.
        return err(ExitCode::refused, "cannot read the commit in " + file.string());
      }
    } else if (id != tips.branch) {
      tips.operation.push_back(name + " " + id);
    }
  }
  return tips;
}

// Fill in what no other branch or remote has. With `force`, the branch goes too.
auto list_lost_commits(GitClient const &git, Tips const &tips, bool force, WorktreeRmReport &report)
  -> Result<void> {
  std::vector<std::string> range;
  if (!tips.detached.empty()) {
    range.push_back(tips.detached);
  }
  std::vector<std::string> gone; // References that hold nothing after this.
  if (force && !tips.branch.empty()) {
    report.last_commit = tips.branch;
    range.push_back(tips.branch);
    gone.push_back("--exclude=" + report.branch);
    // Also a symbolic one that points to this branch.
    auto const aliases = git.git({"for-each-ref",
                                  "--format=%(if:equals=refs/heads/" + report.branch
                                    + ")%(symref)%(then)--exclude=%(refname:lstrip=2)%(end)",
                                  "refs/heads", "refs/remotes"});
    if (!aliases) {
      return std::unexpected(aliases.error());
    }
    std::ranges::copy_if(util::split_lines(*aliases), std::back_inserter(gone),
                         [](auto const &line) { return !line.empty(); });
  }
  if (range.empty()) {
    return {};
  }
  range.emplace_back("--not");
  range.insert(range.end(), gone.begin(), gone.end());
  range.emplace_back("--branches");
  if (!gone.empty()) {
    range.insert(range.end(), gone.begin() + 1, gone.end()); // A remote can have the same name.
  }
  range.emplace_back("--remotes");
  auto const count = git.rev_list_count(range);
  if (!count) {
    return std::unexpected(count.error());
  }
  report.lost_commit_count = *count;
  std::vector<std::string> args{"log", "-z", "--no-show-signature", "--max-count=10",
                                "--format=%H %s"};
  args.insert(args.end(), range.begin(), range.end());
  auto const log = git.git(std::move(args));
  if (!log) {
    return std::unexpected(log.error());
  }
  for (std::string_view rest = *log; !rest.empty();) {
    report.lost_commits.push_back(printable(take_field(rest)));
  }
  if (std::ssize(report.lost_commits) != std::min<std::ptrdiff_t>(*count, 10)) {
    return err(ExitCode::refused, "another branch or remote changed meanwhile. Run this again");
  }
  return {};
}

// `worktree rm` found no folder to remove. Say what is there and how to go on.
auto no_worktree(GitClient const &git, std::string const &branch,
                 std::vector<WorktreeEntry> const &trees, WorktreeEntry const *missing)
  -> std::unexpected<Error> {
  if (!trees.empty() && trees.front().branch == branch) {
    return err(ExitCode::refused, branch + " is checked out in the main checkout "
                                    + trees.front().path.string()
                                    + ". Switch that to another branch first");
  }
  auto const tip = branch_tip(git, branch);
  if (!tip) {
    return std::unexpected(tip.error());
  }
  std::string message;
  if (missing != nullptr) {
    message =
      "the worktree folder " + missing->path.string() + " is missing, its last commit is "
      + missing->head
      + ". If it was moved, run git worktree repair <new path> and try again. If it is gone, run "
      + (missing->branch ? ""
                         : "git branch <new name> " + missing->head + " to keep its commits, then ")
      + (missing->locked ? "git worktree unlock " + missing->path.string() + ", then " : "")
      + "git worktree prune";
  } else {
    message = "no worktree of " + branch + " found";
    for (std::string_view before = ". Worktrees without a branch: "; auto const &tree : trees) {
      if (!tree.branch && !tree.bare) {
        message.append(before).append(tree.path.string());
        before = ", ";
      }
    }
  }
  message += tip->empty()
               ? ". There is no branch " + branch
               : ". The branch and its commits are still there: git log refs/heads/" + branch
                   + ". When it is merged, delete it with git branch -d " + branch;
  return err(ExitCode::refused, message);
}

auto entry_label(WorktreeAuditEntry const &e) -> std::string {
  if (e.branch.has_value()) {
    return *e.branch;
  }
  return "(detached " + e.head.substr(0, std::min<std::size_t>(9, e.head.size())) + ")";
}

auto render_entry(WorktreeAuditEntry const &e) -> std::string {
  std::vector<std::string> notes;
  if (!e.detail.empty()) {
    notes.push_back(e.detail);
  }
  if (e.worktree.has_value()) {
    notes.push_back("worktree " + e.worktree->string());
  }
  if (e.dirty.value_or(false)) {
    notes.push_back(e.dirty_age_days.has_value() ? std::format("dirty (newest file {}d old)",
                                                               static_cast<int>(*e.dirty_age_days))
                                                 : "dirty (age unknown)");
  }
  if (e.locked) {
    notes.push_back("locked");
  }
  if (e.prunable) {
    notes.push_back("prunable (directory missing; `git worktree prune`)");
  }
  auto const age_int = static_cast<int>(e.age_days);
  return std::format("{:<14} {:<40} {:>4}d  {}", e.status, entry_label(e), age_int,
                     util::join(notes, "; "));
}

auto is_unpushed_entry(WorktreeAuditEntry const &e) -> bool {
  return e.status == "local-only" || (e.status == "upstream-gone" && e.local_only > 0);
}

auto prune_base_ref(GitClient const &git) -> std::string {
  auto base_res = resolve_bases(git, std::nullopt);
  if (!base_res.has_value()) {
    return "";
  }
  auto remotes_res = git.remotes();
  if (!remotes_res.has_value()) {
    return "";
  }
  std::string want;
  if (!remotes_res->empty()) {
    std::string remote =
      (std::find(remotes_res->begin(), remotes_res->end(), "origin") != remotes_res->end())
        ? "origin"
        : remotes_res->front();
    want = "refs/remotes/" + remote + "/" + base_res->name;
  } else {
    want = "refs/heads/" + base_res->name;
  }
  return (std::find(base_res->refs.begin(), base_res->refs.end(), want) != base_res->refs.end())
           ? want
           : "";
}

auto allowlist_blocker(std::filesystem::path const &main_root,
                       std::optional<std::filesystem::path> const &root,
                       WorktreeAuditEntry const &e) -> std::string {
  if (!e.branch.has_value() || !e.branch->starts_with("wt/") || e.branch->size() <= 3) {
    return std::string(kNeedsOwner);
  }
  std::string slug = e.branch->substr(3);
  if (!util::is_valid_slug(slug)) {
    return std::string(kNeedsOwner) + "; invalid wt/* branch slug";
  }
  if (!e.worktree.has_value()) {
    return std::string(kNeedsOwner) + "; no worktree, so no PLAN_ID to check";
  }
  // The location comes from git (`git worktree list --porcelain`); the branch names the slug.
  // Any known layout counts as shipkit-managed, so a declared root never strands older worktrees.
  auto const known = worktree_known_paths(main_root, slug, root);
  auto const actual = util::normalize_path(*e.worktree);
  for (auto const &candidate : known) {
    if (util::normalize_path(candidate) == actual) {
      return "";
    }
  }
  std::string accepted;
  for (auto const &candidate : known) {
    accepted += (accepted.empty() ? "" : ", ") + candidate.string();
  }
  return std::string(kNeedsOwner) + "; worktree is not at any shipkit location (" + accepted + ")";
}

auto prune_blocker(ProcessRunner &runner, GitClient const &main_git,
                   std::filesystem::path const &main_root,
                   std::optional<std::filesystem::path> const &root, WorktreeAuditEntry const &e,
                   std::set<std::filesystem::path> const &protected_paths,
                   std::unordered_map<std::string, std::filesystem::path> const &checked_out,
                   std::string_view prune_base) -> std::string {
  if (auto b = allowlist_blocker(main_root, root, e); !b.empty()) {
    return b;
  }
  if (prune_base.empty()) {
    return "no origin/<default> (or local default) ref to verify the merge against";
  }
  auto is_and = main_git.is_ancestor_checked(e.head, prune_base);
  if (!is_and.has_value()) {
    return is_and.error().message;
  }
  if (!*is_and) {
    return "not merged into " + std::string(prune_base);
  }
  if (e.branch.has_value()) {
    auto cur_tip = main_git.rev_parse("refs/heads/" + *e.branch);
    if (!cur_tip.has_value() || *cur_tip != e.head) {
      return "branch moved since the audit";
    }
    if (auto it = checked_out.find(*e.branch); it != checked_out.end()) {
      if (!e.worktree.has_value() || it->second != util::normalize_path(*e.worktree)) {
        return "branch is checked out in " + it->second.string();
      }
    }
  }
  if (!e.worktree.has_value()) {
    return "";
  }
  auto const wt_norm = util::normalize_path(*e.worktree);
  if (protected_paths.contains(wt_norm)) {
    return "main or current worktree";
  }
  if (e.locked) {
    return "worktree is locked";
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(*e.worktree, ec) || ec) {
    return "worktree directory is missing; run `git worktree prune`";
  }
  if (check_dirty_path(runner, *e.worktree) != false) {
    return "worktree has uncommitted or untracked files";
  }
  GitClient wt_git(runner, *e.worktree);
  auto wt_head = wt_git.head_sha();
  if (!wt_head.has_value() || *wt_head != e.head) {
    return "worktree HEAD moved since the audit";
  }
  std::string plan_id = read_mise_local_plan_id(*e.worktree);
  if (plan_id.empty()) {
    return "worktree pins no PLAN_ID in mise.local.toml, so no learn review can be checked";
  }
  if (!util::is_safe_single_name(plan_id)) {
    return "worktree pins invalid PLAN_ID '" + plan_id + "'";
  }
  auto hr = has_review_for_plan(reviews_ledger_path(), plan_id);
  if (!hr.has_value()) {
    return "learn review ledger error: " + hr.error().message;
  }
  if (!*hr) {
    return "PLAN_ID " + plan_id
           + " has no recorded post-task-learn review; land it with `mise run pr:land` (only the owner may approve --skip-learn-check)";
  }
  return "";
}

auto write_mise_local(std::filesystem::path const &wt_dir, std::string_view plan_id,
                      std::optional<IssueInfo> const &issue) -> Result<void> {
  std::ofstream ofs(wt_dir / "mise.local.toml", std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return err(ExitCode::refused, "cannot write " + (wt_dir / "mise.local.toml").string());
  }
  ofs << "#:schema https://mise.jdx.dev/schema/mise.json\n\n[env]\n"
      << "PLAN_ID = \"" << plan_id << "\"\n";
  if (issue.has_value()) {
    ofs << "GITHUB_ISSUE = \"" << issue->number << "\"\n"
        << "GITHUB_ISSUE_URL = \"" << issue->url << "\"\n";
  }
  if (!ofs.good()) {
    return err(ExitCode::refused, "failed writing mise.local.toml");
  }
  return {};
}

} // namespace

auto worktree_dir_for(std::filesystem::path const &main_root, std::string_view slug,
                      std::optional<std::filesystem::path> const &root) -> std::filesystem::path {
  std::string const repo = main_root.filename().string();
  if (root.has_value()) {
    return *root / repo / std::string(slug);
  }
  return main_root.parent_path() / (repo + "-" + std::string(slug));
}

auto worktree_known_paths(std::filesystem::path const &main_root, std::string_view slug,
                          std::optional<std::filesystem::path> const &root)
  -> std::vector<std::filesystem::path> {
  std::vector<std::filesystem::path> paths{worktree_dir_for(main_root, slug, root)};
  if (root.has_value()) {
    paths.push_back(worktree_dir_for(main_root, slug, std::nullopt));
    paths.push_back(main_root.parent_path() / (main_root.filename().string() + ".worktrees")
                    / std::string(slug));
  }
  return paths;
}

auto resolve_worktree_root(WorktreeRootInput const &input, std::filesystem::path const &main_root)
  -> Result<WorktreeRoot> {
  WorktreeRoot out;
  std::optional<std::string> raw;
  if (input.flag.has_value()) {
    raw = *input.flag;
    out.source = "--root";
  } else if (input.env.has_value()) {
    if (util::trim(*input.env).empty()) {
      out.warnings.push_back(std::string(kWorktreeRootEnv)
                             + " is set but blank; treating it as unset");
    } else {
      raw = *input.env;
      out.source = std::string(kWorktreeRootEnv);
    }
  }
  if (!raw.has_value() && input.config.has_value()) {
    raw = *input.config;
    out.source = ".shipkit.toml [worktree] root";
  }
  if (!raw.has_value()) {
    out.source.clear();
    return out;
  }
  std::string const where = out.source;
  if (raw->empty()) {
    return err(ExitCode::check_failed, "worktree root from " + where + " is empty");
  }
  std::filesystem::path root_path;
  if (*raw == "~" || raw->starts_with("~/")) {
    if (!input.home.has_value() || input.home->empty()
        || !std::filesystem::path(*input.home).is_absolute()) {
      return err(ExitCode::check_failed,
                 "worktree root '" + *raw + "' from " + where + " needs an absolute $HOME");
    }
    root_path = std::filesystem::path(*input.home);
    if (raw->size() > 2) {
      root_path /= raw->substr(2);
    }
  } else {
    root_path = std::filesystem::path(*raw);
  }
  if (!root_path.is_absolute()) {
    return err(ExitCode::check_failed, "worktree root '" + *raw + "' from " + where
                                         + " must be an absolute path (or start with ~/)");
  }
  root_path = util::normalize_path(root_path);
  if (!root_path.has_relative_path()) {
    return err(ExitCode::check_failed,
               "worktree root '" + *raw + "' from " + where + " must not be the filesystem root");
  }
  if (util::is_inside(root_path, main_root)) {
    return err(ExitCode::check_failed, "worktree root '" + root_path.string() + "' from " + where
                                         + " must be outside the repository " + main_root.string());
  }
  // `<root>/<repo>/<slug>` lands inside the checkout when the root is the repository's parent.
  if (auto const repo_dir = worktree_dir_for(main_root, "slug", root_path);
      util::is_inside(repo_dir, main_root)) {
    return err(ExitCode::check_failed, "worktree root '" + root_path.string() + "' from " + where
                                         + " would put worktrees at " + repo_dir.string()
                                         + ", inside the repository " + main_root.string()
                                         + "; use a root that is not the repository's parent");
  }
  out.root = std::move(root_path);
  return out;
}

auto worktree_nesting_conflict(std::filesystem::path const &wt_dir,
                               std::vector<std::filesystem::path> const &registered)
  -> std::optional<std::string> {
  for (auto const &existing : registered) {
    if (util::normalize_path(wt_dir) == util::normalize_path(existing)) {
      continue; // an existing directory at the same path gets the clearer "already exists" error
    }
    if (util::is_inside(wt_dir, existing)) {
      return "worktree directory " + wt_dir.string() + " is inside the existing checkout "
             + existing.string() + "; choose a different worktree root";
    }
  }
  return std::nullopt;
}

auto current_worktree_root(std::filesystem::path const &main_root,
                           std::optional<std::string> const &flag) -> Result<WorktreeRoot> {
  WorktreeRootInput input;
  input.flag = flag;
  std::string const env_name(kWorktreeRootEnv);
  if (char const *v = std::getenv(env_name.c_str()); v != nullptr) {
    input.env = std::string(v);
  }
  input.home = util::getenv_opt("HOME");
  auto cfg = load_repo_config(main_root);
  if (!cfg.has_value()) {
    return std::unexpected(cfg.error());
  }
  input.config = cfg->worktree_root;
  return resolve_worktree_root(input, main_root);
}

// The planning tool counts its plan name up past the folders in the worktree. Every name in `saved`
// is an empty folder there while it runs. What the worktree has already is left alone. When a link
// leads .planning out of the worktree, nothing is created: the tool refuses that itself.
static auto init_plan_beside(ProcessRunner &runner, std::filesystem::path const &wt_dir,
                             std::string_view slug, std::optional<IssueInfo> const &issue,
                             std::set<std::filesystem::path> const &saved)
  -> Result<PwfInitResult> {
  auto const planning = wt_dir / ".planning";
  std::vector<std::filesystem::path> shown;
  std::error_code ec;
  if (std::filesystem::create_directory(planning, ec)) {
    std::filesystem::permissions(planning, std::filesystem::perms::owner_all, ec);
  }
  bool const inside = util::is_inside(planning, wt_dir);
  for (auto it = saved.begin(); inside && !ec && it != saved.end(); ++it) {
    if (!it->native().starts_with('.') && std::filesystem::create_directory(planning / *it, ec)) {
      shown.push_back(planning / *it);
    } else if (ec == std::errc::file_exists) {
      ec.clear();
    }
  }
  auto plan =
    ec ? err(ExitCode::refused, "cannot prepare " + planning.string() + ": " + ec.message())
       : init_worktree_plan(runner, wt_dir, slug, issue);
  for (auto const &dir : shown) {
    if (!std::filesystem::remove(dir, ec) && ec) {
      plan = err(ExitCode::refused, (plan ? "" : plan.error().message + "; ") + "cannot remove "
                                      + dir.string() + ": " + ec.message());
    }
  }
  return plan;
}

auto run_worktree_new(ProcessRunner &runner, WorktreeNewOptions const &opts, std::ostream &out,
                      std::ostream &err_out) -> Result<WorktreeNewReport> {
  if (!util::is_valid_slug(opts.slug)) {
    return err(ExitCode::check_failed,
               "invalid slug '" + opts.slug
                 + "': use lowercase alphanumeric, '-', or '_' starting with alphanumeric");
  }
  std::filesystem::path cwd = opts.cwd;
  if (cwd.empty()) {
    std::error_code ec;
    cwd = std::filesystem::current_path(ec);
    if (ec) {
      return err(ExitCode::check_failed, "cannot determine current working directory");
    }
  }

  std::optional<IssueInfo> issue_info;
  if (opts.issue.has_value()) {
    if (*opts.issue <= 0) {
      return err(ExitCode::check_failed, "invalid --issue: must be a positive integer");
    }
    if (!runner.find_in_path("gh").has_value()) {
      return err(ExitCode::check_failed, "gh CLI is required when --issue is specified");
    }
    GitHubClient gh(runner, cwd);
    auto fetched = gh.view_issue(*opts.issue);
    if (!fetched.has_value()) {
      return err(ExitCode::check_failed, fetched.error().message);
    }
    issue_info = std::move(*fetched);
  }

  if (auto pwf_check = resolve_pwf_scripts_dir(); !pwf_check.has_value()) {
    return err(ExitCode::check_failed, pwf_check.error().message);
  }

  GitClient git(runner, cwd);
  auto root_res = git.toplevel();
  if (!root_res.has_value()) {
    return err(ExitCode::check_failed, root_res.error().message);
  }
  auto main_res = git.main_root();
  if (!main_res.has_value()) {
    return err(ExitCode::check_failed, main_res.error().message);
  }
  auto const &root = *root_res;
  auto const &main_root = *main_res;
  auto wroot = current_worktree_root(main_root, opts.root);
  if (!wroot.has_value()) {
    return err(ExitCode::check_failed, wroot.error().message);
  }
  for (auto const &warning : wroot->warnings) {
    err_out << "warning: " << warning << '\n';
  }
  if (!wroot->root.has_value()) {
    return err(ExitCode::refused, "no worktree root is set. Use --root <dir>, or set "
                                    + std::string(kWorktreeRootEnv)
                                    + " or root under [worktree] in .shipkit.toml");
  }
  std::filesystem::path const wt_dir = worktree_dir_for(main_root, opts.slug, wroot->root);
  std::string const branch = "wt/" + opts.slug;

  // Never nest a worktree inside the main checkout or any other registered worktree. Without the
  // list that cannot be checked, so nothing is created.
  auto trees = git.list_worktrees();
  if (!trees.has_value()) {
    return err(ExitCode::check_failed, "cannot list worktrees: " + trees.error().message);
  }
  std::vector<std::filesystem::path> registered{main_root};
  for (auto const &t : *trees) {
    registered.push_back(t.path);
  }
  if (auto conflict = worktree_nesting_conflict(wt_dir, registered); conflict.has_value()) {
    return err(ExitCode::check_failed, *conflict);
  }

  // Landing saves plans in one of these, whatever branch the main checkout is on by then.
  auto common_dir = git.common_dir();
  if (!common_dir.has_value()) {
    return err(ExitCode::check_failed, common_dir.error().message);
  }
  std::error_code wt_ec;
  std::set<std::filesystem::path> saved;
  for (auto const &archive : {main_root / ".planning", *common_dir / ".planning"}) {
    if (std::filesystem::symlink_status(archive, wt_ec).type()
        != std::filesystem::file_type::not_found) {
      auto names = util::detail::list_plan_names(archive);
      if (!names.has_value()) {
        return err(ExitCode::check_failed, names.error());
      }
      saved.merge(*names);
    }
  }

  if (std::filesystem::exists(wt_dir, wt_ec) || wt_ec) {
    return err(ExitCode::check_failed,
               wt_ec ? ("cannot check worktree directory: " + wt_ec.message())
                     : ("worktree directory already exists: " + wt_dir.string()));
  }
  if (wroot->root.has_value()) {
    std::filesystem::create_directories(wt_dir.parent_path(), wt_ec);
    if (wt_ec) {
      return err(ExitCode::check_failed,
                 "cannot create " + wt_dir.parent_path().string() + ": " + wt_ec.message());
    }
  }

  auto branch_exists_res = git.show_ref_exists_checked("refs/heads/" + branch);
  if (!branch_exists_res.has_value()) {
    return err(ExitCode::check_failed, branch_exists_res.error().message);
  }
  bool const branch_exists = *branch_exists_res;
  if (branch_exists && opts.base != "HEAD") {
    return err(ExitCode::check_failed,
               "branch '" + branch + "' already exists; remove it first or omit --base");
  }
  auto add_res = branch_exists ? git.worktree_add(wt_dir, branch)
                               : git.worktree_add(wt_dir, branch, std::string_view(opts.base));
  if (!add_res.has_value()) {
    return err(ExitCode::check_failed, add_res.error().message);
  }

  auto rollback = [&]() {
    GitClient mg(runner, main_root);
    if (auto removed = mg.worktree_remove(wt_dir, true); !removed) {
      err_out << "rollback: " << removed.error().message << '\n';
      return;
    }
    if (!branch_exists && mg.show_ref_exists("refs/heads/" + branch)) {
      (void)mg.branch_delete(branch, true);
    }
    (void)mg.worktree_prune();
  };

  auto pwf_res = init_plan_beside(runner, wt_dir, opts.slug, issue_info, saved);
  if (!pwf_res.has_value()) {
    rollback();
    return err(ExitCode::check_failed, pwf_res.error().message);
  }

  auto ml_res = write_mise_local(wt_dir, pwf_res->plan_id, issue_info);
  if (!ml_res.has_value()) {
    rollback();
    return err(ExitCode::check_failed, ml_res.error().message);
  }

  std::vector<std::string> const clean_mise_unset = {
    "VIRTUAL_ENV",
    "DOTFILES_DOCTOR_SCOPE",
    "MISE_PROJECT_ROOT",
    "MISE_CONFIG_ROOT",
  };
  if (runner.find_in_path("mise").has_value()) {
    ProcessSpec trust_spec;
    trust_spec.argv = {"mise", "trust", "--all"};
    trust_spec.cwd = wt_dir;
    trust_spec.unset_env = clean_mise_unset;
    auto tres = runner.run(trust_spec);
    if (tres.exit_code != 0) {
      rollback();
      return err(
        ExitCode::check_failed,
        "mise trust failed in " + wt_dir.string() + ": "
          + util::truncate_for_error(tres.stderr_str.empty() ? tres.stdout_str : tres.stderr_str));
    }
  }

  auto doc_res = run_plan_doctor(runner, wt_dir, pwf_res->plan_id);
  if (!doc_res.has_value()) {
    rollback();
    return err(ExitCode::check_failed, doc_res.error().message);
  }
  if (!doc_res->empty()) {
    out << *doc_res;
    if (doc_res->back() != '\n') {
      out << '\n';
    }
  }

  auto cfg_res = load_repo_config(wt_dir);
  if (!cfg_res.has_value()) {
    rollback();
    return err(ExitCode::check_failed, cfg_res.error().message);
  }
  std::string post_hook = cfg_res->worktree_post_hook;
  if (post_hook.empty()) {
    if (auto disc = discover_mise_hook(runner, wt_dir, {"worktree:new:post", "worktree:post"});
        disc.has_value()) {
      post_hook = *disc;
    }
  }
  if (!post_hook.empty()) {
    ProcessSpec hook_spec;
    hook_spec.argv = {"sh", "-c", post_hook};
    hook_spec.cwd = wt_dir;
    hook_spec.unset_env = clean_mise_unset;
    hook_spec.set_env = {{"MISE_YES", "1"},
                         {"SHIPKIT_WORKTREE", wt_dir.string()},
                         {"SHIPKIT_PLAN_ID", pwf_res->plan_id}};
    auto hres = runner.run(hook_spec);
    if (hres.exit_code != 0) {
      err_out << "warn: worktree:post hook failed in " << wt_dir.string() << '\n';
    }
  } else {
    std::error_code uvec;
    if (runner.find_in_path("mise").has_value() && std::filesystem::exists(wt_dir / "uv.lock", uvec)
        && !uvec && std::filesystem::exists(wt_dir / "pyproject.toml", uvec) && !uvec) {
      ProcessSpec deps_spec;
      deps_spec.argv = {"mise", "deps", "uv"};
      deps_spec.cwd = wt_dir;
      deps_spec.unset_env = clean_mise_unset;
      deps_spec.set_env = {{"MISE_YES", "1"}};
      if (runner.run(deps_spec).exit_code != 0) {
        err_out << "warn: mise deps uv failed in " << wt_dir.string()
                << "; run it there before hk check\n";
      }
    }
  }

  if (runner.find_in_path("repotools").has_value()) {
    ProcessSpec rt_spec;
    rt_spec.argv = {"repotools", "trust"};
    rt_spec.cwd = root;
    (void)runner.run(rt_spec);
  }

  auto verified = write_worktree_evidence(pwf_res->plan_dir / "worktree-evidence.json", wt_dir,
                                          branch, pwf_res->plan_id, issue_info);
  if (!verified.has_value()) {
    rollback();
    return err(ExitCode::check_failed, verified.error().message);
  }

  if (issue_info.has_value()) {
    out << "Worktree ready: " << wt_dir.string() << " (branch=" << branch
        << ", PLAN_ID=" << pwf_res->plan_id << ", issue=#" << issue_info->number
        << ", verified_at=" << *verified << ")\n";
  } else {
    out << "Worktree ready: " << wt_dir.string() << " (branch=" << branch
        << ", PLAN_ID=" << pwf_res->plan_id << ", verified_at=" << *verified << ")\n";
  }

  WorktreeNewReport report;
  report.worktree_dir = wt_dir;
  report.branch = branch;
  report.plan_id = pwf_res->plan_id;
  if (issue_info.has_value()) {
    report.issue = issue_info->number;
  }
  report.verified_at = *verified;
  return report;
}

auto run_worktree_rm(ProcessRunner &runner, WorktreeRmOptions const &opts, std::ostream &out)
  -> Result<WorktreeRmReport> {
  if (!util::is_valid_slug(opts.slug)) {
    return err(ExitCode::check_failed, "invalid slug '" + opts.slug + "'");
  }
  std::filesystem::path cwd = opts.cwd;
  if (cwd.empty()) {
    std::error_code ec;
    cwd = std::filesystem::current_path(ec);
    if (ec) {
      return err(ExitCode::check_failed, "cannot determine current working directory");
    }
  }
  GitClient git(runner, cwd);
  auto main_res = git.main_root();
  if (!main_res.has_value()) {
    return err(ExitCode::check_failed, main_res.error().message);
  }
  auto const &main_root = *main_res;
  std::string const branch = "wt/" + opts.slug;
  GitClient main_git(runner, main_root);

  // Identity comes from git: the worktree checked out on `wt/<slug>`, wherever it sits (a declared
  // root, the legacy sibling or `<repo>.worktrees/`). A worktree with a detached HEAD, also during a
  // rebase, has no branch, so it counts when it sits at the computed path.
  auto const trees = main_git.list_worktrees();
  auto const common = main_git.common_dir();
  if (!trees || !common) {
    return std::unexpected(!trees ? trees.error() : common.error());
  }
  auto find_tree = [&](auto const &matches) -> WorktreeEntry const * {
    auto const linked = *trees | std::views::drop(1); // The first one is the main checkout.
    auto const found = std::ranges::find_if(linked, matches);
    return found == linked.end() ? nullptr : &*found;
  };
  auto const *tree = find_tree([&](auto const &t) { return t.branch == branch; });
  if (tree == nullptr) {
    auto const root = current_worktree_root(main_root);
    if (!root) {
      return std::unexpected(root.error());
    }
    auto const path = util::normalize_path(worktree_dir_for(main_root, opts.slug, root->root));
    tree =
      find_tree([&](auto const &t) { return !t.branch && util::normalize_path(t.path) == path; });
  }
  if (std::error_code ec; tree == nullptr || !std::filesystem::is_directory(tree->path, ec)) {
    return no_worktree(main_git, branch, *trees, tree);
  }

  WorktreeRmReport report;
  report.worktree_dir = tree->path;
  report.branch = branch;

  // Commits go with the branch when `force` deletes one that is not merged, and with the worktree
  // when its HEAD is detached. So they are listed before anything is removed, and nothing may move
  // after that. The removal refuses a prunable worktree with a message of its own.
  Tips tips;
  if (!tree->prunable) {
    auto found = worktree_tips(main_git, tree->path, branch);
    auto listed = found ? list_lost_commits(main_git, *found, opts.force, report)
                        : std::unexpected(found.error());
    if (!listed) {
      return err(ExitCode::refused, "cannot list the commits that would go with " + branch + ": "
                                      + listed.error().message);
    }
    tips = std::move(*found);
  }
  if (!opts.force && report.lost_commit_count > 0) {
    auto const &newest = report.lost_commits.front();
    return err(ExitCode::refused, tree->path.string() + " has "
                                    + std::to_string(report.lost_commit_count)
                                    + " commit(s) that no branch or remote has, the newest is "
                                    + newest + ". Keep them with git branch <new name> "
                                    + newest.substr(0, newest.find(' ')) + " and run this again");
  }
  auto const unmoved = [&]() -> Result<void> {
    auto const now = worktree_tips(main_git, tree->path, branch);
    if (!now) {
      return std::unexpected(now.error());
    }
    // Without `force`, Git itself keeps a branch that is not merged.
    if (now->detached != tips.detached || (opts.force && *now != tips)) {
      return err(ExitCode::refused,
                 branch + " changed after its commits were listed. Run this again");
    }
    return {};
  };

  auto const name_commits = [&]() -> Result<void> {
    if (!opts.force
        || (tips.branch.empty() && report.lost_commit_count == 0 && tips.operation.empty())) {
      return {};
    }
    out << "worktree:rm: "
        << (tips.branch.empty() ? "there is no branch " + branch
                                : "deleting " + branch + ", last commit " + tips.branch)
        << ". Commits that no other branch or remote has: " << report.lost_commit_count << '\n';
    for (auto const &commit : report.lost_commits) {
      out << "  " << commit << '\n';
    }
    if (auto const more = report.lost_commit_count - std::ssize(report.lost_commits); more > 0) {
      out << "  and " << more << " more\n";
    }
    for (auto const &commit : tips.operation) {
      out << "worktree:rm: goes with the Git operation in progress: " << commit << '\n';
    }
    out << std::flush;
    return out ? Result<void>{} : err(ExitCode::refused, "cannot write the list of the commits");
  };

  // `force` gives up changes in the tree. It says nothing about plans, so they are saved anyway.
  auto rm_res = main_git.worktree_remove(tree->path, opts.force, nullptr, opts.force_live_tabs,
                                         unmoved, main_root / ".planning", true, name_commits);
  if (!rm_res.has_value()) {
    return std::unexpected(rm_res.error());
  }
  report.removed_worktree = true;
  report.saved_plans = std::move(*rm_res);
  if (!tips.branch.empty()) {
    // update-ref does not see that another worktree uses the branch.
    auto const unused =
      opts.force ? check_land_worktrees(main_git, *common, branch, tips.branch, std::nullopt)
                 : Result<void>{};
    auto const del_res = !unused ? unused
                         : opts.force
                           ? main_git.update_ref_delete("refs/heads/" + branch, tips.branch)
                           : main_git.branch_delete(branch, false);
    if (!del_res.has_value()) {
      std::string message = del_res.error().message + ". The worktree is removed";
      for (std::string_view before = ", its plans are in "; auto const &plan : report.saved_plans) {
        message.append(before).append(plan.string());
        before = ", ";
      }
      return err(ExitCode::check_failed, message);
    }
    if (opts.force) {
      main_git.config_remove_section("branch." + branch);
    }
    report.deleted_branch = true;
  }
  return report;
}

auto audit_worktrees(ProcessRunner &runner, std::filesystem::path const &repo,
                     std::optional<std::string> const &base, bool check_dirty,
                     std::optional<std::chrono::steady_clock::time_point> deadline)
  -> Result<std::vector<WorktreeAuditEntry>> {
  if (deadline_expired(deadline)) {
    return err(ExitCode::timeout, "TimeoutError: time budget used up");
  }
  GitClient git(runner, repo, deadline);
  auto trees_res = git.list_worktrees();
  if (!trees_res.has_value()) {
    return err(ExitCode::timeout, trees_res.error().message);
  }
  auto base_res = resolve_bases(git, base);
  if (!base_res.has_value()) {
    return std::unexpected(base_res.error());
  }
  BasesCache bases(git, std::move(*base_res));
  if (auto init_res = bases.init(); !init_res.has_value()) {
    return std::unexpected(init_res.error());
  }
  auto remotes_res = git.remotes();
  if (!remotes_res.has_value()) {
    return std::unexpected(remotes_res.error());
  }
  bool const has_remote = !remotes_res->empty();

  std::unordered_map<std::string, WorktreeEntry const *> by_branch;
  for (auto const &t : *trees_res) {
    if (t.branch.has_value()) {
      by_branch[*t.branch] = &t;
    }
  }

  struct Row {
    std::optional<std::string> branch;
    std::string tip;
    std::string upstream;
    std::string track;
    std::int64_t when = 0;
    WorktreeEntry const *tree = nullptr;
  };
  std::vector<Row> rows;
  auto branch_refs = git.for_each_branch();
  if (!branch_refs.has_value()) {
    return err(ExitCode::timeout, branch_refs.error().message);
  }
  for (auto const &br : *branch_refs) {
    auto it = by_branch.find(br.name);
    rows.push_back(Row{br.name, br.tip, br.upstream, br.track, br.committer_unix,
                       it == by_branch.end() ? nullptr : it->second});
  }
  for (auto const &t : *trees_res) {
    if (deadline_expired(deadline)) {
      return err(ExitCode::timeout, "TimeoutError: time budget used up");
    }
    if (t.branch.has_value() || t.bare || t.head.empty()) {
      continue;
    }
    auto when_res = git.show_commit_unix(t.head);
    if (!when_res.has_value()) {
      if (when_res.error().code == ExitCode::timeout) {
        return std::unexpected(when_res.error());
      }
    }
    rows.push_back(Row{std::nullopt, t.head, "", "", when_res.value_or(0), &t});
  }

  std::vector<std::string> squash_candidates;
  for (auto const &r : rows) {
    if (deadline_expired(deadline)) {
      return err(ExitCode::timeout, "TimeoutError: time budget used up");
    }
    if (!r.branch.has_value() || *r.branch != bases.name()) {
      auto ml_res = bases.in_mainline(r.tip);
      if (!ml_res.has_value()) {
        return std::unexpected(ml_res.error());
      }
      if (!*ml_res) {
        auto mi_res = bases.merged_into(r.tip);
        if (!mi_res.has_value()) {
          return std::unexpected(mi_res.error());
        }
        if (mi_res->empty()) {
          squash_candidates.push_back(r.tip);
        }
      }
    }
  }
  if (auto lp_res = bases.load_patches(squash_candidates); !lp_res.has_value()) {
    return std::unexpected(lp_res.error());
  }

  auto const now_sec = unix_now();
  std::vector<WorktreeAuditEntry> entries;
  entries.reserve(rows.size());
  for (auto const &r : rows) {
    if (deadline_expired(deadline)) {
      return err(ExitCode::timeout, "TimeoutError: time budget used up");
    }
    bool const is_base = r.branch.has_value() && *r.branch == bases.name();
    int local_only = 0;
    if (has_remote) {
      auto cnt_res = git.rev_list_count({r.tip, "--not", "--remotes"});
      if (!cnt_res.has_value()) {
        if (cnt_res.error().code == ExitCode::timeout) {
          return std::unexpected(cnt_res.error());
        }
      } else {
        local_only = static_cast<int>(*cnt_res);
      }
    } else if (!is_base && !bases.refs().empty()) {
      std::vector<std::string> args{r.tip, "--not"};
      args.insert(args.end(), bases.refs().begin(), bases.refs().end());
      auto cnt_res = git.rev_list_count(std::move(args));
      if (!cnt_res.has_value()) {
        if (cnt_res.error().code == ExitCode::timeout) {
          return std::unexpected(cnt_res.error());
        }
      } else {
        local_only = static_cast<int>(*cnt_res);
      }
    }

    std::string status;
    std::string detail;
    int out_local_only = 0;
    std::string merged_into;

    if (!is_base) {
      auto ml_res = bases.in_mainline(r.tip);
      if (!ml_res.has_value()) {
        return std::unexpected(ml_res.error());
      }
      if (*ml_res) {
        status = "no-commits";
        detail = "tip is a commit of the base's own history";
      } else {
        auto mi_res = bases.merged_into(r.tip);
        if (!mi_res.has_value()) {
          return std::unexpected(mi_res.error());
        }
        if (!mi_res->empty()) {
          status = "merged";
          detail = "merged into " + *mi_res;
          merged_into = *mi_res;
        } else {
          auto sq_res = bases.squash_merged(r.tip);
          if (!sq_res.has_value()) {
            return std::unexpected(sq_res.error());
          }
          if (!sq_res->empty()) {
            status = "squash-merged";
            detail = std::move(*sq_res);
            out_local_only = local_only;
          }
        }
      }
    }
    if (status.empty()) {
      if (r.track == "[gone]") {
        status = "upstream-gone";
        detail = "upstream " + r.upstream + " was deleted";
        out_local_only = local_only;
      } else if (local_only > 0) {
        status = "local-only";
        detail = std::to_string(local_only) + " commit(s) on no remote";
        out_local_only = local_only;
      } else if (!r.upstream.empty() && !r.track.empty()) {
        auto beh_res = git.rev_list_count({r.tip + ".." + r.upstream});
        if (!beh_res.has_value()) {
          if (beh_res.error().code == ExitCode::timeout) {
            return std::unexpected(beh_res.error());
          }
        } else if (*beh_res > 0) {
          status = "behind";
          detail = std::to_string(*beh_res) + " commit(s) behind " + r.upstream;
        }
      }
    }
    if (status.empty()) {
      status = is_base ? "base" : "pushed";
    }

    WorktreeAuditEntry entry;
    entry.branch = r.branch;
    if (r.tree != nullptr) {
      entry.worktree = r.tree->path;
      entry.locked = r.tree->locked;
      entry.prunable = r.tree->prunable;
      if (check_dirty) {
        entry.dirty = check_dirty_path(runner, r.tree->path);
        if (entry.dirty == true) {
          entry.dirty_age_days = read_dirty_age(runner, r.tree->path, *trees_res);
        }
      }
    }
    entry.head = r.tip;
    entry.status = std::move(status);
    entry.detail = std::move(detail);
    entry.merged_into = std::move(merged_into);
    entry.local_only = out_local_only;
    entry.age_days = days_since(r.when, now_sec);
    entries.push_back(std::move(entry));
  }
  if (deadline_expired(deadline)) {
    return err(ExitCode::timeout, "TimeoutError: time budget used up");
  }
  return entries;
}

auto prune_merged_worktrees(ProcessRunner &runner, std::filesystem::path const &repo,
                            std::vector<WorktreeAuditEntry> const &entries,
                            std::filesystem::path const &caller_cwd)
  -> Result<WorktreePruneReport> {
  GitClient git(runner, repo);
  auto trees = git.list_worktrees();
  if (!trees.has_value() || trees->empty()) {
    return err(ExitCode::timeout, "failed to list worktrees");
  }
  auto const main_root = util::normalize_path((*trees)[0].path);
  std::set<std::filesystem::path> protected_paths{main_root};
  for (auto const &where : {repo, caller_cwd}) {
    GitClient g(runner, where);
    if (auto top = g.toplevel(); top.has_value()) {
      protected_paths.insert(util::normalize_path(*top));
    }
  }
  std::unordered_map<std::string, std::filesystem::path> checked_out;
  for (auto const &t : *trees) {
    if (t.branch.has_value()) {
      checked_out[*t.branch] = util::normalize_path(t.path);
    }
  }
  std::string const prune_base = prune_base_ref(git);
  GitClient main_git(runner, main_root);

  WorktreePruneReport report;
  // A root that cannot be resolved only narrows the allow-list to the legacy layouts (fail
  // closed); say so once instead of failing the whole prune.
  std::optional<std::filesystem::path> root;
  if (auto root_res = current_worktree_root(main_root); root_res.has_value()) {
    root = root_res->root;
  } else {
    report.kept.push_back("worktree root ignored: " + root_res.error().message);
  }
  for (auto const &entry : entries) {
    if (entry.status != "merged") {
      continue;
    }
    std::string const label = entry_label(entry);
    std::string const reason = prune_blocker(runner, main_git, main_root, root, entry,
                                             protected_paths, checked_out, prune_base);
    if (!reason.empty()) {
      report.kept.push_back(label + ": " + reason);
      continue;
    }
    if (entry.worktree.has_value()) {
      auto rm_res = main_git.worktree_remove(*entry.worktree, false, nullptr, false, {},
                                             main_root / ".planning");
      if (!rm_res.has_value()) {
        report.failed.push_back(label + ": worktree left in place: " + rm_res.error().message);
        continue;
      }
      report.done.push_back("removed worktree " + entry.worktree->string());
    }
    if (entry.branch.has_value()) {
      auto del_res = main_git.update_ref_delete("refs/heads/" + *entry.branch, entry.head);
      if (!del_res.has_value()) {
        report.failed.push_back(label + ": deleting the branch failed: " + del_res.error().message);
        continue;
      }
      main_git.config_remove_section("branch." + *entry.branch);
      report.done.push_back("deleted branch " + *entry.branch);
    }
  }
  return report;
}

auto collect_audit_doctor(ProcessRunner &runner, std::filesystem::path const &repo,
                          double stale_days, double budget_s, std::ostream &out,
                          WorktreeAuditReport *report_out) -> int {
  if (!std::isfinite(budget_s) || budget_s <= 0.0) {
    std::string msg = "worktree-stale: skipped (TimeoutError: time budget used up)";
    out << msg << '\n';
    if (report_out != nullptr) {
      report_out->doctor_summary = msg;
    }
    return 0;
  }
  double const clamped_s = std::min(budget_s, 86400.0);
  auto const dur = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
    std::chrono::duration<double>(clamped_s));
  auto const deadline = std::chrono::steady_clock::now() + dur;
  auto entries_res = audit_worktrees(runner, repo, std::nullopt, false, deadline);
  if (!entries_res.has_value()) {
    std::string msg = "worktree-stale: skipped (" + entries_res.error().message + ")";
    out << msg << '\n';
    if (report_out != nullptr) {
      report_out->doctor_summary = msg;
    }
    return 0;
  }
  std::vector<WorktreeAuditEntry> stale;
  for (auto const &e : *entries_res) {
    if (is_unpushed_entry(e) && e.age_days > stale_days) {
      stale.push_back(e);
    }
  }
  for (auto const &e : stale) {
    std::string where = e.worktree.has_value() ? (" (worktree " + e.worktree->string() + ")") : "";
    std::string gone = (e.status == "upstream-gone") ? (" (" + e.detail + ")") : "";
    std::string wline = "WARNING worktree-stale: " + entry_label(e) + where + ": "
                        + std::to_string(e.local_only) + " commit(s) on no remote" + gone
                        + ", last commit " + std::to_string(static_cast<int>(e.age_days))
                        + "d ago; push it or delete it";
    out << wline << '\n';
    if (report_out != nullptr) {
      report_out->doctor_warnings.push_back(wline);
    }
  }
  std::string summary = std::format(
    "worktree-stale: {} unpushed branch(es) older than {:g} days (of {} branches/worktrees); details: mise run worktree:audit",
    stale.size(), stale_days, entries_res->size());
  out << summary << '\n';
  if (report_out != nullptr) {
    report_out->doctor_summary = summary;
  }
  return 0;
}

auto run_worktree_audit_doctor(ProcessRunner &runner, std::filesystem::path const &repo,
                               double stale_days, double budget_s, std::ostream &out) -> int {
  return collect_audit_doctor(runner, repo, stale_days, budget_s, out, nullptr);
}

auto run_worktree_audit(ProcessRunner &runner, WorktreeAuditOptions const &opts, std::ostream &out,
                        std::ostream &err_out) -> Result<WorktreeAuditReport> {
  std::filesystem::path raw_repo = opts.repo;
  if (raw_repo.empty()) {
    std::error_code ec;
    raw_repo = std::filesystem::current_path(ec);
    if (ec) {
      return err(ExitCode::timeout, "cannot determine current working directory");
    }
  }
  auto const repo = util::normalize_path(raw_repo);
  if (opts.doctor && opts.prune_merged) {
    return err(ExitCode::timeout, "--doctor cannot be combined with --prune-merged");
  }
  if (opts.prune_merged && opts.base.has_value() && !opts.base->empty()) {
    return err(
      ExitCode::timeout,
      "--base cannot be combined with --prune-merged (pruning always verifies against origin/<default>, else the local default)");
  }
  if (opts.doctor) {
    WorktreeAuditReport report;
    GitClient git(runner, repo);
    if (auto mr = git.main_root(); mr.has_value()) {
      report.main_root = *mr;
    }
    (void)collect_audit_doctor(runner, repo, opts.stale_days, opts.budget_s, out, &report);
    return report;
  }
  auto entries_res = audit_worktrees(runner, repo, opts.base, true);
  if (!entries_res.has_value()) {
    return std::unexpected(entries_res.error());
  }
  GitClient git(runner, repo);
  auto trees = git.list_worktrees();
  if (!trees.has_value() || trees->empty()) {
    return err(ExitCode::timeout, "failed to list worktrees");
  }

  WorktreeAuditReport report;
  report.main_root = (*trees)[0].path;
  report.entries = std::move(*entries_res);
  std::sort(report.entries.begin(), report.entries.end(),
            [](WorktreeAuditEntry const &a, WorktreeAuditEntry const &b) {
              if (a.status != b.status) {
                return a.status < b.status;
              }
              return entry_label(a) < entry_label(b);
            });

  out << "worktree:audit " << report.main_root.string() << '\n';
  std::map<std::string, int> counts;
  for (auto const &e : report.entries) {
    out << render_entry(e) << '\n';
    counts[e.status]++;
  }
  std::vector<std::string> count_parts;
  for (auto const &[k, v] : counts) {
    count_parts.push_back(k + "=" + std::to_string(v));
  }
  out << report.entries.size() << " branches/worktrees: " << util::join(count_parts, ", ") << '\n';

  // An unreadable stash fails the audit, but only at the end: it does not change what is pruned.
  auto stashes = read_stashes(git);
  if (stashes.has_value()) {
    for (auto const &s : *stashes) {
      out << std::format("{:<14} {:<40} {:>4}d  {}\n", "stash", s.commit.substr(0, 9),
                         static_cast<int>(s.age_days), s.subject);
    }
    out << "stashes: " << stashes->size() << '\n';
    report.stashes = std::move(*stashes);
  }

  if (!opts.prune_merged) {
    if (counts["merged"] > 0) {
      out
        << "nothing deleted; --prune-merged removes only clean, learn-reviewed wt/* worktrees merged into the default branch (other merged branches are report-only: needs owner approval)\n";
    }
    if (!stashes.has_value()) {
      return std::unexpected(stashes.error());
    }
    return report;
  }

  std::error_code cwd_ec;
  auto caller_cwd = std::filesystem::current_path(cwd_ec);
  if (cwd_ec) {
    caller_cwd = repo;
  }
  auto prune_res = prune_merged_worktrees(runner, repo, report.entries, caller_cwd);
  if (!prune_res.has_value()) {
    return std::unexpected(prune_res.error());
  }
  report.prune = std::move(*prune_res);
  for (auto const &line : report.prune->done) {
    out << "pruned: " << line << '\n';
  }
  for (auto const &line : report.prune->kept) {
    out << "kept: " << line << '\n';
  }
  for (auto const &line : report.prune->failed) {
    out << "failed: " << line << '\n';
  }
  if (!report.prune->failed.empty()) {
    std::string message = "one or more removals failed";
    if (!stashes.has_value()) {
      message += "; " + stashes.error().message;
    }
    err_out << "worktree:audit: " << message << '\n';
    return err(ExitCode::check_failed, message);
  }
  if (!stashes.has_value()) {
    // The report is lost with the error, so the error says what is gone.
    auto error = stashes.error();
    if (!report.prune->done.empty()) {
      error.message += "; pruned before: " + util::join(report.prune->done, ", ");
    }
    return std::unexpected(std::move(error));
  }
  return report;
}

} // namespace shipkit
