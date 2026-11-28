#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "shipkit/config.hpp"
#include "shipkit/git.hpp"
#include "shipkit/github.hpp"
#include "shipkit/herdr_tidy.hpp"
#include "shipkit/learn.hpp"
#include "shipkit/pr_land.hpp"
#include "shipkit/pr_ship.hpp"
#include "shipkit/process.hpp"
#include "shipkit/pwf.hpp"
#include "shipkit/types.hpp"
#include "shipkit/util.hpp"
#include "shipkit/worktree.hpp"
#include "ut/ut.hpp"

using namespace ut;

namespace {

struct ScopedEnv {
  std::string key;
  std::optional<std::string> old_val;

  ScopedEnv(std::string k, std::optional<std::string> new_val) : key(std::move(k)) {
    if (char const *v = std::getenv(key.c_str()); v != nullptr) {
      old_val = std::string(v);
    }
    if (new_val.has_value()) {
      ::setenv(key.c_str(), new_val->c_str(), 1);
    } else {
      ::unsetenv(key.c_str());
    }
  }

  ScopedEnv(ScopedEnv const &) = delete;
  ScopedEnv &operator=(ScopedEnv const &) = delete;

  ~ScopedEnv() {
    if (old_val.has_value()) {
      ::setenv(key.c_str(), old_val->c_str(), 1);
    } else {
      ::unsetenv(key.c_str());
    }
  }
};

struct TempDir {
  std::filesystem::path path;

  explicit TempDir(std::string_view prefix) {
    static std::atomic<std::uint64_t> seq{0};
    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto id = seq.fetch_add(1, std::memory_order_relaxed);
    path = std::filesystem::temp_directory_path()
           / (std::string(prefix) + "-" + std::to_string(::getpid()) + "-" + std::to_string(now)
              + "-" + std::to_string(id));
    std::filesystem::create_directories(path);
  }

