#include "shipkit/worktree.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <map>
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
    if (!git.rev_parse(*base + "^{commit}").has_value()) {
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
      if (git.show_ref_exists("refs/heads/" + std::string(cand))
          || (!remote.empty()
              && git.show_ref_exists("refs/remotes/" + remote + "/" + std::string(cand)))) {
        name = std::string(cand);
        break;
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
    if (git.show_ref_exists(r)) {
      refs.push_back(r);
    }
  }
  return BaseResolution{std::move(name), std::move(refs)};
}

class BasesCache {
public:
  BasesCache(GitClient const &git, BaseResolution base_res)
    : git_(git), name_(std::move(base_res.name)), refs_(std::move(base_res.refs)) {
    std::unordered_set<std::string> seen_shas;
    for (auto const &ref : refs_) {
      auto sha = git_.rev_parse(ref + "^{commit}");
      if (sha.has_value() && seen_shas.insert(*sha).second) {
        distinct_.push_back(ref);
      }
    }
  }

  [[nodiscard]] auto name() const noexcept -> std::string const & { return name_; }
  [[nodiscard]] auto refs() const noexcept -> std::vector<std::string> const & { return refs_; }

  [[nodiscard]] auto in_mainline(std::string const &tip) -> bool {
    if (!mainline_loaded_) {
      mainline_loaded_ = true;
      for (auto const &ref : distinct_) {
        if (auto shas = git_.rev_list_first_parent(ref); shas.has_value()) {
          mainline_.insert(shas->begin(), shas->end());
        }
      }
    }
    return mainline_.contains(tip);
  }

  [[nodiscard]] auto merged_into(std::string const &tip) -> std::string const & {
    if (auto it = merged_cache_.find(tip); it != merged_cache_.end()) {
      return it->second;
    }
    std::string found;
    for (auto const &b : refs_) {
      if (git_.is_ancestor(tip, b)) {
        found = b;
        break;
      }
    }
    return merged_cache_.emplace(tip, std::move(found)).first->second;
  }

