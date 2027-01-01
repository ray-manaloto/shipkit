#include <CLI/CLI.hpp>
#include <glaze/glaze.hpp>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "shipkit/config.hpp"
#include "shipkit/herdr_tidy.hpp"
#include "shipkit/git.hpp"
#include "shipkit/pr_land.hpp"
#include "shipkit/pr_merged.hpp"
#include "shipkit/pr_ship.hpp"
#include "shipkit/process.hpp"
#include "shipkit/types.hpp"
#include "shipkit/util.hpp"
#include "shipkit/worktree.hpp"

namespace shipkit_cli {

struct JsonErrorEnvelope {
  bool ok = false;
  int exit_code = 1;
  std::string error;
};

template <typename T>
struct JsonOkEnvelope {
  bool ok = true;
  T data;
};

template <typename T>
void emit_json_ok(T const &payload) {
  std::string out;
  (void)glz::write<glz::opts{.prettify = true}>(JsonOkEnvelope<T>{true, payload}, out);
  std::cout << out << '\n';
}

void emit_json_err(shipkit::Error const &e) {
  std::string out;
  (void)glz::write<glz::opts{.prettify = true}>(
    JsonErrorEnvelope{false, static_cast<int>(e.code), e.message}, out);
  std::cout << out << '\n';
}

} // namespace shipkit_cli

namespace {

using shipkit_cli::emit_json_err;
using shipkit_cli::emit_json_ok;

auto split_csv(std::string_view raw) -> std::vector<std::string> {
  std::vector<std::string> items;
  std::size_t start = 0;
  while (start <= raw.size()) {
    auto pos = raw.find(',', start);
    auto tok = shipkit::util::trim(
      (pos == std::string_view::npos) ? raw.substr(start) : raw.substr(start, pos - start));
    if (!tok.empty()) {
      items.emplace_back(tok);
    }
    if (pos == std::string_view::npos) {
      break;
    }
    start = pos + 1;
  }
  return items;
}

auto has_json_flag(int argc, char **argv) -> bool {
  for (int i = 1; i < argc; ++i) {
    if (std::string_view(argv[i]) == "--json") {
      return true;
    }
  }
  return false;
}

} // namespace

