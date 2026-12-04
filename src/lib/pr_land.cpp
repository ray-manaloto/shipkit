#include "shipkit/pr_land.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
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

  // 3. Fast-forward the main checkout and confirm the merge commit is on it.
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

  auto main_branch = main_git.current_branch();
  if (!main_branch.has_value() || *main_branch != base_branch) {
    return err(ExitCode::refused,
               "main checkout " + main_root.string() + " is not on " + base_branch);
  }
  auto main_dirty = main_git.status_porcelain(false);
  if (!main_dirty.has_value() || !util::trim(*main_dirty).empty()) {
    return err(ExitCode::refused, "main checkout has uncommitted tracked changes");
  }
  if (auto pull_res = main_git.pull_ff_only("origin", base_branch); !pull_res.has_value()) {
    if (pull_res.error().code == ExitCode::timeout) {
      return std::unexpected(pull_res.error());
    }
    return err(pull_res.error().code, "could not fast-forward " + main_root.string() + " to origin/"
                                        + base_branch + ": " + pull_res.error().message);
  }
  auto main_head = main_git.rev_parse("HEAD");
  if (!main_head.has_value()) {
    return err(ExitCode::refused, "could not resolve " + base_branch + " HEAD after the pull");
  }
  auto origin_head = main_git.rev_parse("refs/remotes/origin/" + base_branch);
  if (!origin_head.has_value()) {
    return err(ExitCode::refused, "could not resolve origin/" + base_branch + " after the pull");
  }
  if (*main_head != *origin_head) {
    auto ahead = main_git.log_oneline(*origin_head + ".." + *main_head);
    if (!ahead.has_value()) {
      return err(ExitCode::refused, base_branch + " does not match origin/" + base_branch
                                      + " after the pull and could not list local commits");
    }
    return err(ExitCode::refused, base_branch + " does not match origin/" + base_branch
                                    + " after the pull. Local commits absent from origin/"
                                    + base_branch + ":\n" + *ahead);
  }
  auto and_res = main_git.is_ancestor_checked(pr.merge_commit_oid, "HEAD");
  if (!and_res.has_value()) {
    return std::unexpected(and_res.error());
  }
  if (!*and_res) {
    return err(ExitCode::refused, "merge commit "
                                    + pr.merge_commit_oid.substr(
                                      0, std::min<std::size_t>(7, pr.merge_commit_oid.size()))
                                    + " is not on " + base_branch + " after the pull");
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

  // 4. Preserve git-ignored plan files, then remove the worktree and branch.
  auto const norm_wt_path = util::normalize_path(wt_path);
  {
    std::error_code ec;
    auto const plan_src = wt_path / ".planning" / plan_id;
    if (!plan_id.empty() && std::filesystem::is_directory(plan_src, ec) && !ec) {
      auto dst_dir = main_root / ".planning" / plan_id;
      std::filesystem::create_directories(main_root / ".planning", ec);
      if (ec) {
        return err(ExitCode::refused, "could not create " + (main_root / ".planning").string()
                                        + "; worktree left in place");
      }
      std::filesystem::copy(plan_src, dst_dir,
                            std::filesystem::copy_options::recursive
                              | std::filesystem::copy_options::overwrite_existing,
                            ec);
      if (ec) {
        return err(ExitCode::refused, "could not copy .planning/" + plan_id + " to "
                                        + dst_dir.string() + "; worktree left in place");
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
  if (auto rm_wt = main_git.worktree_remove(wt_path, false, &out, opts.force_live_tabs);
      !rm_wt.has_value()) {
    return err(ExitCode::refused, rm_wt.error().message);
  }
  if (main_git.show_ref_exists("refs/heads/" + branch)) {
    if (auto del_br = main_git.branch_delete(branch, false); !del_br.has_value()) {
      return err(ExitCode::refused, del_br.error().message);
    }
  }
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
