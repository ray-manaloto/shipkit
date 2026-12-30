#include "shipkit/pr_land.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "shipkit/config.hpp"
#include "shipkit/git.hpp"
#include "shipkit/github.hpp"
#include "shipkit/herdr_tidy.hpp"
#include "shipkit/learn.hpp"
#include "shipkit/util.hpp"
#include "shipkit/worktree.hpp"

namespace shipkit {
namespace {

auto list_planning_subdirs(std::filesystem::path const &wt_path) -> std::vector<std::string> {
  std::vector<std::string> dirs;
  auto const planning = wt_path / ".planning";
  std::error_code ec;
  if (!std::filesystem::is_directory(planning, ec)) {
    return dirs;
  }
  for (auto const &entry : std::filesystem::directory_iterator(planning, ec)) {
    if (entry.is_directory(ec)) {
      dirs.push_back(entry.path().string());
    }
  }
  std::sort(dirs.begin(), dirs.end());
  return dirs;
}

// Git also reserves branches during a bisect or rebase, even with a detached
// HEAD. These per-worktree records are absent from worktree list --porcelain.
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

} // namespace

auto run_pr_land(ProcessRunner &runner, PrLandOptions const &opts, std::ostream &out,
                 std::ostream &err_out) -> Result<PrLandReport> {
  std::filesystem::path cwd = opts.cwd;
  if (cwd.empty()) {
    std::error_code ec;
    cwd = std::filesystem::current_path(ec);
    if (ec) {
      return err(ExitCode::refused, "cannot determine current working directory");
    }
  }
  GitClient git(runner, cwd);
  auto branch_res = git.current_branch();
  if (!branch_res.has_value()) {
    return err(ExitCode::refused, branch_res.error().message);
  }
  std::string const &branch = *branch_res;
  if (!branch.starts_with("wt/") || branch.size() <= 3) {
    return err(ExitCode::refused,
               "branch '" + branch
                 + "' is not a wt/* branch; run pr:land from the merged worktree");
  }
  std::string const slug = branch.substr(3);

  auto dirty_res = git.status_porcelain(true);
  if (!dirty_res.has_value()) {
    return err(ExitCode::refused, dirty_res.error().message);
  }
  if (!util::trim(*dirty_res).empty()) {
    return err(ExitCode::refused, "uncommitted or untracked files in " + slug
                                    + "; commit or remove them first (they would be lost)");
  }

  auto head_res = git.head_sha();
  auto top_res = git.toplevel();
  if (!head_res.has_value() || !top_res.has_value()) {
    return err(ExitCode::refused, "could not resolve HEAD or worktree path");
  }
  std::string const &head = *head_res;
  std::filesystem::path const &wt_path = *top_res;

  auto main_res = git.main_root();
  if (!main_res.has_value()) {
    return err(ExitCode::refused, main_res.error().message);
  }
  std::filesystem::path const &main_root = *main_res;
  if (util::normalize_path(wt_path) == util::normalize_path(main_root)) {
    return err(ExitCode::refused, "current directory is the main checkout, not a linked worktree");
  }

  auto cfg_res = load_repo_config(wt_path);
  if (!cfg_res.has_value()) {
    return std::unexpected(cfg_res.error());
  }
  auto const &cfg = *cfg_res;

  if (!runner.find_in_path("shipkit-land-gh")) {
    return err(ExitCode::refused,
               "install the repository-scoped shipkit-land-gh helper before landing");
  }
  GitHubClient gh(runner, wt_path, "shipkit-land-gh");
  auto repo_res = gh.detect_repo();
  if (!repo_res.has_value()) {
    return std::unexpected(repo_res.error());
  }
  std::string base_branch = opts.base_branch.value_or(cfg.base_branch);
  if (base_branch.empty()) {
    base_branch = repo_res->default_branch.empty() ? "main" : repo_res->default_branch;
  }

  int pr_number = 0;
  if (opts.pr_number.has_value()) {
    if (*opts.pr_number <= 0) {
      return err(ExitCode::refused, "--pr must be a positive PR number");
    }
    pr_number = *opts.pr_number;
  } else {
    auto found = gh.find_merged_pr(repo_res->name_with_owner, branch);
    if (!found.has_value()) {
      return std::unexpected(found.error());
    }
    if (!found->has_value()) {
      return err(ExitCode::refused, "no merged PR for " + branch);
    }
    pr_number = **found;
  }

  auto pr_res = gh.view_pr(repo_res->name_with_owner, pr_number);
  if (!pr_res.has_value()) {
    return std::unexpected(pr_res.error());
  }
  auto const &pr = *pr_res;
  if (pr.head_ref_name != branch || pr.base_ref_name != base_branch) {
    return err(ExitCode::refused, "#" + std::to_string(pr_number) + " is " + pr.head_ref_name
                                    + " -> " + pr.base_ref_name + ", not " + branch + " -> "
                                    + base_branch);
  }
  if (pr.state != "MERGED" || pr.merge_commit_oid.empty() || pr.merge_commit_oid == "-") {
    return err(ExitCode::refused,
               "#" + std::to_string(pr_number) + " is " + pr.state + ", not MERGED");
  }
  if (pr.head_ref_oid != head) {
    return err(ExitCode::refused,
               "#" + std::to_string(pr_number) + " merged at "
                 + pr.head_ref_oid.substr(0, std::min<std::size_t>(7, pr.head_ref_oid.size()))
                 + " but " + slug + " is at "
                 + head.substr(0, std::min<std::size_t>(7, head.size()))
                 + "; push or drop the extra commits first");
  }

  // 2. Verify post-task-learn review.
  std::string plan_id = read_mise_local_plan_id(wt_path);
  if (plan_id.empty()) {
    plan_id = util::getenv_opt("PLAN_ID").value_or("");
  }
  if (!plan_id.empty() && !util::is_safe_single_name(plan_id)) {
    return err(ExitCode::refused, "invalid PLAN_ID '" + plan_id + "'");
  }
  if (plan_id.empty()) {
    if (auto subdirs = list_planning_subdirs(wt_path); !subdirs.empty()) {
      return err(ExitCode::refused, "PLAN_ID is unknown (no mise.local.toml) but .planning/ holds: "
                                      + util::join(subdirs, " ")
                                      + "; restore mise.local.toml or move those plan files first");
    }
  }
  if (!opts.skip_learn_check) {
    if (pr.first_commit_at.empty()) {
      return err(
        ExitCode::refused,
        "PR #" + std::to_string(pr_number)
          + " returned no commit timestamp; cannot verify post-task-learn review freshness");
    }
    auto rev_res = has_review_for_land(reviews_ledger_path(), plan_id, slug, pr.first_commit_at);
    if (!rev_res.has_value()) {
      return std::unexpected(rev_res.error());
    }
    if (!*rev_res) {
      return err(
        ExitCode::refused,
        "no post-task-learn review recorded for " + slug + " (PLAN_ID "
          + (plan_id.empty() ? "unset" : plan_id) + ") since the first commit of #"
          + std::to_string(pr_number)
          + "; run the post-task-learn skill (mise run learn:record-review --worktree-slug " + slug
          + " --plan-id " + (plan_id.empty() ? "<id>" : plan_id)
          + " ...); only the owner may approve --skip-learn-check");
    }
  } else {
    err_out << "pr:land: WARNING: landing " << slug << " without a recorded learn review\n";
  }

  // 3. Fast-forward the base branch and confirm the merge commit is on it.
  // Each linked worktree resolves the same Git directory. The kernel releases
  // the lock if a landing process exits during fast-forward or cleanup.
  auto common_dir = git.common_dir();
  if (!common_dir) {
    return std::unexpected(common_dir.error());
  }
  struct LandLock {
    int fd;
    ~LandLock() {
      if (fd >= 0) {
        ::close(fd);
      }
    }
  } lock{::open((*common_dir / "shipkit-land.lock").c_str(),
                O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600)};
  if (lock.fd < 0 || ::flock(lock.fd, LOCK_EX | LOCK_NB) != 0) {
    return err(ExitCode::refused, "cannot acquire main checkout landing lock; retry the land");
  }
  GitClient main_git(runner, main_root);

  auto const base_ref = "refs/heads/" + base_branch;
  auto main_branch = main_git.git({"symbolic-ref", "--quiet", "HEAD"});
  if (!main_branch || !main_branch->starts_with("refs/heads/")) {
    return err(ExitCode::refused, "cannot determine the main checkout's branch");
  }
  bool const on_base = *main_branch == base_ref;
  if (on_base) {
    auto main_dirty = main_git.status_porcelain(false);
    if (!main_dirty || !util::trim(*main_dirty).empty()) {
      return err(ExitCode::refused, "main checkout has uncommitted tracked changes");
    }
  }
  auto updated = on_base ? main_git.pull_ff_only("origin", base_branch)
                         : main_git.fetch_ff_only("origin", base_branch);
  if (!updated) {
    return err(updated.error().code, "could not fast-forward " + base_branch + " to origin/"
                                       + base_branch + ": " + updated.error().message);
  }
  auto main_head = main_git.rev_parse(base_ref);
  if (!main_head.has_value()) {
    return err(ExitCode::refused, "could not resolve " + base_ref + " after the update");
  }
  auto origin_head = main_git.rev_parse("refs/remotes/origin/" + base_branch);
  if (!origin_head.has_value()) {
    return err(ExitCode::refused, "could not resolve origin/" + base_branch + " after the update");
  }
  if (*main_head != *origin_head) {
    auto ahead = main_git.log_oneline(*origin_head + ".." + *main_head);
    if (!ahead.has_value()) {
      return err(ExitCode::refused, base_branch + " does not match origin/" + base_branch
                                      + " after the update and could not list local commits");
    }
    return err(ExitCode::refused, base_branch + " does not match origin/" + base_branch
                                    + " after the update. Local commits absent from origin/"
                                    + base_branch + ":\n" + *ahead);
  }
  auto and_res = main_git.is_ancestor_checked(pr.merge_commit_oid, *main_head);
  if (!and_res.has_value()) {
    return std::unexpected(and_res.error());
  }
  if (!*and_res) {
    return err(ExitCode::refused, "merge commit "
                                    + pr.merge_commit_oid.substr(
                                      0, std::min<std::size_t>(7, pr.merge_commit_oid.size()))
                                    + " is not on " + base_branch + " after the update");
  }
  out << "pr:land: #" << pr_number << " merged as "
      << pr.merge_commit_oid.substr(0, std::min<std::size_t>(7, pr.merge_commit_oid.size())) << "; "
      << base_branch << " at " << main_head->substr(0, std::min<std::size_t>(7, main_head->size()))
      << '\n';

  PrLandReport report;
  report.repo = repo_res->name_with_owner;
  report.pr_number = pr_number;
  report.slug = slug;
  report.branch = branch;
  report.base_branch = base_branch;
  report.merge_commit = pr.merge_commit_oid;
  report.main_root = main_root;
  report.plan_id = plan_id;

  // 3a. Optional repo-specific land:post hook (clean env, warn-only).
  if (!on_base) {
    std::string w =
      "pr:land: WARNING: skipping land:post because the main checkout is on another branch";
    err_out << w << '\n';
    report.warnings.push_back(std::move(w));
  } else {
    auto main_cfg = load_repo_config(main_root);
    if (!main_cfg.has_value()) {
      std::string w = "pr:land: WARNING: invalid main .shipkit.toml: " + main_cfg.error().message;
      err_out << w << '\n';
      report.warnings.push_back(std::move(w));
    }
    std::string land_post = main_cfg.has_value() ? main_cfg->land_post_hook : std::string{};
    if (land_post.empty()) {
      if (auto disc = discover_mise_hook(runner, main_root, {"pr:land:post", "land:post"});
          disc.has_value()) {
        land_post = *disc;
      }
    }
    if (!land_post.empty()) {
      ProcessSpec hook_spec;
      hook_spec.argv = {"sh", "-c", land_post};
      hook_spec.cwd = main_root;
      hook_spec.unset_env = {
        "VIRTUAL_ENV",
        "DOTFILES_DOCTOR_SCOPE",
        "MISE_PROJECT_ROOT",
        "MISE_CONFIG_ROOT",
      };
      hook_spec.set_env = {
        {"MISE_YES", "1"},
        {"SHIPKIT_REPO", report.repo},
        {"SHIPKIT_MAIN_ROOT", main_root.string()},
        {"SHIPKIT_BASE", base_branch},
        {"SHIPKIT_PR_NUMBER", std::to_string(pr_number)},
        {"SHIPKIT_MERGE_COMMIT", pr.merge_commit_oid},
      };
      hook_spec.timeout = std::chrono::seconds{600};
      hook_spec.stream_output = opts.stream_output;
      auto hres = runner.run(hook_spec);
      if (hres.exit_code != 0) {
        std::string w = "pr:land: WARNING: land:post hook failed (rc "
                        + std::to_string(hres.exit_code) + "); the land already happened";
        err_out << w << '\n';
        report.warnings.push_back(std::move(w));
      }
    }
  }

  // 4. Preserve plans outside an unrelated checkout, then remove the worktree and branch.
  auto const norm_wt_path = util::normalize_path(wt_path);
  {
    std::error_code ec;
    auto const plan_src = wt_path / ".planning" / plan_id;
    if (!plan_id.empty() && std::filesystem::is_directory(plan_src, ec) && !ec) {
      auto const archive = (on_base ? main_root : *common_dir) / ".planning";
      auto const dst_dir = archive / plan_id;
      // Only this plan folder is saved, so a link to another one is not safe either.
      if (auto safe = util::check_plan_links(plan_src, wt_path, plan_src); !safe.has_value()) {
        return err(ExitCode::refused, "cannot save .planning/" + plan_id + " (" + safe.error()
                                        + "); worktree left in place");
      }
      std::filesystem::create_directories(archive, ec);
      if (ec) {
        return err(ExitCode::refused,
                   "could not create " + archive.string() + "; worktree left in place");
      }
      if (auto copied = util::copy_plan_tree(plan_src, dst_dir); !copied.has_value()) {
        return err(ExitCode::refused, "could not copy .planning/" + plan_id + " to "
                                        + dst_dir.string() + " (" + copied.error()
                                        + "); worktree left in place");
      }
      report.kept_plan_dir = dst_dir;
      out << "pr:land: kept plan files in " << dst_dir.string() << '\n';
    } else if (ec && ec != std::errc::no_such_file_or_directory) {
      return err(ExitCode::refused, "cannot inspect " + plan_src.string() + ": " + ec.message());
    }
  }

  std::error_code cwd_ec;
  auto const proc_cwd = std::filesystem::current_path(cwd_ec);
  if (!cwd_ec) {
    auto const norm_proc = util::normalize_path(proc_cwd);
    if (util::is_inside(norm_proc, norm_wt_path)) {
      std::filesystem::current_path(main_root, cwd_ec);
      if (cwd_ec) {
        return err(ExitCode::refused,
                   "could not chdir to " + main_root.string() + " before removing worktree");
      }
    }
  }
  auto const verify = [&]() -> Result<void> {
    if (auto check = check_land_worktrees(main_git, *common_dir, branch, head, norm_wt_path);
        !check) {
      return err(ExitCode::refused, check.error().message + "; worktree left in place");
    }
    return {};
  };
  if (auto rm_wt = main_git.worktree_remove(wt_path, false, &out, opts.force_live_tabs, verify);
      !rm_wt.has_value()) {
    return err(ExitCode::refused, rm_wt.error().message);
  }
  // A squash leaves the topic outside main's ancestry. The merged PR proves
  // this exact head, but another worktree or writer may have claimed it since.
  auto const removed = "removed worktree " + wt_path.string() + "; ";
  auto const ref = "refs/heads/" + branch;
  auto const incomplete = [&](Error const &error) -> Result<PrLandReport> {
    return err(ExitCode::refused, removed + "did not delete branch " + branch
                                    + " or its configuration: " + error.message);
  };
  if (auto check = check_land_worktrees(main_git, *common_dir, branch, head, std::nullopt);
      !check) {
    return incomplete(check.error());
  }
  if (auto deleted = main_git.update_ref_delete(ref, head); !deleted) {
    return incomplete(deleted.error());
  }

  // Git compares the tip under the ref lock, but a checkout can claim the
  // same tip without changing it. Recover only into a still-absent ref.
  if (auto check = check_land_worktrees(main_git, *common_dir, branch, head, std::nullopt);
      !check) {
    auto restore = main_git.git({"update-ref", "--no-deref", ref, head, ""});
    if (!restore) {
      return err(ExitCode::refused, removed + "could not restore branch " + branch + " at " + head
                                      + "; kept its configuration: " + check.error().message + "; "
                                      + restore.error().message);
    }
    return err(ExitCode::refused, removed + "restored branch " + branch + " at " + head
                                    + " and kept its configuration: " + check.error().message);
  }
  auto const lookup = main_git.run_raw({"show-ref", "--verify", "--quiet", ref});
  if (lookup.timed_out || lookup.exit_code != 1) {
    auto const reason = !lookup.timed_out && lookup.exit_code == 0
                          ? branch + " was recreated"
                          : "cannot verify removal of " + branch;
    return err(ExitCode::refused, removed + reason + "; kept its configuration");
  }
  main_git.config_remove_section("branch." + branch);
  out << "pr:land: removed worktree " << slug << " and branch " << branch << '\n';

  // 4b. Close finished Herdr agent tabs that worked in this worktree (best effort, WARN only).
  if (!opts.no_herdr_tidy && runner.find_in_path("hc").has_value()) {
    HerdrTidyOptions tidy_opts;
    tidy_opts.apply = true;
    tidy_opts.cwd = norm_wt_path;
    auto tidy_res = run_herdr_tidy(runner, tidy_opts, out, err_out);
    if (!tidy_res.has_value()) {
      std::string w =
        "pr:land: WARNING: herdr tab cleanup failed; run 'mise run herdr:tidy' to see what is left";
      err_out << w << '\n';
      report.warnings.push_back(std::move(w));
    }
  }

  // 5. Unpushed branches older than 3 days (warn-only).
  if (!opts.no_audit_warn) {
    std::ostringstream doc_ss;
    (void)run_worktree_audit_doctor(runner, main_root, 3.0, 45.0, doc_ss);
    for (auto const &line : util::split_lines(doc_ss.str())) {
      if (line.starts_with("WARNING")) {
        err_out << line << '\n';
        report.warnings.push_back(line);
      }
    }
  }

  return report;
}

} // namespace shipkit
