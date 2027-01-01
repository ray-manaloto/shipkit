#include "shipkit/pr_ship.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <ranges>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "shipkit/config.hpp"
#include "shipkit/git.hpp"
#include "shipkit/util.hpp"

namespace shipkit {
namespace {

// A branch name as one shell word. Single quotes, so an interactive shell expands nothing.
auto shell_word(std::string_view word) -> std::string {
  auto const plain = [](unsigned char c) {
    return std::isalnum(c) != 0 || c == '-' || c == '_' || c == '.' || c == '/';
  };
  if (!word.empty() && std::ranges::all_of(word, plain)) {
    return std::string(word);
  }
  std::string quoted = "'";
  for (char const c : word) {
    if (c == '\'') {
      quoted += "'\\''";
    } else {
      quoted += c;
    }
  }
  return quoted + "'";
}

auto short_sha(std::string_view sha) -> std::string {
  return std::string(sha.substr(0, std::min<std::size_t>(7, sha.size())));
}

// The status of a check whose run was started again and that is not listed yet.
constexpr std::string_view kRunAgain = "run again";

// Every run of one check name from one workflow, the newest first.
using CheckRuns = std::vector<CheckRun const *>;

auto is_skip(CheckRun const *run) -> bool {
  return run->status == "completed"
         && (run->conclusion == "skipped" || run->conclusion == "neutral");
}

// The name with the result of each of its runs: `lint (skipped; older run: failure)`.
auto with_results(std::string const &name, CheckRuns const &runs) -> std::string {
  std::vector<std::string> results;
  for (auto const *run : runs) {
    results.push_back(run->status != "completed" ? run->status
                      : run->conclusion.empty()  ? "no result"
                                                 : run->conclusion);
  }
  std::string text = name + " (" + results.front();
  if (results.size() > 1) {
    text += results.size() == 2 ? "; older run: " : "; older runs: ";
    text += util::join(std::vector<std::string>(results.begin() + 1, results.end()), ", ");
  }
  return text + ")";
}

auto lists(std::vector<std::string> const &names, std::string const &name) -> bool {
  return std::ranges::find(names, name) != names.end();
}

auto run_local_gates(ProcessRunner &runner, std::filesystem::path const &repo_root,
                     ShipConfig const &cfg, PrShipOptions const &opts,
                     std::optional<std::filesystem::path> const &resolved_body_file,
                     std::string_view repo_name, std::string_view branch,
                     std::string_view base_branch, std::string_view head_sha) -> Result<void> {
  std::string hook = cfg.ship_gates_hook;
  if (hook.empty()) {
    if (auto disc = discover_mise_hook(runner, repo_root, {"pr:ship:gates", "ship:gates"});
        disc.has_value()) {
      hook = *disc;
    }
  }
  if (hook.empty()) {
    std::error_code ec;
    if (std::filesystem::exists(repo_root / "hk.pkl", ec)) {
      if (!runner.find_in_path("hk").has_value()) {
        return err(ExitCode::refused, "hk.pkl exists but hk is not on PATH");
      }
      hook = "hk check --all";
    }
  }
  if (hook.empty()) {
    return {};
  }

  ProcessSpec spec;
  spec.argv = {"sh", "-c", hook};
  spec.cwd = repo_root;
  spec.stream_output = opts.stream_output;
  spec.set_env = {
    {"SHIPKIT_REPO", std::string(repo_name)},
    {"SHIPKIT_BRANCH", std::string(branch)},
    {"SHIPKIT_BASE", std::string(base_branch)},
    {"SHIPKIT_HEAD", std::string(head_sha)},
  };
  if (opts.title.has_value()) {
    spec.set_env.emplace_back("SHIPKIT_PR_TITLE", *opts.title);
  } else {
    spec.unset_env.emplace_back("SHIPKIT_PR_TITLE");
  }
  if (resolved_body_file.has_value()) {
    spec.set_env.emplace_back("SHIPKIT_PR_BODY_FILE", resolved_body_file->string());
  } else {
    spec.unset_env.emplace_back("SHIPKIT_PR_BODY_FILE");
  }
  auto res = runner.run(spec);
  if (res.exit_code != 0) {
    return err(ExitCode::check_failed,
               "local gates failed (exit " + std::to_string(res.exit_code) + ")");
  }
  return {};
}

} // namespace

auto run_pr_ship(ProcessRunner &runner, PrShipOptions const &opts, std::ostream &out,
                 std::ostream &err_out) -> Result<PrShipReport> {
  std::filesystem::path cwd = opts.cwd;
  if (cwd.empty()) {
    std::error_code ec;
    cwd = std::filesystem::current_path(ec);
    if (ec) {
      return err(ExitCode::refused, "cannot determine current working directory");
    }
  }

  std::optional<std::filesystem::path> resolved_body_file;
  if (opts.body_file.has_value() && !opts.body_file->empty()) {
    resolved_body_file = opts.body_file->is_relative() ? (cwd / *opts.body_file) : *opts.body_file;
    std::error_code bec;
    if (!std::filesystem::is_regular_file(*resolved_body_file, bec) || bec) {
      return err(ExitCode::refused, "PR body file does not exist: " + resolved_body_file->string());
    }
  }

  GitClient git(runner, cwd);
  auto top_res = git.toplevel();
  if (!top_res.has_value()) {
    return err(ExitCode::refused, top_res.error().message);
  }
  auto const &repo_root = *top_res;
  auto cfg_res = load_repo_config(repo_root);
  if (!cfg_res.has_value()) {
    return std::unexpected(cfg_res.error());
  }
  auto const &cfg = *cfg_res;

  std::string const wait_timeout =
    opts.wait_timeout.value_or(!cfg.wait_timeout.empty() ? cfg.wait_timeout : std::string("10m"));
  int const max_waits = opts.max_waits.value_or(cfg.max_waits);
  if (max_waits < 0) {
    return err(ExitCode::refused, "--max-waits must be non-negative");
  }
  if (auto dur = parse_duration_seconds(wait_timeout); !dur.has_value()) {
    return std::unexpected(dur.error());
  }

  // 1. Preflight: a clean wt/* branch, never main. Repository-level allow_auto_merge is only a
  // capability: warn and proceed; the per-PR auto-merge check below still refuses an actual
  // auto-merge request on this PR, because shipkit merges directly.
  auto branch_res = git.current_branch();
  if (!branch_res.has_value()) {
    return err(ExitCode::refused, branch_res.error().message);
  }
  std::string const &branch = *branch_res;
  if (!branch.starts_with("wt/") || branch.size() <= 3) {
    return err(ExitCode::refused, "branch '" + branch + "' is not a wt/* branch");
  }
  auto status_res = git.status_porcelain(false);
  if (!status_res.has_value()) {
    return err(ExitCode::refused, status_res.error().message);
  }
  if (!util::trim(*status_res).empty()) {
    return err(ExitCode::refused, "uncommitted tracked changes; commit them first");
  }

  GitHubClient gh(runner, repo_root);
  auto repo_res = gh.detect_repo();
  if (!repo_res.has_value()) {
    return std::unexpected(repo_res.error());
  }
  if (repo_res->allow_auto_merge) {
    err_out << "pr:ship: WARNING: repo allow_auto_merge is on; proceeding (an actual "
               "auto-merge request on the PR still refuses below)\n";
  }

  std::string base_branch = opts.base_branch.value_or(cfg.base_branch);
  if (base_branch.empty()) {
    base_branch = repo_res->default_branch.empty() ? "main" : repo_res->default_branch;
  }

  std::string author_email = opts.author_email.value_or(cfg.author_email);
  if (author_email.empty()) {
    auto email_res = gh.detect_noreply_email(git);
    if (!email_res.has_value()) {
      return std::unexpected(email_res.error());
    }
    author_email = *email_res;
  }

  auto initial_head = git.head_sha();
  if (!initial_head.has_value()) {
    return err(ExitCode::refused, initial_head.error().message);
  }

  // Without a title and a body only an open PR can be shipped, so look before the gates and the
  // push. When this lookup fails, the one after the push decides.
  bool const can_open_pr =
    opts.title.has_value() && !opts.title->empty() && resolved_body_file.has_value();
  auto const no_open_pr = [&] {
    return err(ExitCode::refused,
               "no open PR for " + branch + "; pass --title and --body-file to open one");
  };
  if (!can_open_pr) {
    auto const found = gh.find_open_pr(repo_res->name_with_owner, branch);
    if (found.has_value() && !found->has_value()) {
      return no_open_pr();
    }
  }

  // 2. Local gates on the exact head.
  if (!opts.skip_local_gates) {
    auto gate_res = run_local_gates(runner, repo_root, cfg, opts, resolved_body_file,
                                    repo_res->name_with_owner, branch, base_branch, *initial_head);
    if (!gate_res.has_value()) {
      return std::unexpected(gate_res.error());
    }
  }

  auto head_res = git.head_sha();
  if (!head_res.has_value()) {
    return err(ExitCode::refused, head_res.error().message);
  }
  std::string const &head = *head_res;
  if (head != *initial_head) {
    return err(ExitCode::refused,
               "HEAD changed during local gates; re-run pr:ship on clean commit");
  }
  auto post_status = git.status_porcelain(false);
  if (!post_status.has_value()) {
    return err(ExitCode::refused, post_status.error().message);
  }
  if (!util::trim(*post_status).empty()) {
    return err(ExitCode::refused, "local gates left uncommitted tracked changes; commit or revert");
  }

  // 3. Push and find or open the PR.
  auto push_res = git.push_head("origin", branch);
  if (!push_res.has_value()) {
    return std::unexpected(push_res.error());
  }

  auto open_pr = gh.find_open_pr(repo_res->name_with_owner, branch);
  if (!open_pr.has_value()) {
    return std::unexpected(open_pr.error());
  }
  int pr_number = 0;
  if (open_pr->has_value()) {
    pr_number = **open_pr;
  } else {
    if (!can_open_pr) {
      return no_open_pr();
    }
    auto created = gh.create_pr(repo_res->name_with_owner, base_branch, branch, *opts.title,
                                *resolved_body_file);
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    pr_number = *created;
  }

  auto pr_view = gh.view_pr(repo_res->name_with_owner, pr_number);
  if (!pr_view.has_value()) {
    return std::unexpected(pr_view.error());
  }
  if (pr_view->state != "OPEN") {
    return err(ExitCode::refused,
               "#" + std::to_string(pr_number) + " is " + pr_view->state + ", not OPEN");
  }
  if (pr_view->base_ref_name != base_branch) {
    return err(ExitCode::refused, "#" + std::to_string(pr_number) + " targets "
                                    + pr_view->base_ref_name + ", expected " + base_branch);
  }
  if (pr_view->head_ref_oid != head) {
    // GitHub's PR head can lag the push. First prove origin still has our commit (else someone
    // else moved the branch and waiting is pointless), then wait on events for the PR to catch up.
    auto remote_tip = git.ls_remote_ref("origin", "refs/heads/" + branch);
    if (!remote_tip.has_value()) {
      return std::unexpected(remote_tip.error());
    }
    if (!remote_tip->has_value() || **remote_tip != head) {
      return err(ExitCode::refused,
                 "origin/" + branch + " is "
                   + (remote_tip->has_value() ? short_sha(**remote_tip) : std::string("missing"))
                   + ", expected " + short_sha(head)
                   + "; the branch moved after the push (another pusher?), re-run pr:ship");
    }
    out << "pr:ship: #" << pr_number << " head is " << short_sha(pr_view->head_ref_oid)
        << ", pushed " << short_sha(head) << "; waiting for GitHub (gh event listen)\n";
    auto converged = gh.wait_for_pr_head(
      repo_res->name_with_owner, pr_number, pr_view->url, head, pr_view->head_ref_oid,
      opts.head_wait.value_or(std::chrono::seconds{60}), err_out);
    if (!converged.has_value()) {
      return std::unexpected(converged.error());
    }
    *pr_view = std::move(*converged);
    if (pr_view->base_ref_name != base_branch) {
      return err(ExitCode::refused, "#" + std::to_string(pr_number) + " was retargeted to "
                                      + pr_view->base_ref_name + " while waiting, expected "
                                      + base_branch);
    }
  }
  if (pr_view->auto_merge_enabled) {
    return err(ExitCode::refused, "auto-merge is set on #" + std::to_string(pr_number)
                                    + "; disable it (gh pr merge --disable-auto)");
  }
  out << "pr:ship: #" << pr_number << " head "
      << head.substr(0, std::min<std::size_t>(7, head.size())) << ' ' << pr_view->url << '\n';

  // 4. Required checks resolution + HTTP 403 fallback.
  std::vector<std::string> declared = opts.required_checks;
  if (declared.empty()) {
    if (auto env_req = util::getenv_opt("PR_SHIP_REQUIRED"); env_req.has_value()) {
      declared = split_declared_checks(*env_req);
    } else if (auto sk_req = util::getenv_opt("SHIPKIT_REQUIRED_CHECKS"); sk_req.has_value()) {
      declared = split_declared_checks(*sk_req);
    } else {
      declared = cfg.required_checks;
    }
  }

  auto req_res = gh.read_required_checks(repo_res->name_with_owner, base_branch, declared);
  if (!req_res.has_value()) {
    return std::unexpected(req_res.error());
  }
  auto const &req = *req_res;
  out << "pr:ship: required checks source: " << source_label(req.source) << '\n';
  if (req.source == RequiredChecks::Source::head_check_runs) {
    out << "pr:ship: no required checks are named, so every check run on the head counts; "
           "`[ship] required_checks` in .shipkit.toml names the ones that decide\n";
  }

  if (!req.checks.empty()) {
    auto blockers =
      gh.find_disabled_workflow_blockers(repo_res->name_with_owner, git, head, req.checks);
    if (!blockers.has_value()) {
      return std::unexpected(blockers.error());
    }
    if (!blockers->empty()) {
      return err(ExitCode::refused, "required check cannot start: " + util::join(*blockers, "; ")
                                      + "; enable it (gh workflow enable <name> -R "
                                      + repo_res->name_with_owner + ") and re-run pr:ship");
    }
  }

  // The docs-only option switches this off.
  bool const allow_all_skips = (opts.allow_skipped_checks || cfg.allow_skipped_checks)
                               && !opts.docs_only_skip_checks.has_value();

  std::string verdict;
  std::vector<std::string> failed;
  std::vector<std::string> not_allowed; // Skipped or neutral, and nothing allows it.
  std::vector<std::string> not_started;
  std::vector<std::string> unknown_names; // Allowed names that no check run has.
  std::vector<std::string> failed_on_head; // Also checks that are not required.
  bool list_would_allow = false;

  // The configured total is max_waits waits of wait_timeout. When the check event is refused the
  // waits get short, so that total is then held as a deadline instead of a count.
  auto const full_wait = parse_duration_seconds(wait_timeout).value_or(std::chrono::seconds{600});
  auto const total_wait = std::chrono::seconds{static_cast<long long>(std::min(
    static_cast<double>(max_waits) * static_cast<double>(full_wait.count()), 31'536'000.0))};
  auto const wait_until = runner.now() + total_wait;
  int wait_budget = max_waits;
  bool short_waits = false;
  for (int i = 0; i <= wait_budget; ++i) {
    bool const all_count = req.source == RequiredChecks::Source::head_check_runs;
    auto const run_counts = [&](CheckRun const &run) {
      return all_count || lists(req.checks, run.name);
    };
    auto const counts = [&](CheckRuns const &check) { return run_counts(*check.front()); };

    // All attempts first: a rerun that starts between the two requests is then seen as one.
    auto history_res = gh.fetch_check_runs(repo_res->name_with_owner, head, true);
    if (!history_res.has_value()) {
      return std::unexpected(history_res.error());
    }
    auto history = std::move(*history_res);
    auto runs_res = gh.fetch_check_runs(repo_res->name_with_owner, head);
    if (!runs_res.has_value()) {
      return std::unexpected(runs_res.error());
    }
    auto const &runs = *runs_res;

    // GitHub drops the checks of an attempt as soon as it is run again, and lists the new ones only
    // when their jobs start. Until then nobody knows the result.
    auto const has_no_successor = [&](CheckRun const &old) {
      return old.github_actions && run_counts(old)
             && std::ranges::none_of(runs, [&](CheckRun const &run) {
                  return run.name == old.name && run.suite == old.suite;
                });
    };
    bool const run_again = std::ranges::any_of(history, has_no_successor);
    auto const several_suites = [&] {
      std::map<std::string_view, std::int64_t> suites;
      return std::ranges::any_of(runs, [&](CheckRun const &run) {
        return suites.try_emplace(run.name, run.suite).first->second != run.suite;
      });
    };
    std::map<std::int64_t, WorkflowRun> workflow_runs;
    if (run_again || several_suites()) {
      workflow_runs = gh.fetch_workflow_runs(repo_res->name_with_owner, head);
    }
    if (run_again) {
      // Read the list again: what a run that has finished does not list now, it does not have.
      runs_res = gh.fetch_check_runs(repo_res->name_with_owner, head);
      if (!runs_res.has_value()) {
        return std::unexpected(runs_res.error());
      }
    }
    auto const run_of = [&](CheckRun const &run) -> WorkflowRun const * {
      auto const it = workflow_runs.find(run.suite);
      return it == workflow_runs.end() ? nullptr : &it->second;
    };
    // Whether the newer of two runs replaces the other one, as GitHub sees it for required checks.
    auto const same_check = [&](CheckRun const &a, CheckRun const &b) {
      auto const *of_a = run_of(a);
      auto const *of_b = run_of(b);
      return a.name == b.name
             && ((a.suite != 0 && a.suite == b.suite)
                 || (of_a != nullptr && of_b != nullptr && of_a->workflow == of_b->workflow));
    };

    // GitHub API lists newest runs first.
    std::vector<CheckRuns> groups;
    auto const find_check = [&](CheckRun const &cr) {
      return std::ranges::find_if(
        groups, [&](CheckRuns const &check) { return same_check(*check.front(), cr); });
    };
    std::vector<CheckRun const *> all;
    for (auto const &cr : runs) {
      all.push_back(&cr);
    }
    for (auto &old : history) {
      if (std::ranges::contains(runs, old.id, &CheckRun::id)) {
        continue;
      }
      if (has_no_successor(old)) {
        auto const *run = run_of(old);
        if (run == nullptr || !run->finished) {
          old.status = kRunAgain;
          old.id = std::numeric_limits<std::int64_t>::max(); // The new result will be the newest.
          all.push_back(&old);
          continue;
        }
        if (old.conclusion == "success") {
          continue;
        }
      }
      // A replaced run is no check of its own, because the new attempt can name its checks
      // otherwise. But a skip must not hide a failure.
      if (!is_skip(&old) && std::ranges::any_of(runs, [&](CheckRun const &run) {
            return run.name == old.name && is_skip(&run);
          })) {
        all.push_back(&old);
      }
    }
    std::ranges::stable_sort(all, std::ranges::greater{}, &CheckRun::id);
    for (auto const *cr : all) {
      if (auto const check = find_check(*cr); check != groups.end()) {
        check->push_back(cr);
      } else {
        groups.push_back({cr});
      }
    }

    auto const has_name = [](std::string const &name) {
      return [&name](CheckRuns const &check) { return check.front()->name == name; };
    };
    auto const shared = [&](CheckRuns const &check) {
      return std::ranges::count_if(groups, has_name(check.front()->name)) > 1;
    };
    auto const label = [&](CheckRuns const &check) {
      auto const *run = shared(check) ? run_of(*check.front()) : nullptr;
      return with_results(check.front()->name + (run == nullptr ? "" : " in " + run->path), check);
    };
    std::vector<std::string> unread;
    for (auto const &check : groups | std::views::filter(counts) | std::views::filter(shared)) {
      auto const &newest = *check.front();
      if (newest.github_actions && run_of(newest) == nullptr && !lists(unread, newest.name)) {
        unread.push_back(newest.name);
      }
    }
    if (!unread.empty()) {
      out << "pr:ship: waiting, because GitHub does not say which workflow each run belongs to: "
          << util::join(unread, "; ") << '\n';
    }

    failed_on_head.clear();
    for (auto const &check : groups) {
      auto const run = std::ranges::find_if_not(check, is_skip);
      if (run != check.end() && (*run)->status == "completed" && (*run)->conclusion != "success") {
        failed_on_head.push_back(label(check));
      }
    }
    unknown_names.clear();
    std::ranges::copy_if(
      cfg.allowed_skips, std::back_inserter(unknown_names),
      [&](std::string const &name) { return std::ranges::none_of(groups, has_name(name)); });

    std::size_t done_n = 0;
    failed.clear();
    not_allowed.clear();
    not_started.clear();
    list_would_allow = false;
    std::vector<std::string> allowed;
    std::vector<std::string> several_runs;
    std::vector<std::string> run_again_now;
    bool any_success = false;
    std::ranges::copy_if(req.checks, std::back_inserter(not_started), [&](std::string const &name) {
      return !all_count && std::ranges::none_of(groups, has_name(name));
    });
    auto const total =
      static_cast<std::size_t>(std::ranges::count_if(groups, counts)) + not_started.size();
    if (all_count && groups.empty()) {
      not_started.emplace_back("any check run on head");
    }
    for (auto const &check : groups | std::views::filter(counts)) {
      auto const &newest = *check.front();
      auto const &name = newest.name;
      if (newest.status == kRunAgain) {
        auto const *run = run_of(newest);
        run_again_now.push_back(name + (run == nullptr ? "" : " in " + run->path));
        continue;
      }
      if (lists(unread, name)) {
        continue;
      }
      auto const *deciding = &newest;
      if (is_skip(&newest)) {
        bool const needs_proof =
          opts.docs_only_skip_checks.has_value() && lists(*opts.docs_only_skip_checks, name);
        bool skip_allowed = !needs_proof && (lists(cfg.allowed_skips, name) || allow_all_skips);
        if (needs_proof && newest.conclusion == "skipped") {
          auto proof = gh.docs_only_verdict(repo_res->name_with_owner, head, newest);
          if (proof == DocsOnlyVerdict::pending) {
            out << "pr:ship: waiting for docs-only evidence for " << name << '\n';
            continue;
          }
          skip_allowed = proof == DocsOnlyVerdict::passed;
        }
        if (!skip_allowed) {
          ++done_n;
          not_allowed.push_back(label(check));
          list_would_allow = list_would_allow || !needs_proof;
          continue;
        }
        // An allowed skip says nothing about the check. A run that did something decides, so that
        // a skip never hides a failure.
        auto const other = std::ranges::find_if_not(check, is_skip);
        deciding = other == check.end() ? nullptr : *other;
      }
      if (deciding != nullptr && deciding->status != "completed") {
        continue;
      }
      ++done_n;
      any_success = any_success || (deciding != nullptr && deciding->conclusion == "success");
      if (deciding != nullptr && deciding->conclusion != "success") {
        failed.push_back(label(check));
      } else if (is_skip(&newest)) {
        allowed.push_back(label(check));
      } else if (std::ranges::any_of(check, is_skip)) {
        several_runs.push_back(label(check));
      }
    }

    // Skips finish at once, so the first runs on a head can all be skips. The other checks may still
    // register.
    if (all_count && !allow_all_skips && total > 0 && allowed.size() == total && !any_success) {
      not_started.emplace_back("any check that is not skipped");
    }

    out << "pr:ship: required " << done_n << '/' << total << " complete";
    for (auto const &[what, checks] :
         {std::pair{"failed", &failed}, std::pair{"skipped or neutral, not allowed", &not_allowed},
          std::pair{"skipped or neutral, allowed", &allowed},
          std::pair{"more than one run", &several_runs},
          std::pair{"waiting for the new result", &run_again_now},
          std::pair{"no check run yet", &not_started}}) {
      if (!checks->empty()) {
        out << ", " << what << ": " << util::join(*checks, "; ");
      }
    }
    out << '\n';

    if (!failed.empty() || !not_allowed.empty()) {
      verdict = "RED";
      break;
    }
    if (total > 0 && done_n == total && not_started.empty()) {
      verdict = "GREEN";
      break;
    }
    if (i >= wait_budget || (short_waits && runner.now() >= wait_until)) {
      break;
    }

    auto const waited_from = runner.now();
    std::string next_wait = wait_timeout;
    if (short_waits) {
      auto const left = std::chrono::ceil<std::chrono::seconds>(wait_until - waited_from);
      next_wait =
        std::to_string(std::clamp(left, std::chrono::seconds{1}, full_wait).count()) + "s";
    }
    int rc = gh.listen_pr_events(pr_view->url, next_wait, &err_out);
    if (!short_waits && gh.check_events_refused()) {
      short_waits = true;
      // The deadline ends the wait; this count only has to be larger than the turns it allows.
      wait_budget = static_cast<int>(
        std::min<long long>(total_wait.count() + max_waits, std::numeric_limits<int>::max() - 1));
    }
    if (rc != 0 && rc != 8) {
      err_out << "pr:ship: gh event listen exited " << rc
              << " (event streams unavailable?); falling back to a 60s re-read\n";
    }
    // Hold the next read back: 60s after a failed listener, else the floor between reads.
    auto next_read =
      waited_from + (rc != 0 && rc != 8 ? std::chrono::seconds{60} : kMinRereadInterval);
    if (short_waits) {
      next_read = std::min<std::chrono::steady_clock::time_point>(next_read, wait_until);
    }
    runner.pause_until(next_read);

    auto recheck = gh.view_pr(repo_res->name_with_owner, pr_number);
    if (!recheck.has_value()) {
      return std::unexpected(recheck.error());
    }
    if (recheck->state != "OPEN") {
      return err(ExitCode::refused,
                 "#" + std::to_string(pr_number) + " became " + recheck->state + " while waiting");
    }
    if (recheck->auto_merge_enabled) {
      return err(ExitCode::refused, "auto-merge was enabled on #" + std::to_string(pr_number));
    }
    if (recheck->head_ref_oid != head) {
      return err(ExitCode::refused, "PR head moved off "
                                      + head.substr(0, std::min<std::size_t>(7, head.size()))
                                      + "; re-run pr:ship");
    }
  }

  if (!not_allowed.empty() && !failed_on_head.empty()) {
    out << "pr:ship: failed on this head: " << util::join(failed_on_head, "; ")
        << ". A check can be skipped because another one failed, so fix that first\n";
  } else if (list_would_allow) {
    out << "pr:ship: a skipped or neutral check prevents READY. If this repository expects it, "
           "list its exact name in `[ship] allow_skipped_checks` in .shipkit.toml\n";
  }
  for (auto const &name : unknown_names) {
    err_out << "pr:ship: WARNING: .shipkit.toml lets \"" << name
            << "\" be skipped, but no check run on this head has that name (a typing mistake?)\n";
  }

  // 5. Bot comment sweep (advisory).
  out << "pr:ship: bot comments on #" << pr_number << " (read each; fix real findings):\n";
  std::vector<BotComment> bots;
  auto bot_res = gh.fetch_bot_comments(repo_res->name_with_owner, pr_number);
  if (!bot_res.has_value()) {
    err_out << "pr:ship: WARNING: bot comment sweep failed; read the PR's comments manually\n";
  } else {
    bots = std::move(*bot_res);
    for (auto const &c : bots) {
      if (c.issue_comment) {
        out << "  " << c.login << " issue-comment " << c.html_url << '\n';
        continue;
      }
      out << "  " << c.login << " @" << short_sha(c.commit_id) << ' ' << c.path << ':' << c.line
          << ' ' << c.html_url << '\n';
    }
  }

  std::string ready_cmd = "gh pr merge " + std::to_string(pr_number) + " -R "
                          + repo_res->name_with_owner + " --merge --match-head-commit " + head
                          + " --author-email "
                          // zsh takes the brackets of an App's `[bot]` address for a pattern.
                          + (author_email.contains('[') ? "'" + author_email + "'" : author_email);

  PrShipReport report;
  report.repo = repo_res->name_with_owner;
  report.branch = branch;
  report.base_branch = base_branch;
  report.head_sha = head;
  report.pr_number = pr_number;
  report.pr_url = pr_view->url;
  report.author_email = author_email;
  report.required_source = std::string(source_label(req.source));
  report.verdict = verdict.empty() ? "TIMEOUT" : verdict;
  report.ready_command = ready_cmd;
  report.bot_comments = std::move(bots);
  report.failed_checks = failed;
  report.not_started_checks = not_started;

  if (verdict == "GREEN") {
    out << "pr:ship: READY #" << pr_number << " at "
        << head.substr(0, std::min<std::size_t>(7, head.size()))
        << ". Re-run hk on this exact head, then merge with:\n";
    out << "  " << ready_cmd << '\n';
    // Only a repository with its own pr:land task can be told to run it.
    out << "pr:ship: after the merge: record the post-task-learn review, then run '";
    if (discover_mise_hook(runner, repo_root, {"pr:land"}).has_value()) {
      out << "mise run pr:land' here (no owner prompt)\n";
    } else {
      out << "shipkit pr land --pr " << pr_number;
      // Land resolves the base on its own, so an explicit one has to travel with the command.
      if (opts.base_branch.has_value()) {
        out << " --base " << shell_word(base_branch);
      }
      out << "' here\n";
    }
    return report;
  }
  if (verdict == "RED" && failed_on_head.empty()) {
    return err(ExitCode::check_failed,
               "pr:ship: RED: no check failed, but a skipped or neutral one is not allowed");
  }
  if (verdict == "RED") {
    return err(ExitCode::check_failed, "pr:ship: RED: fix, re-gate, commit, and re-run pr:ship");
  }
  if (!not_started.empty()) {
    err_out << "pr:ship: NOT STARTED (no check run exists on "
            << head.substr(0, std::min<std::size_t>(7, head.size()))
            << ", not a failure): " << util::join(not_started, "; ")
            << "; check that the workflow triggers on this PR and is enabled\n";
  }
  std::string const spent =
    short_waits ? std::to_string(total_wait.count()) + "s" : std::to_string(max_waits) + " waits";
  return err(ExitCode::timeout, "pr:ship: TIMEOUT after " + spent + "; re-run pr:ship to resume");
}

} // namespace shipkit