  [[nodiscard]] auto fork(std::string const &base, std::string const &tip) -> std::string const & {
    std::string key = base + '\0' + tip;
    if (auto it = forks_cache_.find(key); it != forks_cache_.end()) {
      return it->second;
    }
    auto mb = git_.merge_base(base, tip).value_or(std::string{});
    return forks_cache_.emplace(std::move(key), std::move(mb)).first->second;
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
        if (deadline_expired(git_.deadline())) {
          return err(ExitCode::timeout, "TimeoutError: time budget used up");
        }
        auto const &f = fork(base, t);
        if (!f.empty()) {
          fork_set.insert(f);
        }
      }
      if (fork_set.empty()) {
        continue;
      }
      std::vector<std::string> fork_list(fork_set.begin(), fork_set.end());
      std::string floor_sha = fork_list[0];
      if (fork_list.size() > 1) {
        floor_sha = git_.merge_base_octopus(fork_list).value_or(std::string{});
      }
      std::string range = floor_sha.empty() ? base : (floor_sha + ".." + base);
      auto log_res = git_.run_raw(
        {"log", "--no-merges", "--no-ext-diff", "--no-color", "-p", "--format=commit %H", range});
      if (log_res.timed_out || deadline_expired(git_.deadline())) {
        return err(ExitCode::timeout, "TimeoutError: time budget used up");
      }
      auto pairs = git_.patch_ids(log_res.stdout_str)
                     .value_or(std::vector<std::pair<std::string, std::string>>{});
      auto &index = patches_[base];
      for (auto const &[pid, commit] : pairs) {
        index.try_emplace(pid, commit);
      }
    }
    return {};
  }

  [[nodiscard]] auto squash_merged(std::string const &tip) -> std::string {
    for (auto const &base : distinct_) {
      auto const &fk = fork(base, tip);
      if (fk.empty()) {
        continue;
      }
      auto base_it = patches_.find(base);
      if (base_it == patches_.end() || base_it->second.empty()) {
        continue;
      }
      auto landed = [&](std::string const &pid) -> std::string {
        auto it = base_it->second.find(pid);
        if (it == base_it->second.end()) {
          return "";
        }
        if (!git_.is_ancestor(it->second, fk)) {
          return it->second;
        }
        return "";
      };
      auto count_res = git_.rev_list_count({"--no-merges", fk + ".." + tip});
      if (!count_res.has_value()) {
        continue;
      }
      auto const count = static_cast<std::size_t>(*count_res);
      auto mine_log = git_.run_raw({"log", "--no-merges", "--no-ext-diff", "--no-color", "-p",
                                    "--format=commit %H", fk + ".." + tip});
      auto mine = git_.patch_ids(mine_log.stdout_str)
                    .value_or(std::vector<std::pair<std::string, std::string>>{});
      if (!mine.empty() && mine.size() == count) {
        bool all_landed = true;
        for (auto const &[pid, _] : mine) {
          if (landed(pid).empty()) {
            all_landed = false;
            break;
          }
        }
        if (all_landed) {
          return "all " + std::to_string(count) + " commit(s) cherry-picked into " + base;
        }
      }
      auto whole_diff = git_.run_raw({"diff", "--no-ext-diff", "--no-color", fk, tip});
      auto whole = git_.patch_ids(whole_diff.stdout_str)
                     .value_or(std::vector<std::pair<std::string, std::string>>{});
      if (!whole.empty()) {
        auto commit = landed(whole[0].first);
        if (!commit.empty()) {
          return "squash of " + std::to_string(count) + " commit(s) matches " + base + " "
                 + commit.substr(0, std::min<std::size_t>(9, commit.size())) + " (patch-id)";
        }
      }
    }
    return "";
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
    notes.push_back("dirty");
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
  std::string want;
  if (remotes_res.has_value() && !remotes_res->empty()) {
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

auto allowlist_blocker(std::filesystem::path const &main_root, WorktreeAuditEntry const &e)
  -> std::string {
  if (!e.branch.has_value() || !e.branch->starts_with("wt/") || e.branch->size() <= 3) {
    return std::string(kNeedsOwner);
  }
  if (!e.worktree.has_value()) {
    return std::string(kNeedsOwner) + "; no worktree, so no PLAN_ID to check";
  }
  std::string slug = e.branch->substr(3);
  auto const sibling = main_root.parent_path() / (main_root.filename().string() + "-" + slug);
  if (util::normalize_path(*e.worktree) != util::normalize_path(sibling)) {
    return std::string(kNeedsOwner) + "; worktree is not " + sibling.string();
  }
  return "";
}

auto prune_blocker(ProcessRunner &runner, GitClient const &main_git,
                   std::filesystem::path const &main_root, WorktreeAuditEntry const &e,
                   std::set<std::filesystem::path> const &protected_paths,
                   std::unordered_map<std::string, std::filesystem::path> const &checked_out,
                   std::string_view prune_base) -> std::string {
  if (auto b = allowlist_blocker(main_root, e); !b.empty()) {
    return b;
  }
  if (prune_base.empty()) {
    return "no origin/<default> (or local default) ref to verify the merge against";
  }
  if (!main_git.is_ancestor(e.head, prune_base)) {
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
  if (!std::filesystem::is_directory(*e.worktree)) {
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
  if (!has_review_for_plan(reviews_ledger_path(), plan_id)) {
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

auto run_worktree_new(ProcessRunner &runner, WorktreeNewOptions const &opts, std::ostream &out,
                      std::ostream &err_out) -> Result<WorktreeNewReport> {
  if (!util::is_valid_slug(opts.slug)) {
    return err(ExitCode::check_failed,
               "invalid slug '" + opts.slug
                 + "': use lowercase alphanumeric, '-', or '_' starting with alphanumeric");
  }

  std::optional<IssueInfo> issue_info;
  if (opts.issue.has_value()) {
    if (*opts.issue <= 0) {
      return err(ExitCode::check_failed, "invalid --issue: must be a positive integer");
    }
    if (!runner.find_in_path("gh").has_value()) {
      return err(ExitCode::check_failed, "gh CLI is required when --issue is specified");
    }
    GitHubClient gh(runner, opts.cwd);
    auto fetched = gh.view_issue(*opts.issue);
    if (!fetched.has_value()) {
      return err(ExitCode::check_failed, fetched.error().message);
    }
    issue_info = std::move(*fetched);
  }

  if (auto pwf_check = resolve_pwf_scripts_dir(); !pwf_check.has_value()) {
    return err(ExitCode::check_failed, pwf_check.error().message);
  }

  GitClient git(runner, opts.cwd);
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
  std::string const repo_name = main_root.filename().string();
  std::filesystem::path const wt_dir = main_root.parent_path() / (repo_name + "-" + opts.slug);
  std::string const branch = "wt/" + opts.slug;

  if (std::filesystem::exists(wt_dir)) {
    return err(ExitCode::check_failed, "worktree directory already exists: " + wt_dir.string());
  }

  bool const branch_exists = git.show_ref_exists("refs/heads/" + branch);
  auto add_res = branch_exists ? git.worktree_add(wt_dir, branch)
                               : git.worktree_add(wt_dir, branch, std::string_view(opts.base));
  if (!add_res.has_value()) {
    return err(ExitCode::check_failed, add_res.error().message);
  }

  auto pwf_res = init_worktree_plan(runner, wt_dir, opts.slug, issue_info);
  if (!pwf_res.has_value()) {
    return err(ExitCode::check_failed, pwf_res.error().message);
  }

  auto ml_res = write_mise_local(wt_dir, pwf_res->plan_id, issue_info);
  if (!ml_res.has_value()) {
    return err(ExitCode::check_failed, ml_res.error().message);
  }

  if (runner.find_in_path("mise").has_value()) {
    ProcessSpec trust_spec;
    trust_spec.argv = {"mise", "trust", wt_dir.string()};
    trust_spec.cwd = wt_dir;
    (void)runner.run(trust_spec);
  }

  auto doc_res = run_plan_doctor(runner, wt_dir, pwf_res->plan_id);
  if (!doc_res.has_value()) {
    return err(ExitCode::check_failed, doc_res.error().message);
  }
  if (!doc_res->empty()) {
    out << *doc_res;
    if (doc_res->back() != '\n') {
      out << '\n';
    }
  }

  auto cfg_res = load_repo_config(wt_dir);
  std::string post_hook = cfg_res.has_value() ? cfg_res->worktree_post_hook : std::string{};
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
    hook_spec.set_env = {{"MISE_YES", "1"},
                         {"SHIPKIT_WORKTREE", wt_dir.string()},
                         {"SHIPKIT_PLAN_ID", pwf_res->plan_id}};
    auto hres = runner.run(hook_spec);
    if (hres.exit_code != 0) {
      err_out << "warn: worktree:post hook failed in " << wt_dir.string() << '\n';
    }
  } else if (runner.find_in_path("mise").has_value() && std::filesystem::exists(wt_dir / "uv.lock")
             && std::filesystem::exists(wt_dir / "pyproject.toml")) {
    ProcessSpec deps_spec;
    deps_spec.argv = {"mise", "deps", "uv"};
    deps_spec.cwd = wt_dir;
    deps_spec.set_env = {{"MISE_YES", "1"}};
    if (runner.run(deps_spec).exit_code != 0) {
      err_out << "warn: mise deps uv failed in " << wt_dir.string()
              << "; run it there before hk check\n";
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

auto run_worktree_rm(ProcessRunner &runner, WorktreeRmOptions const &opts)
  -> Result<WorktreeRmReport> {
  if (!util::is_valid_slug(opts.slug)) {
    return err(ExitCode::check_failed, "invalid slug '" + opts.slug + "'");
  }
  GitClient git(runner, opts.cwd);
  auto main_res = git.main_root();
  if (!main_res.has_value()) {
    return err(ExitCode::check_failed, main_res.error().message);
  }
  auto const &main_root = *main_res;
  std::filesystem::path const wt_dir =
    main_root.parent_path() / (main_root.filename().string() + "-" + opts.slug);
  std::string const branch = "wt/" + opts.slug;

  WorktreeRmReport report;
  report.worktree_dir = wt_dir;
  report.branch = branch;

  GitClient main_git(runner, main_root);
  if (std::filesystem::is_directory(wt_dir)) {
    auto rm_res = main_git.worktree_remove(wt_dir, opts.force);
    if (!rm_res.has_value()) {
      return err(ExitCode::check_failed, rm_res.error().message);
    }
    report.removed_worktree = true;
  }
  if (main_git.show_ref_exists("refs/heads/" + branch)) {
    auto del_res = main_git.branch_delete(branch, opts.force);
    if (!del_res.has_value()) {
      return err(ExitCode::check_failed, del_res.error().message);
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
  auto remotes_res = git.remotes();
  bool const has_remote = remotes_res.has_value() && !remotes_res->empty();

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
    auto when = git.show_commit_unix(t.head).value_or(0);
    rows.push_back(Row{std::nullopt, t.head, "", "", when, &t});
  }

  std::vector<std::string> squash_candidates;
  for (auto const &r : rows) {
    if (deadline_expired(deadline)) {
      return err(ExitCode::timeout, "TimeoutError: time budget used up");
    }
    if ((!r.branch.has_value() || *r.branch != bases.name()) && !bases.in_mainline(r.tip)
        && bases.merged_into(r.tip).empty()) {
      squash_candidates.push_back(r.tip);
    }
  }
  if (auto lp_res = bases.load_patches(squash_candidates); !lp_res.has_value()) {
    return std::unexpected(lp_res.error());
  }

  auto const now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
  std::vector<WorktreeAuditEntry> entries;
  entries.reserve(rows.size());
  for (auto const &r : rows) {
    if (deadline_expired(deadline)) {
      return err(ExitCode::timeout, "TimeoutError: time budget used up");
    }
    bool const is_base = r.branch.has_value() && *r.branch == bases.name();
    int local_only = 0;
    if (has_remote) {
      local_only = static_cast<int>(git.rev_list_count({r.tip, "--not", "--remotes"}).value_or(0));
    } else if (!is_base && !bases.refs().empty()) {
      std::vector<std::string> args{r.tip, "--not"};
      args.insert(args.end(), bases.refs().begin(), bases.refs().end());
      local_only = static_cast<int>(git.rev_list_count(std::move(args)).value_or(0));
    }

    std::string status;
    std::string detail;
    int out_local_only = 0;
    std::string merged_into;

    if (!is_base) {
      if (bases.in_mainline(r.tip)) {
        status = "no-commits";
        detail = "tip is a commit of the base's own history";
      } else if (auto const &m = bases.merged_into(r.tip); !m.empty()) {
        status = "merged";
        detail = "merged into " + m;
        merged_into = m;
      } else if (auto sq = bases.squash_merged(r.tip); !sq.empty()) {
        status = "squash-merged";
        detail = std::move(sq);
        out_local_only = local_only;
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
        auto behind = git.rev_list_count({r.tip + ".." + r.upstream}).value_or(0);
        if (behind > 0) {
          status = "behind";
          detail = std::to_string(behind) + " commit(s) behind " + r.upstream;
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
      }
    }
    entry.head = r.tip;
    entry.status = std::move(status);
    entry.detail = std::move(detail);
    entry.merged_into = std::move(merged_into);
    entry.local_only = out_local_only;
    entry.age_days = std::max(0.0, static_cast<double>(now_sec - r.when) / kDaySeconds);
    entries.push_back(std::move(entry));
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
  for (auto const &entry : entries) {
    if (entry.status != "merged") {
      continue;
    }
    std::string const label = entry_label(entry);
    std::string const reason =
      prune_blocker(runner, main_git, main_root, entry, protected_paths, checked_out, prune_base);
    if (!reason.empty()) {
      report.kept.push_back(label + ": " + reason);
      continue;
    }
    if (entry.worktree.has_value()) {
      auto const planning = *entry.worktree / ".planning";
      std::error_code ec;
      if (std::filesystem::is_directory(planning, ec)) {
        for (auto const &p : std::filesystem::directory_iterator(planning, ec)) {
          if (p.is_directory(ec)) {
            auto dst = main_root / ".planning" / p.path().filename();
            std::filesystem::create_directories(dst.parent_path(), ec);
            std::filesystem::copy(p.path(), dst,
                                  std::filesystem::copy_options::recursive
                                    | std::filesystem::copy_options::overwrite_existing,
                                  ec);
          }
        }
      }
      auto rm_res = main_git.worktree_remove(*entry.worktree, false);
      if (!rm_res.has_value()) {
        report.failed.push_back(label + ": git worktree remove failed: " + rm_res.error().message);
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

auto run_worktree_audit_doctor(ProcessRunner &runner, std::filesystem::path const &repo,
                               double stale_days, double budget_s, std::ostream &out) -> int {
  if (budget_s <= 0.0) {
    out << "worktree-stale: skipped (TimeoutError: time budget used up)\n";
    return 0;
  }
  auto const dur = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
    std::chrono::duration<double>(budget_s));
  auto const deadline = std::chrono::steady_clock::now() + dur;
  auto entries_res = audit_worktrees(runner, repo, std::nullopt, false, deadline);
  if (!entries_res.has_value()) {
    out << "worktree-stale: skipped (" << entries_res.error().message << ")\n";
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
    out << "WARNING worktree-stale: " << entry_label(e) << where << ": " << e.local_only
        << " commit(s) on no remote" << gone << ", last commit " << static_cast<int>(e.age_days)
        << "d ago; push it or delete it\n";
  }
  out << std::format(
    "worktree-stale: {} unpushed branch(es) older than {:g} days (of {} branches/worktrees); details: mise run worktree:audit\n",
    stale.size(), stale_days, entries_res->size());
  return 0;
}

auto run_worktree_audit(ProcessRunner &runner, WorktreeAuditOptions const &opts, std::ostream &out,
                        std::ostream &err_out) -> Result<WorktreeAuditReport> {
  auto const repo = util::normalize_path(opts.repo);
  if (opts.prune_merged && opts.base.has_value() && !opts.base->empty()) {
    return err(
      ExitCode::timeout,
      "--base cannot be combined with --prune-merged (pruning always verifies against origin/<default>, else the local default)");
  }
  if (opts.doctor) {
    (void)run_worktree_audit_doctor(runner, repo, opts.stale_days, opts.budget_s, out);
    return WorktreeAuditReport{};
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

  if (!opts.prune_merged) {
    if (counts["merged"] > 0) {
      out
        << "nothing deleted; --prune-merged removes only clean, learn-reviewed wt/* worktrees merged into origin/main (other merged branches are report-only: needs owner approval)\n";
    }
    return report;
  }

  auto prune_res =
    prune_merged_worktrees(runner, repo, report.entries, std::filesystem::current_path());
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
    err_out << "worktree:audit: one or more removals failed\n";
    return err(ExitCode::check_failed, "one or more removals failed");
  }
  return report;
}

} // namespace shipkit