auto main(int argc, char **argv) -> int {
  shipkit::install_signal_forwarding();
  CLI::App app{"shipkit: shared PR ship/land, worktree, and Herdr tidy workflow"};
  app.require_subcommand(1);
  app.fallthrough();

  bool json_out = false;
  app.add_flag("--json", json_out, "Emit machine-readable JSON output");
  app.set_version_flag("--version,-V", std::string(shipkit::version()));

  // pr group
  auto *pr_cmd = app.add_subcommand("pr", "PR shipping and landing commands");
  pr_cmd->require_subcommand(1);

  shipkit::PrShipOptions ship_opts;
  std::string ship_title;
  std::string ship_body_file;
  std::string ship_wait_timeout = "10m";
  int ship_max_waits = 12;
  int ship_head_wait = 60;
  std::string ship_author_email;
  std::string ship_base;
  std::string ship_required_csv;
  auto *pr_ship = pr_cmd->add_subcommand(
    "ship",
    "Run local gates, push wt/* branch, open/inspect PR, wait on events, sweep bots, report READY");
  pr_ship->add_option("--title", ship_title, "PR title (used when no open PR exists yet)");
  pr_ship->add_option("--body-file", ship_body_file,
                      "PR body file (used when no open PR exists yet)");
  pr_ship->add_flag("--skip-local-gates", ship_opts.skip_local_gates, "Skip local gates");
  auto *opt_ship_wt =
    pr_ship
      ->add_option("--wait-timeout", ship_wait_timeout, "Timeout for each gh event listen wait")
      ->default_val("10m");
  auto *opt_ship_mw =
    pr_ship->add_option("--max-waits", ship_max_waits, "Maximum event waits before giving up")
      ->default_val(12)
      ->check(CLI::NonNegativeNumber);
  auto *opt_ship_hw = pr_ship
                        ->add_option("--head-wait", ship_head_wait,
                                     "Seconds to wait for the PR head to catch up after the push")
                        ->default_val(60)
                        ->check(CLI::Range(1, 600));
  pr_ship->add_option("--required", ship_required_csv, "Comma-separated required check names");
  pr_ship
    ->add_option_function<std::string>(
      "--allow-docs-only-skips",
      [&](std::string const &name) {
        if (!ship_opts.docs_only_skip_checks) {
          ship_opts.docs_only_skip_checks.emplace();
        }
        if (!name.empty()) {
          ship_opts.docs_only_skip_checks->push_back(name);
        }
      },
      "Exact check name eligible for a verified docs-only skip (repeat for each name)")
    ->type_name("CHECK")
    ->trigger_on_parse();
  pr_ship->add_flag("--allow-skipped", ship_opts.allow_skipped_checks,
                    "Treat skipped and neutral check conclusions as passing");
  pr_ship->add_option("--author-email", ship_author_email,
                      "Override noreply author email for merge hint");
  pr_ship->add_option("--base", ship_base, "Override base branch");

  shipkit::PrLandOptions land_opts;
  bool land_self_tab = false;
  int land_pr_num = 0;
  std::string land_base;
  auto *pr_land = pr_cmd->add_subcommand(
    "land",
    "Verify merged PR and learn review, fast-forward base, remove worktree, run herdr tidy");
  pr_land->add_flag("--print-self-tab", land_self_tab,
                    "Print the verified calling agent tab inside this worktree and exit");
  bool land_print_helper_env = false;
  pr_land->add_flag("--print-helper-env", land_print_helper_env,
                    "Print the names of the environment variables the land helper may inherit "
                    "(one per line, no values) and exit");
  auto *opt_land_pr = pr_land->add_option("--pr", land_pr_num,
                                          "PR number (default: merged PR for current wt/* branch)");
  pr_land->add_flag("--force-live-tabs", land_opts.force_live_tabs,
                    "Record resume IDs and stop occupied Herdr tabs before removal");
  pr_land->add_flag("--skip-learn-check", land_opts.skip_learn_check,
                    "Land without a recorded post-task-learn review (warns)");
  pr_land->add_option("--base", land_base, "Override base branch");
  pr_land->add_flag("--no-herdr-tidy", land_opts.no_herdr_tidy, "Skip Herdr tab cleanup");
  pr_land->add_flag("--no-audit-warn", land_opts.no_audit_warn,
                    "Skip stale branch doctor warnings");

  shipkit::PrMergedOptions merged_opts;
  auto *pr_merged = pr_cmd->add_subcommand(
    "merged", "Say whether a PR is merged at a commit, or why not (read-only, never merges)");
  pr_merged->add_option("--pr", merged_opts.pr_number, "PR number")->required();
  pr_merged->add_option("--sha", merged_opts.head_sha, "Full PR head commit")->required();
  pr_merged->add_option("--base", merged_opts.base_branch, "Expected base branch");
  pr_merged->add_option("--wait", merged_opts.wait, "How long to wait while the PR is queued")
    ->default_val("0s");

  // worktree group
  auto *wt_cmd = app.add_subcommand("worktree", "Git worktree lifecycle and audit");
  wt_cmd->footer(
    "Worktree location: <root>/<repo>/<slug>, with the root from --root, then "
    "$SHIPKIT_WORKTREE_ROOT, then `[worktree] root` in .shipkit.toml. Without one, `new` refuses. "
    "Older worktrees at <parent>/<repo>-<slug> stay recognised, and with a root also those at "
    "<parent>/<repo>.worktrees/<slug>.");
  wt_cmd->require_subcommand(1);

  shipkit::WorktreeNewOptions wt_new_opts;
  int wt_new_issue = 0;
  std::string wt_new_root;
  auto *wt_new = wt_cmd->add_subcommand(
    "new", "Create a git worktree with isolated planning-with-files PLAN_ID");
  auto *opt_wt_root = wt_new->add_option(
    "--root", wt_new_root,
    "Directory holding all worktrees: <root>/<repo>/<slug> (absolute or ~/..., outside the repo; "
    "overrides $SHIPKIT_WORKTREE_ROOT and .shipkit.toml [worktree] root)");
  wt_new->add_option("slug", wt_new_opts.slug, "Worktree and plan slug")->required();
  wt_new->add_option("--base", wt_new_opts.base, "Git ref to branch from")->default_val("HEAD");
  auto *opt_wt_issue =
    wt_new->add_option("--issue", wt_new_issue, "GitHub issue number to link with this worktree");

  shipkit::WorktreeRmOptions wt_rm_opts;
  auto *wt_rm =
    wt_cmd->add_subcommand("rm", "Remove the git worktree on wt/<slug> and delete that branch");
  wt_rm->add_option("slug", wt_rm_opts.slug, "Worktree slug to remove")->required();
  wt_rm->add_flag("--force-live-tabs", wt_rm_opts.force_live_tabs,
                  "Record resume IDs and stop occupied Herdr tabs before removal");
  wt_rm->add_flag(
    "--force", wt_rm_opts.force,
    "Force remove even if dirty or unmerged; saves the plans and lists the lost commits");

  shipkit::WorktreeAuditOptions wt_audit_opts;
  std::string wt_audit_repo;
  std::string wt_audit_base;
  auto *wt_audit = wt_cmd->add_subcommand(
    "audit", "Classify every worktree and local branch (read-only unless --prune-merged)");
  wt_audit->add_option("--repo", wt_audit_repo, "Repository to audit (default: current directory)");
  wt_audit->add_option("--base", wt_audit_base, "Base ref for merge checks");
  wt_audit->add_flag("--prune-merged", wt_audit_opts.prune_merged,
                     "Remove merged, clean, learn-reviewed wt/* worktrees and branches");
  wt_audit->add_flag("--doctor", wt_audit_opts.doctor, "Warn-only doctor output (always exits 0)");
  wt_audit
    ->add_option("--stale-days", wt_audit_opts.stale_days, "Age threshold for doctor warnings")
    ->default_val(3.0);
  wt_audit
    ->add_option("--budget", wt_audit_opts.budget_s, "Wall-clock budget in seconds for --doctor")
    ->default_val(45.0);

  // herdr group
  auto *herdr_cmd = app.add_subcommand("herdr", "Herdr workspace helper commands");
  herdr_cmd->require_subcommand(1);

  shipkit::HerdrTidyOptions tidy_opts;
  std::string tidy_cwd;
  std::string tidy_keep_csv;
  auto *herdr_tidy = herdr_cmd->add_subcommand(
    "tidy", "Close finished Herdr agent tabs whose worktree is gone (dry run unless --apply)");
  herdr_tidy->add_flag("--apply", tidy_opts.apply, "Close matching tabs (default: dry run)");
  auto *opt_tidy_cwd =
    herdr_tidy->add_option("--cwd", tidy_cwd, "Scope to tabs in this landed worktree folder");
  herdr_tidy->add_option("--keep", tidy_keep_csv, "Comma-separated tab names never to close");

  try {
    app.parse(argc, argv);
  } catch (CLI::ParseError const &e) {
    int const rc = app.exit(e);
    if (has_json_flag(argc, argv) && rc != 0) {
      emit_json_err(shipkit::Error{shipkit::ExitCode::check_failed, e.what()});
    }
    return rc;
  }

  shipkit::SystemProcessRunner runner(pr_land->parsed());
  std::ostringstream sink;
  std::ostream &out = json_out ? static_cast<std::ostream &>(sink) : std::cout;
  std::ostream &err_out = json_out ? static_cast<std::ostream &>(sink) : std::cerr;

  if (pr_ship->parsed()) {
    ship_opts.stream_output = !json_out;
    if (!ship_title.empty()) {
      ship_opts.title = ship_title;
    }
    if (!ship_body_file.empty()) {
      ship_opts.body_file = ship_body_file;
    }
    if (opt_ship_wt->count() > 0) {
      ship_opts.wait_timeout = ship_wait_timeout;
    }
    if (opt_ship_mw->count() > 0) {
      ship_opts.max_waits = ship_max_waits;
    }
    if (opt_ship_hw->count() > 0) {
      ship_opts.head_wait = std::chrono::seconds{ship_head_wait};
    }
    if (!ship_author_email.empty()) {
      ship_opts.author_email = ship_author_email;
    }
    if (!ship_base.empty()) {
      ship_opts.base_branch = ship_base;
    }
    if (!ship_required_csv.empty()) {
      ship_opts.required_checks = shipkit::split_declared_checks(ship_required_csv);
    }
    auto res = shipkit::run_pr_ship(runner, ship_opts, out, err_out);
    if (!res.has_value()) {
      if (json_out) {
        emit_json_err(res.error());
      } else if (res.error().code == shipkit::ExitCode::refused) {
        std::cerr << "pr:ship: REFUSED: " << res.error().message << '\n';
      } else {
        std::cerr << res.error().message << '\n';
      }
      return static_cast<int>(res.error().code);
    }
    if (json_out) {
      emit_json_ok(*res);
    }
    return 0;
  }

  if (pr_merged->parsed()) {
    std::string const prefix = json_out ? "" : "SHIPKIT_RESULT ";
    (void)shipkit::run_pr_merged(
      runner, merged_opts, std::cerr, [&](shipkit::PrMergedReport const &report) {
        shipkit::set_result_line(prefix + shipkit::to_json_line(report) + '\n', report.exit);
      });
    return shipkit::finish_with_result_line();
  }

  if (pr_land->parsed() && land_print_helper_env) {
    if (json_out) {
      emit_json_ok(shipkit::landing_env_names());
      return 0;
    }
    for (auto name : shipkit::landing_env_names()) {
      std::cout << name << '\n';
    }
    return 0;
  }

  if (pr_land->parsed()) {
    auto refuse = [&](std::string message) {
      if (json_out) {
        emit_json_err({shipkit::ExitCode::refused, message});
      } else {
        std::cerr << "pr:land: " << message << '\n';
      }
      return static_cast<int>(shipkit::ExitCode::refused);
    };
    if (auto host = shipkit::util::getenv_opt("GH_HOST");
        host
        && host->find_first_not_of(
             "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:[]")
             != std::string::npos) {
      return refuse("GH_HOST must contain only a hostname and optional port");
    }
    land_opts.stream_output = !json_out;
    if (opt_land_pr->count() > 0) {
      land_opts.pr_number = land_pr_num;
    }
    if (!land_base.empty()) {
      land_opts.base_branch = land_base;
    }
    if (shipkit::util::getenv_opt("SHIPKIT_LAND_PARENT")) {
      if (auto target = shipkit::util::getenv_opt("SHIPKIT_LAND_WORKTREE")) {
        land_opts.cwd = *target;
      }
    }
    std::error_code cwd_error;
    if (land_opts.cwd.empty()) {
      land_opts.cwd = std::filesystem::current_path(cwd_error);
      if (cwd_error) {
        return refuse("cannot determine current working directory");
      }
    }
    shipkit::GitClient git(runner, land_opts.cwd);
    auto root = git.toplevel();
    auto main_root = git.main_root();
    bool linked =
      root && main_root
      && shipkit::util::normalize_path(*root) != shipkit::util::normalize_path(*main_root);
    if (land_self_tab) {
      if (!root || !main_root) {
        return refuse("cannot identify the linked worktree");
      }
      if (!linked) {
        return 0;
      }
      auto scan = shipkit::scan_live_agents(runner, *root, true);
      if (!scan.problems.empty()) {
        return refuse(shipkit::util::join(scan.problems, ", "));
      }
      std::cout << scan.self_tab << '\n';
      return 0;
    }
    if (linked) {
      std::vector<std::string> command(argv, argv + argc);
      auto executable = runner.find_in_path(command.front());
      if (executable) {
        command.front() = std::filesystem::absolute(*executable).string();
      }
      auto supervised = shipkit::supervise_land(runner, *root, command);
      if (!supervised) {
        if (json_out) {
          emit_json_err(supervised.error());
        } else {
          std::cerr << "pr:land: REFUSED: " << supervised.error().message << '\n';
        }
        return static_cast<int>(supervised.error().code);
      }
      if (*supervised) {
        return **supervised;
      }
    }
    auto res = shipkit::run_pr_land(runner, land_opts, out, err_out);
    if (!res.has_value()) {
      if (json_out) {
        emit_json_err(res.error());
      } else if (res.error().code == shipkit::ExitCode::refused) {
        std::cerr << "pr:land: REFUSED: " << res.error().message << '\n';
      } else {
        std::cerr << "pr:land: " << res.error().message << '\n';
      }
      return static_cast<int>(res.error().code);
    }
    if (json_out) {
      emit_json_ok(*res);
    }
    return 0;
  }

  if (wt_new->parsed()) {
    if (opt_wt_root->count() > 0) {
      wt_new_opts.root = wt_new_root;
    }
    if (opt_wt_issue->count() > 0) {
      wt_new_opts.issue = wt_new_issue;
    }
    auto res = shipkit::run_worktree_new(runner, wt_new_opts, out, err_out);
    if (!res.has_value()) {
      if (json_out) {
        emit_json_err(res.error());
      } else {
        std::cerr << res.error().message << '\n';
      }
      return static_cast<int>(res.error().code);
    }
    if (json_out) {
      emit_json_ok(*res);
    }
    return 0;
  }

  if (wt_rm->parsed()) {
    // The list of the commits has to be out before they go, and the JSON report comes later.
    auto res = shipkit::run_worktree_rm(runner, wt_rm_opts, json_out ? std::cerr : out);
    if (!res.has_value()) {
      if (json_out) {
        emit_json_err(res.error());
      } else {
        std::cerr << res.error().message << '\n';
      }
      return static_cast<int>(res.error().code);
    }
    for (auto const &plan : res->saved_plans) {
      out << "worktree:rm: kept plan files in " << plan.string() << '\n';
    }
    if (json_out) {
      emit_json_ok(*res);
    }
    return 0;
  }

  if (wt_audit->parsed()) {
    if (!wt_audit_repo.empty()) {
      wt_audit_opts.repo = wt_audit_repo;
    }
    if (!wt_audit_base.empty()) {
      wt_audit_opts.base = wt_audit_base;
    }
    auto res = shipkit::run_worktree_audit(runner, wt_audit_opts, out, err_out);
    if (!res.has_value()) {
      if (json_out) {
        emit_json_err(res.error());
      } else {
        std::cerr << "worktree:audit: " << res.error().message << '\n';
      }
      return static_cast<int>(res.error().code);
    }
    if (json_out) {
      emit_json_ok(*res);
    }
    return 0;
  }

  if (herdr_tidy->parsed()) {
    if (opt_tidy_cwd->count() > 0) {
      tidy_opts.cwd = std::filesystem::path(tidy_cwd);
    }
    if (!tidy_keep_csv.empty()) {
      tidy_opts.keep = split_csv(tidy_keep_csv);
    }
    auto res = shipkit::run_herdr_tidy(runner, tidy_opts, out, err_out);
    if (!res.has_value()) {
      if (json_out) {
        emit_json_err(res.error());
      } else {
        std::cerr << "herdr:tidy: " << res.error().message << '\n';
      }
      return static_cast<int>(res.error().code);
    }
    if (json_out) {
      emit_json_ok(*res);
    }
    return 0;
  }

  return 0;
}