  TempDir(TempDir const &) = delete;
  TempDir &operator=(TempDir const &) = delete;

  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void write_file(std::filesystem::path const &p, std::string_view content) {
  std::filesystem::create_directories(p.parent_path());
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

class MockRunner final : public shipkit::ProcessRunner {
public:
  using Handler = std::function<shipkit::ProcessResult(shipkit::ProcessSpec const &)>;

  Handler handler;
  std::vector<std::string> tools_on_path{"git", "gh", "hc", "sh", "hk"};
  std::vector<std::vector<std::string>> recorded;
  shipkit::SystemProcessRunner real;

  auto run(shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult override {
    recorded.push_back(spec.argv);
    if (handler) {
      return handler(spec);
    }
    return real.run(spec);
  }

  auto find_in_path(std::string_view exe) const -> std::optional<std::filesystem::path> override {
    for (auto const &t : tools_on_path) {
      if (t == exe) {
        return std::filesystem::path("/usr/bin") / exe;
      }
    }
    return real.find_in_path(exe);
  }
};

auto git_cmd(shipkit::ProcessRunner &runner, std::filesystem::path const &cwd,
             std::vector<std::string> args) -> std::string {
  shipkit::GitClient client(runner, cwd);
  std::vector<std::string> full{"-c", "user.name=Fixture", "-c", "user.email=fixture@example.com"};
  full.insert(full.end(), args.begin(), args.end());
  auto res = client.git(std::move(full));
  expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
  return res.value_or("");
}

void commit_file(shipkit::ProcessRunner &runner, std::filesystem::path const &repo,
                 std::string const &name, std::string_view body = "data\n") {
  write_file(repo / name, body);
  (void)git_cmd(runner, repo, {"add", name});
  (void)git_cmd(runner, repo, {"commit", "-q", "-m", "add " + name});
}

} // namespace

suite shipkit_tests = [] {
  "util duration and slug validation"_test = [] {
    expect(shipkit::util::is_valid_slug("fix-123_ok"));
    expect(!shipkit::util::is_valid_slug(""));
    expect(!shipkit::util::is_valid_slug("-bad"));
    expect(!shipkit::util::is_valid_slug("BadUpper"));
    expect(!shipkit::util::is_valid_slug("bad/slash"));

    auto d1 = shipkit::parse_duration_seconds("10m");
    expect(d1.has_value() && d1->count() == 600);
    auto d2 = shipkit::parse_duration_seconds("45s");
    expect(d2.has_value() && d2->count() == 45);
    auto d3 = shipkit::parse_duration_seconds("2h");
    expect(d3.has_value() && d3->count() == 7200);
    expect(!shipkit::parse_duration_seconds("10x").has_value());
  };

  "config parsing .shipkit.toml and mise.local.toml"_test = [] {
    TempDir tmp("shipkit-cfg");
    write_file(tmp.path / ".shipkit.toml", R"(
# comment
[ship]
required_checks = [
  "Lint, Gates, and Tests",
  "audit",
]
allow_skipped_checks = true
base_branch = "main"
wait_timeout = "5m"
max_waits = 6

[hooks]
ship_gates = "python3 prototype/ship.py checks"
land_post = "mise run pr:land:post"
)");
    write_file(tmp.path / "mise.local.toml", R"(
[env]
PLAN_ID = "2026-11-28-shipkit" # inline comment
GITHUB_ISSUE = "#42"
)");

    auto cfg = shipkit::load_repo_config(tmp.path);
    expect(cfg.has_value()) << (cfg.has_value() ? "" : cfg.error().message);
    expect(cfg->required_checks.size() == std::size_t{2});
    expect(cfg->required_checks[0] == "Lint, Gates, and Tests");
    expect(cfg->required_checks[1] == "audit");
    expect(cfg->allow_skipped_checks);
    expect(cfg->base_branch == "main");
    expect(cfg->wait_timeout == "5m");
    expect(cfg->max_waits == 6);
    expect(cfg->ship_gates_hook == "python3 prototype/ship.py checks");
    expect(cfg->land_post_hook == "mise run pr:land:post");

    expect(shipkit::read_mise_local_plan_id(tmp.path) == "2026-11-28-shipkit");
  };

  "config bracketed arrays, unknown keys, redaction, and path utils"_test = [] {
    TempDir tmp("shipkit-cfg-edge");
    write_file(tmp.path / ".shipkit.toml", R"(
[ship]
required_checks = [
  "lint # with hash and ] bracket",
  "tests", # trailing comment
]
)");
    auto ok_cfg = shipkit::load_repo_config(tmp.path);
    expect(ok_cfg.has_value()) << (ok_cfg.has_value() ? "" : ok_cfg.error().message);
    expect(ok_cfg->required_checks.size() == std::size_t{2});
    expect(ok_cfg->required_checks[0] == "lint # with hash and ] bracket");
    expect(ok_cfg->required_checks[1] == "tests");

    write_file(tmp.path / ".shipkit.toml", "[ship]\nunknown_key = true\n");
    auto bad_key = shipkit::load_repo_config(tmp.path);
    expect(!bad_key.has_value());

    write_file(tmp.path / ".shipkit.toml", "[unknown_section]\nfoo = 1\n");
    auto bad_sec = shipkit::load_repo_config(tmp.path);
    expect(!bad_sec.has_value());

    std::string fake_ghp = std::string("ghp") + "_1234567890abcdefghijklmnop";
    std::string url = "https://x-access-token:" + fake_ghp + "@github.com/org/repo.git";
    auto redacted = shipkit::util::redact_secrets(url);
    expect(redacted.find(fake_ghp) == std::string::npos);

    expect(!shipkit::util::is_inside("", "/tmp/a"));
    expect(!shipkit::util::is_inside("/tmp/ab", "/tmp/a"));
    expect(!shipkit::util::is_safe_single_name(".."));
    expect(!shipkit::util::is_safe_single_name("a/b"));
    expect(shipkit::util::is_safe_single_name("plan-1"));
  };

  "learn ledger timestamps and outcomes"_test = [] {
    auto ts0 = shipkit::parse_iso8601_utc_ns("1970-01-01T00:00:00Z");
    expect(ts0.has_value() && *ts0 == 0);

    auto ts1 = shipkit::parse_iso8601_utc_ns("2026-11-28T20:00:00.123456789Z");
    expect(ts1.has_value() && *ts1 > 1'700'000'000'000'000'000LL);

    expect(!shipkit::parse_iso8601_utc_ns("2026-11-28T20:00:00").has_value());
    expect(!shipkit::parse_iso8601_utc_ns("2026-11-28T20:00:00+25:00").has_value());
    expect(!shipkit::parse_iso8601_utc_ns("2026-11-28T20:00:00.Z").has_value());

    TempDir tmp("shipkit-learn");
    auto ledger = tmp.path / "reviews.jsonl";
    write_file(ledger,
               R"({"plan_id":"p1","outcome":"owing_learn","timestamp_unix_ns":1900000000000000000}
{"plan_id":"p1","outcome":"no_new_proposals","timestamp_unix_ns":1700000000000000000}
{"worktree_slug":"slug-x","outcome":"applied","timestamp_unix_ns":1800000000000000000}
)");
    auto p1 = shipkit::has_review_for_plan(ledger, "p1");
    expect(p1.has_value() && *p1);
    auto p2 = shipkit::has_review_for_plan(ledger, "p2");
    expect(p2.has_value() && !*p2);
    auto l1 = shipkit::has_review_for_land(ledger, "p1", "other", "1970-01-01T00:00:00Z");
    expect(l1.has_value() && *l1);
    auto l2 = shipkit::has_review_for_land(ledger, "p1", "other", "2026-11-28T00:00:00Z");
    expect(l2.has_value() && !*l2);
    auto l3 = shipkit::has_review_for_land(ledger, "", "slug-x", "1970-01-01T00:00:00Z");
    expect(l3.has_value() && *l3);

    auto bad_ledger = tmp.path / "bad.jsonl";
    write_file(bad_ledger, "{not-valid-json\n");
    expect(!shipkit::has_review_for_plan(bad_ledger, "p1").has_value());

    auto missing_ts_ledger = tmp.path / "missing_ts.jsonl";
    write_file(missing_ts_ledger, "{\"plan_id\":\"p1\",\"outcome\":\"applied\"}\n");
    auto missing_ts_land =
      shipkit::has_review_for_land(missing_ts_ledger, "p1", "", "1970-01-01T00:00:00Z");
    expect(missing_ts_land.has_value() && !*missing_ts_land);
    auto missing_ts_plan = shipkit::has_review_for_plan(missing_ts_ledger, "p1");
    expect(missing_ts_plan.has_value() && *missing_ts_plan);
  };

  "pwf task_plan rewrite and timestamp format"_test = [] {
    auto ts = shipkit::format_ns_timestamp();
    expect(ts.size() >= std::size_t{25});
    expect(ts[8] == 'T' && ts[15] == '.');

    TempDir tmp("shipkit-pwf");
    auto plan = tmp.path / "task_plan.md";
    write_file(plan, "# Task Plan: Old\n\n## Goal\nOld goal\n\n### Phase 1: Build\n- step\n");
    shipkit::IssueInfo issue{42, "Fix \"quotes\" & slashes/test",
                             "https://github.com/example/demo/issues/42"};
    auto rw = shipkit::rewrite_task_plan_for_issue(plan, issue);
    expect(rw.has_value());
    std::ifstream ifs(plan);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string text = oss.str();
    expect(text.find("# Task Plan: #42 Fix \"quotes\" & slashes/test\n") != std::string::npos);
    expect(text.find("## Goal\nImplement https://github.com/example/demo/issues/42\n")
           != std::string::npos);
    expect(text.find("### Phase 1: Build") != std::string::npos);
  };

  "github workflow job extraction and 403 ruleset fallback"_test = [] {
    auto jobs = shipkit::extract_workflow_job_names(R"(
name: CI
on:
  workflow_dispatch:
permissions:
  checks: read
jobs:
  lint-and-test:
    name: "Lint, Gates, and Tests"
    steps:
      - name: Checkout
        with:
          name: false-positive-step
  plain_job:
    runs-on: ubuntu-24.04
)");
    expect(jobs.size() == std::size_t{3});
    expect(jobs[0] == "lint-and-test");
    expect(jobs[1] == "Lint, Gates, and Tests");
    expect(jobs[2] == "plain_job");

    ScopedEnv no_sleep("SHIPKIT_NO_SLEEP", "1");
    MockRunner runner;
    std::string rules_err = "gh: Upgrade to GitHub Pro (HTTP 403)";
    runner.handler = [&](shipkit::ProcessSpec const &spec) {
      if (spec.argv.size() >= 4 && spec.argv[0] == "gh" && spec.argv[1] == "api"
          && spec.argv[4].find("/rules/branches/") != std::string::npos) {
        return shipkit::ProcessResult{1, "", rules_err, false};
      }
      return shipkit::ProcessResult{1, "", "unexpected", false};
    };
    shipkit::GitHubClient gh(runner, std::filesystem::current_path());
    auto declared = gh.read_required_checks("owner/priv", "release/v1", {"hk check --all"});
    expect(declared.has_value());
    expect(declared->source == shipkit::RequiredChecks::Source::repo_declared);
    expect(declared->checks.size() == std::size_t{1} && declared->checks[0] == "hk check --all");

    auto fallback = gh.read_required_checks("owner/priv", "main", {});
    expect(fallback.has_value());
    expect(fallback->source == shipkit::RequiredChecks::Source::head_check_runs);
    expect(fallback->checks.empty());

    rules_err = "gh: Not Found (HTTP 404)";
    auto not_found = gh.read_required_checks("owner/priv", "main", {"hk check --all"});
    expect(!not_found.has_value() && not_found.error().code == shipkit::ExitCode::refused);
  };

  "herdr tidy planning and apply rules"_test = [] {
    TempDir tmp("shipkit-herdr");
    auto live_wt = tmp.path / "live-wt";
    std::filesystem::create_directories(live_wt);
    auto gone_wt = tmp.path / "gone-wt";
    ScopedEnv home_env("HOME", tmp.path.string());

    auto mk = [&](std::string addr, std::string agent, std::string status, std::string cwd,
                  std::string tab) {
      return shipkit::HerdrTerminal{std::move(addr), std::move(agent), std::move(status),
                                    std::move(cwd), "space / " + std::move(tab)};
    };
    std::vector<shipkit::HerdrTerminal> terms{
      mk("a", "claude-code", "done", gone_wt.string(), "lane"),
      mk("b", "antigravity", "idle", gone_wt.string(), "lead"),
      mk("c", "codex", "working", gone_wt.string(), "busy"),
      mk("d", "zsh", "done", gone_wt.string(), "shell"),
      mk("e", "claude-code", "done", live_wt.string(), "live"),
      mk("k", "claude-code", "done", gone_wt.string(), "keep-tab"),
      mk("me", "claude-code", "done", gone_wt.string(), "self"),
      mk("rem", "claude-code", "done", "/opt/elsewhere/wt", "remote"),
      mk("pc/t7", "claude-code", "done", gone_wt.string(), "remote-addr"),
    };
    auto sweep = shipkit::plan_herdr_tidy(terms, std::nullopt, {"keep-tab"}, "me");
    expect(sweep.size() == std::size_t{1} && sweep[0].terminal.address == "a");

    {
      ScopedEnv no_home("HOME", std::nullopt);
      auto empty_sweep = shipkit::plan_herdr_tidy(terms, std::nullopt, {}, "me");
      expect(empty_sweep.empty());
    }

    auto cwd_plan = shipkit::plan_herdr_tidy(
      {
        mk("in", "claude-code", "done", live_wt.string(), "in"),
        mk("sub", "codex", "idle", (live_wt / "sub").string(), "sub"),
        mk("sib", "claude-code", "done", (tmp.path / "live-wt2").string(), "sib"),
        mk("pc/t8", "claude-code", "done", live_wt.string(), "remote-in-cwd"),
      },
      live_wt, {}, "");
    expect(cwd_plan.size() == std::size_t{2});
    expect(cwd_plan[0].terminal.address == "in");
    expect(cwd_plan[1].terminal.address == "sub");

    MockRunner runner;
    std::vector<std::string> hc_calls;
    runner.handler = [&](shipkit::ProcessSpec const &spec) {
      hc_calls.push_back(shipkit::util::join(spec.argv, " "));
      if (spec.argv.size() >= 2 && spec.argv[1] == "ls") {
        std::string payload =
          R"({"terminals":[{"address":"a","agent":"claude-code","status":"done","cwd":")"
          + gone_wt.string() + R"(","where":"s / lane"}]})";
        return shipkit::ProcessResult{0, payload, "", false};
      }
      return shipkit::ProcessResult{0, "", "", false};
    };
    std::ostringstream out;
    std::ostringstream err_out;
    auto res = shipkit::run_herdr_tidy(runner, {true, std::nullopt, {}, ""}, out, err_out);
    expect(res.has_value());
    expect(hc_calls.size() == std::size_t{3});
    expect(hc_calls[1] == "hc kill a");
    expect(hc_calls[2] == "hc rm a");
  };

  "worktree audit classification and prune-merged allowlist"_test = [] {
    TempDir tmp("shipkit-audit");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
    shipkit::SystemProcessRunner runner;

    auto origin = tmp.path / "origin.git";
    auto main_repo = tmp.path / "repo";
    (void)git_cmd(runner, tmp.path, {"init", "-q", "--bare", "-b", "main", origin.string()});
    (void)git_cmd(runner, tmp.path, {"init", "-q", "-b", "main", main_repo.string()});
    (void)git_cmd(runner, main_repo, {"remote", "add", "origin", origin.string()});
    write_file(main_repo / ".gitignore", ".planning/\nmise.local.toml\n");
    commit_file(runner, main_repo, "README");
    (void)git_cmd(runner, main_repo, {"add", ".gitignore"});
    (void)git_cmd(runner, main_repo, {"commit", "-q", "-m", "ignore plans"});
    (void)git_cmd(runner, main_repo, {"push", "-q", "-u", "origin", "main"});
    (void)git_cmd(runner, main_repo, {"remote", "set-head", "origin", "main"});

    auto wt_merged = tmp.path / "repo-merged";
    auto wt_dirty = tmp.path / "repo-dirty";
    auto wt_fresh = tmp.path / "repo-fresh";
    (void)git_cmd(runner, main_repo,
                  {"worktree", "add", "-q", "-b", "wt/merged", wt_merged.string()});
    commit_file(runner, wt_merged, "merged.txt");
    write_file(wt_merged / ".planning" / "plan-merged" / "task_plan.md", "# plan\n");
    write_file(wt_merged / "mise.local.toml", "[env]\nPLAN_ID = \"plan-merged\"\n");
    write_file(
      tmp.path / "state" / "agy-learn" / "reviews.jsonl",
      "{\"plan_id\":\"plan-merged\",\"outcome\":\"applied\",\"timestamp_unix_ns\":1800000000000000000}\n");

    (void)git_cmd(runner, main_repo,
                  {"worktree", "add", "-q", "-b", "wt/dirty", wt_dirty.string()});
    commit_file(runner, wt_dirty, "dirty.txt");
    write_file(wt_dirty / "mise.local.toml", "[env]\nPLAN_ID = \"plan-dirty\"\n");
    write_file(wt_dirty / "scratch.txt", "dirty\n");

    (void)git_cmd(runner, main_repo,
                  {"merge", "-q", "--no-ff", "-m", "merge wt/merged", "wt/merged"});
    (void)git_cmd(runner, main_repo,
                  {"merge", "-q", "--no-ff", "-m", "merge wt/dirty", "wt/dirty"});
    (void)git_cmd(runner, main_repo,
                  {"worktree", "add", "-q", "-b", "wt/fresh", wt_fresh.string()});

    (void)git_cmd(runner, main_repo, {"checkout", "-q", "-b", "squashed"});
    commit_file(runner, main_repo, "sq1.txt");
    commit_file(runner, main_repo, "sq2.txt");
    (void)git_cmd(runner, main_repo, {"checkout", "-q", "main"});
    (void)git_cmd(runner, main_repo, {"merge", "-q", "--squash", "squashed"});
    (void)git_cmd(runner, main_repo, {"commit", "-q", "-m", "squash squashed"});
    (void)git_cmd(runner, main_repo, {"push", "-q", "origin", "main"});

    std::ostringstream out;
    std::ostringstream err_out;
    auto bad_opts = shipkit::WorktreeAuditOptions{main_repo, "main", true, false, 3.0};
    auto bad_res = shipkit::run_worktree_audit(runner, bad_opts, out, err_out);
    expect(!bad_res.has_value() && bad_res.error().code == shipkit::ExitCode::timeout);

    auto bad_combo =
      shipkit::run_worktree_audit(runner, {main_repo, std::nullopt, true, true, 3.0}, out, err_out);
    expect(!bad_combo.has_value() && bad_combo.error().code == shipkit::ExitCode::timeout);

    auto prune_res = shipkit::run_worktree_audit(
      runner, {main_repo, std::nullopt, true, false, 3.0}, out, err_out);
    expect(prune_res.has_value()) << (prune_res.has_value() ? "" : prune_res.error().message);
    expect(!std::filesystem::exists(wt_merged));
    expect(std::filesystem::exists(wt_dirty));
    expect(std::filesystem::exists(wt_fresh));
    expect(
      std::filesystem::is_regular_file(main_repo / ".planning" / "plan-merged" / "task_plan.md"));

    std::ostringstream doc_out;
    int doc_rc = shipkit::run_worktree_audit_doctor(runner, main_repo, 3.0, 0.0, doc_out);
    expect(doc_rc == 0);
    expect(doc_out.str().find("worktree-stale: skipped (TimeoutError: time budget used up)")
           != std::string::npos);

    auto doc_rep = shipkit::run_worktree_audit(runner, {main_repo, std::nullopt, false, true, 3.0},
                                               out, err_out);
    expect(doc_rep.has_value()) << (doc_rep.has_value() ? "" : doc_rep.error().message);
    expect(!doc_rep->doctor_summary.empty());
  };

  "pr land refuses main checkout"_test = [] {
    TempDir tmp("shipkit-land-main");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    shipkit::SystemProcessRunner runner;
    auto main_repo = tmp.path / "repo";
    (void)git_cmd(runner, tmp.path, {"init", "-q", "-b", "wt/on-main", main_repo.string()});
    commit_file(runner, main_repo, "README");

    shipkit::PrLandOptions opts;
    opts.cwd = main_repo;
    opts.no_herdr_tidy = true;
    std::ostringstream out;
    std::ostringstream err_out;
    auto res = shipkit::run_pr_land(runner, opts, out, err_out);
    expect(!res.has_value());
    expect(res.error().code == shipkit::ExitCode::refused);
    expect(res.error().message.find("main checkout") != std::string::npos);
  };

  "pr ship and pr land end-to-end with mock gh"_test = [] {
    TempDir tmp("shipkit-e2e");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv no_sleep("SHIPKIT_NO_SLEEP", "1");
    ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());

    shipkit::SystemProcessRunner real_runner;
    auto origin = tmp.path / "origin.git";
    auto main_repo = tmp.path / "repo";
    auto feature = tmp.path / "repo-feat";
    (void)git_cmd(real_runner, tmp.path, {"init", "-q", "--bare", "-b", "main", origin.string()});
    (void)git_cmd(real_runner, tmp.path, {"init", "-q", "-b", "main", main_repo.string()});
    (void)git_cmd(real_runner, main_repo, {"remote", "add", "origin", origin.string()});
    write_file(main_repo / ".gitignore", ".planning/\nmise.local.toml\n");
    write_file(main_repo / ".shipkit.toml", "[ship]\nallow_skipped_checks = true\n");
    commit_file(real_runner, main_repo, "README");
    (void)git_cmd(real_runner, main_repo, {"add", ".gitignore", ".shipkit.toml"});
    (void)git_cmd(real_runner, main_repo, {"commit", "-q", "-m", "base"});
    (void)git_cmd(real_runner, main_repo, {"push", "-q", "-u", "origin", "main"});

    (void)git_cmd(real_runner, main_repo,
                  {"worktree", "add", "-q", "-b", "wt/feat", feature.string()});
    commit_file(real_runner, feature, "feature.txt");
    write_file(feature / ".planning" / "plan-feat" / "task_plan.md", "# plan\n");
    write_file(feature / "mise.local.toml", "[env]\nPLAN_ID = \"plan-feat\"\n");
    std::string head = git_cmd(real_runner, feature, {"rev-parse", "HEAD"});

    auto body_file = tmp.path / "pr-body.md";
    write_file(body_file, "Test PR body\n");

    MockRunner runner;
    runner.tools_on_path = {"git", "gh", "sh"};
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv[0] != "gh") {
        return real_runner.run(spec);
      }
      auto joined = shipkit::util::join(spec.argv, " ");
      if (joined.find("repo view") != std::string::npos) {
        expect(joined.find("autoMergeAllowed") == std::string::npos);
        return {0, R"({"nameWithOwner":"ray-manaloto/demo","defaultBranchRef":{"name":"main"}})",
                "", false};
      }
      if (spec.argv.size() == 3 && spec.argv[1] == "api"
          && spec.argv[2] == "repos/ray-manaloto/demo") {
        return {0, R"({"allow_auto_merge":false})", "", false};
      }
      if (joined.find("gh api user") != std::string::npos) {
        return {0, R"({"id":1428022,"login":"sortakool"})", "", false};
      }
      if (joined.find("pr list") != std::string::npos) {
        return {0, "[]", "", false};
      }
      if (joined.find("pr create") != std::string::npos) {
        // After pr create, next pr list is handled by changing mock state if needed; simplify via existing PR below.
        return {0, "https://github.com/ray-manaloto/demo/pull/7", "", false};
      }
      if (joined.find("pr view") != std::string::npos) {
        return {
          0,
          R"({"state":"OPEN","url":"https://github.com/ray-manaloto/demo/pull/7","headRefName":"wt/feat","baseRefName":"main","headRefOid":")"
            + head
            + R"(","mergeCommit":null,"commits":[{"committedDate":"1970-01-01T00:00:00Z"}],"autoMergeRequest":null})",
          "", false};
      }
      if (joined.find("/rules/branches/") != std::string::npos) {
        return {1, "", "HTTP 403 Forbidden", false};
      }
      if (joined.find("/check-runs") != std::string::npos) {
        return {
          0,
          R"({"check_runs":[{"name":"ci","status":"completed","conclusion":"success"},{"name":"bot","status":"completed","conclusion":"skipped"}]})",
          "", false};
      }
      if (joined.find("/comments") != std::string::npos) {
        return {0, "[]", "", false};
      }
      return {0, "", "", false};
    };

    // Return #7 on pr list after pr create.
    bool created = false;
    auto base_handler = runner.handler;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv[0] == "gh" && spec.argv.size() >= 3 && spec.argv[1] == "pr"
          && spec.argv[2] == "create") {
        created = true;
        return {0, "https://github.com/ray-manaloto/demo/pull/7", "", false};
      }
      if (spec.argv[0] == "gh" && spec.argv.size() >= 3 && spec.argv[1] == "pr"
          && spec.argv[2] == "list") {
        return {0, created ? R"([{"number":7}])" : "[]", "", false};
      }
      return base_handler(spec);
    };

    shipkit::PrShipOptions ship_opts;
    ship_opts.title = "Add feature";
    ship_opts.body_file = body_file;
    ship_opts.cwd = feature;
    std::ostringstream out;
    std::ostringstream err_out;
    auto ship_res = shipkit::run_pr_ship(runner, ship_opts, out, err_out);
    expect(ship_res.has_value()) << (ship_res.has_value() ? "" : ship_res.error().message);
    expect(ship_res->verdict == "GREEN");
    expect(ship_res->required_source == "head-check-runs");
    expect(ship_res->ready_command.find("--match-head-commit " + head) != std::string::npos);

    // Simulate merge on origin/main and verify pr land refuses without learn review, then succeeds.
    (void)git_cmd(real_runner, main_repo, {"merge", "-q", "--no-ff", "-m", "merge #7", "wt/feat"});
    std::string merged_sha = git_cmd(real_runner, main_repo, {"rev-parse", "HEAD"});
    (void)git_cmd(real_runner, main_repo, {"push", "-q", "origin", "main"});
    (void)git_cmd(real_runner, main_repo, {"reset", "--hard", "HEAD~1"});

    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv[0] != "gh") {
        return real_runner.run(spec);
      }
      auto joined = shipkit::util::join(spec.argv, " ");
      if (joined.find("repo view") != std::string::npos) {
        expect(joined.find("autoMergeAllowed") == std::string::npos);
        return {0, R"({"nameWithOwner":"ray-manaloto/demo","defaultBranchRef":{"name":"main"}})",
                "", false};
      }
      if (spec.argv.size() == 3 && spec.argv[1] == "api"
          && spec.argv[2] == "repos/ray-manaloto/demo") {
        return {0, R"({"allow_auto_merge":false})", "", false};
      }
      if (joined.find("pr list") != std::string::npos) {
        return {0, R"([{"number":7}])", "", false};
      }
      if (joined.find("pr view") != std::string::npos) {
        return {
          0,
          R"({"state":"MERGED","url":"https://github.com/ray-manaloto/demo/pull/7","headRefName":"wt/feat","baseRefName":"main","headRefOid":")"
            + head + R"(","mergeCommit":{"oid":")" + merged_sha
            + R"("},"commits":[{"committedDate":"1970-01-01T00:00:00Z"}],"autoMergeRequest":null})",
          "", false};
      }
      return {0, "", "", false};
    };

    shipkit::PrLandOptions land_opts;
    land_opts.cwd = feature;
    land_opts.no_herdr_tidy = true;
    auto blocked = shipkit::run_pr_land(runner, land_opts, out, err_out);
    expect(!blocked.has_value() && blocked.error().code == shipkit::ExitCode::refused);

    write_file(
      tmp.path / "state" / "agy-learn" / "reviews.jsonl",
      "{\"plan_id\":\"plan-feat\",\"outcome\":\"no_new_proposals\",\"timestamp_unix_ns\":1900000000000000000}\n");
    auto landed = shipkit::run_pr_land(runner, land_opts, out, err_out);
    expect(landed.has_value()) << (landed.has_value() ? "" : landed.error().message);
    expect(!std::filesystem::exists(feature));
    expect(
      std::filesystem::is_regular_file(main_repo / ".planning" / "plan-feat" / "task_plan.md"));
  };

  "detect_repo reads allow_auto_merge from rest api and rejects unknown fields"_test = [] {
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.size() >= 3 && spec.argv[1] == "repo" && spec.argv[2] == "view") {
        return {0, R"({"nameWithOwner":"ray-manaloto/demo","defaultBranchRef":{"name":"trunk"}})",
                "", false};
      }
      if (spec.argv.size() == 3 && spec.argv[1] == "api"
          && spec.argv[2] == "repos/ray-manaloto/demo") {
        return {0, R"({"allow_auto_merge":true})", "", false};
      }
      return {1, "", "unexpected gh call", false};
    };

    shipkit::GitHubClient gh(runner, std::filesystem::temp_directory_path());
    auto info = gh.detect_repo();
    expect(info.has_value()) << (info.has_value() ? "" : info.error().message);
    expect(info->name_with_owner == "ray-manaloto/demo");
    expect(info->default_branch == "trunk");
    expect(info->allow_auto_merge);
    expect(runner.recorded.size() == std::size_t{2});
    expect(runner.recorded[0]
           == std::vector<std::string>{"gh", "repo", "view", "--json",
                                       "nameWithOwner,defaultBranchRef"});
    expect(runner.recorded[1] == std::vector<std::string>{"gh", "api", "repos/ray-manaloto/demo"});

    runner.recorded.clear();
    runner.handler = [](shipkit::ProcessSpec const &) -> shipkit::ProcessResult {
      return {1, "", R"(Unknown JSON field: "autoMergeAllowed")", false};
    };
    auto fail = gh.detect_repo();
    expect(!fail.has_value());
    expect(fail.error().code == shipkit::ExitCode::refused);
    expect(runner.recorded.size() == std::size_t{1});
  };
};

auto main() -> int {}
