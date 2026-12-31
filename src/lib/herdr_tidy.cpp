#include "shipkit/herdr_tidy.hpp"

#include <glaze/glaze.hpp>
#include <optional>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <sstream>
#include <iostream>
#include <algorithm>
#include <string>
#include <unordered_set>
#include <vector>
#include <thread>

#include "shipkit/git.hpp"
#include "shipkit/util.hpp"

namespace shipkit {
namespace detail {

struct HcTerminalJson {
  std::optional<std::string> address;
  std::optional<std::string> agent;
  std::optional<std::string> status;
  std::optional<std::string> cwd;
  std::optional<std::string> where;
  std::optional<std::string> name;
  std::optional<std::string> state;
};

struct Foreground {
  std::vector<std::string> argv;
  std::string cwd;
  int pid = 0;
};
struct TerminalDetail {
  std::string address;
  std::string state;
  // The folder the tab was launched in; never its live cwd. Optional: it is evidence only, so
  // a null or absent value must never fail the scan.
  std::optional<std::string> cwd;
  std::optional<Foreground> foreground;
  int pid = 0;
  std::vector<std::string> argv;
};

struct SupervisorDetail {
  std::string address;
  std::optional<std::string> parent;
  std::optional<bool> die_with_parent;
};

struct HcLsObjectJson {
  std::optional<std::vector<HcTerminalJson>> terminals;
};

} // namespace detail

auto is_managed_agent(std::string_view agent) -> bool {
  return agent == "claude-code" || agent == "codex" || agent == "antigravity" || agent == "opencode"
         || agent == "claude" || agent == "agy";
}

namespace {

// Only the program's file name. A process can rewrite its title, and argv[0] then holds its
// arguments too.
auto program_name(std::vector<std::string> const &argv) -> std::string {
  if (argv.empty()) {
    return {};
  }
  auto const &title = argv.front();
  return std::filesystem::path(title.substr(0, title.find_first_of(" \t\r\n"))).filename().string();
}

auto is_finished_status(std::string_view status) -> bool {
  return status == "done" || status == "idle";
}

auto list_terminals(ProcessRunner &runner) -> Result<std::vector<HerdrTerminal>> {
  if (!runner.find_in_path("hc").has_value()) {
    return err(ExitCode::timeout, "hc not on PATH; skipped");
  }
  ProcessSpec spec;
  spec.argv = {"hc", "ls", "--json"};
  spec.timeout = std::chrono::seconds{30};
  auto res = runner.run(spec);
  if (res.timed_out || res.exit_code != 0) {
    return err(ExitCode::timeout, "hc ls failed (rc " + std::to_string(res.exit_code)
                                    + "): " + util::truncate_for_error(res.stderr_str, 200));
  }
  if (util::trim(res.stdout_str).empty()) {
    return err(ExitCode::timeout, "empty output from hc ls --json");
  }
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::vector<detail::HcTerminalJson> items;
  if (glz::read<kOpts>(items, res.stdout_str)) {
    detail::HcLsObjectJson obj;
    if (glz::read<kOpts>(obj, res.stdout_str) || !obj.terminals.has_value()) {
      return err(ExitCode::timeout, "cannot parse hc ls --json output");
    }
    items = std::move(*obj.terminals);
  }
  std::vector<HerdrTerminal> out;
  out.reserve(items.size());
  for (auto const &t : items) {
    HerdrTerminal row;
    row.address = t.address.value_or("");
    row.agent = t.agent.value_or("");
    row.status = t.status.value_or("");
    row.cwd = t.cwd.value_or("");
    row.state = t.state.value_or("");
    row.where = t.where.value_or(t.name.value_or(""));
    out.push_back(std::move(row));
  }
  return out;
}

auto append_retirement_log(std::filesystem::path const &path, std::string_view data) -> bool {
  int fd =
    open(path.c_str(), O_APPEND | O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
  if (fd < 0) {
    return false;
  }
  struct stat info{};
  bool ok = fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == geteuid()
            && info.st_nlink == 1 && fchmod(fd, 0600) == 0;
  while (ok && !data.empty()) {
    auto count = write(fd, data.data(), data.size());
    if (count < 0 && errno == EINTR) {
      continue;
    }
    ok = count > 0;
    if (ok) {
      data.remove_prefix(static_cast<std::size_t>(count));
    }
  }
  ok = ok && fsync(fd) == 0;
  return close(fd) == 0 && ok;
}

auto close_terminal(ProcessRunner &runner, std::string_view address) -> std::optional<std::string> {
  ProcessSpec kill_spec;
  kill_spec.argv = {"hc", "kill", std::string(address)};
  kill_spec.timeout = std::chrono::seconds{30};
  auto killed = runner.run(kill_spec);

  ProcessSpec rm_spec;
  rm_spec.argv = {"hc", "rm", std::string(address)};
  rm_spec.timeout = std::chrono::seconds{30};
  auto removed = runner.run(rm_spec);
  if (removed.exit_code != 0) {
    return "hc rm " + std::string(address) + " rc " + std::to_string(removed.exit_code)
           + " (kill rc " + std::to_string(killed.exit_code)
           + "): " + util::truncate_for_error(removed.stderr_str, 200);
  }
  return std::nullopt;
}

} // namespace

auto scan_live_agents(ProcessRunner &runner, std::filesystem::path const &root, bool allow_self)
  -> LiveAgents {
  LiveAgents scan;
  if (!runner.find_in_path("hc") && !util::getenv_opt("HC_TERMINAL_ID")
      && !util::getenv_opt("HERDR_TERMINAL") && !util::getenv_opt("SHIPKIT_LAND_PARENT")) {
    scan_agent_processes(runner, root, false, scan);
    return scan;
  }
  auto terms = list_terminals(runner);
  if (!terms) {
    scan.problems.push_back("Herdr scan failed: " + terms.error().message);
  } else {
    auto me =
      util::getenv_opt("HC_TERMINAL_ID").value_or(util::getenv_opt("HERDR_TERMINAL").value_or(""));
    if (allow_self) {
      if (auto parent = util::getenv_opt("SHIPKIT_LAND_PARENT")) {
        ProcessSpec spec;
        spec.argv = {"hc", "get", me, "--json"};
        spec.timeout = std::chrono::seconds{10};
        auto result = runner.run(spec);
        detail::SupervisorDetail supervisor;
        constexpr glz::opts kOpts{.error_on_unknown_keys = false};
        if (me.empty() || parent->empty() || me == *parent || result.exit_code != 0
            || result.timed_out || glz::read<kOpts>(supervisor, result.stdout_str)
            || supervisor.address != me || supervisor.parent != parent
            || supervisor.die_with_parent != false) {
          scan.problems.emplace_back("cannot verify independent Herdr landing terminal");
          return scan;
        }
        me = *parent;
      }
    }
    for (const auto &tab : *terms) {
      if (tab.address.empty() || tab.address.front() == '-') {
        scan.problems.emplace_back("Herdr scan returned an invalid address");
        continue;
      }
      if (tab.address.find_first_of("/:") != std::string::npos || tab.state == "finished") {
        continue;
      }
      bool managed = is_managed_agent(tab.agent);
      auto name = tab_name_from_where(tab.where);
      std::string label =
        (name.empty() ? (managed ? tab.agent : "terminal") : name) + " (" + tab.address + ")";
      ProcessSpec spec;
      spec.argv = {"hc", "get", tab.address, "--json"};
      spec.timeout = std::chrono::seconds{10};
      auto result = runner.run(spec);
      detail::TerminalDetail detail;
      constexpr glz::opts kOpts{.error_on_unknown_keys = false};
      if (result.timed_out || result.exit_code != 0 || glz::read<kOpts>(detail, result.stdout_str)
          || detail.address != tab.address || detail.state.empty()) {
        scan.problems.push_back("Herdr scan failed for " + label);
        continue;
      }
      if (detail.state == "finished") {
        continue;
      }
      std::filesystem::path cwd;
      int pid = 0;
      // Which process matched and where its cwd came from, for the refusal's evidence.
      std::string process;
      std::string cwd_source;
      if (detail.foreground) {
        cwd = detail.foreground->cwd;
        pid = detail.foreground->pid;
        cwd_source = "foreground";
        process = program_name(detail.foreground->argv);
      }
      if (!util::is_inside(cwd, root) && detail.pid > 0
          && (!managed
              || (!detail.argv.empty()
                  && is_managed_agent(
                    std::filesystem::path(detail.argv.front()).filename().string())))) {
        auto native_cwd = process_cwd(detail.pid);
        if (!native_cwd) {
          scan.problems.push_back("Herdr scan failed for " + label + ": "
                                  + native_cwd.error().message);
          continue;
        }
        if (cwd.empty() || util::is_inside(*native_cwd, root)) {
          cwd = *native_cwd;
          pid = detail.pid;
          cwd_source = "native";
          process = program_name(detail.argv);
        }
      }
      if (!cwd.is_absolute()) {
        scan.problems.push_back("Herdr scan has no current cwd for " + label);
        continue;
      }
      if (util::is_inside(cwd, root)) {
        if (!managed) {
          // A foreground shell PID also covers builtins and shells with background jobs.
          std::string const launched = detail.cwd.value_or("").empty() ? tab.cwd : *detail.cwd;
          scan.problems.push_back(
            label + ": terminal occupies worktree ("
            + (process.empty() ? std::string("unknown process") : process) + " pid "
            + (pid > 0 ? std::to_string(pid) : std::string("unknown")) + ", live " + cwd_source
            + " cwd " + cwd.string() + "; launched in "
            + (launched.empty() ? std::string("unknown") : launched)
            + "); move it or close it first");
        } else if (allow_self && me == tab.address) {
          scan.self_tab = tab.address;
          scan.self_pid = pid;
          scan.terminal_pid = detail.pid;
        } else {
          if (!allow_self && me == tab.address) {
            scan.problems.push_back("cannot retire the calling tab without a landing handoff: "
                                    + label);
          } else {
            scan.occupied.push_back({tab.address, label, pid, detail.pid});
          }
        }
      }
    }
  }
  scan_agent_processes(runner, root, allow_self, scan);
  return scan;
}

auto guard_worktree_removal(ProcessRunner &runner, std::filesystem::path const &root,
                            std::ostream *land_output, bool force_live_tabs,
                            std::function<Result<void>()> const &preflight) -> Result<void> {
  auto scan = scan_live_agents(runner, root, land_output != nullptr);
  auto rescan_after_close = [&](bool allow_self) {
    // Herdr can finish removing a terminal before the OS reaps its agent.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    for (;;) {
      auto next = scan_live_agents(runner, root, allow_self);
      if (next.problems.size() != next.native_occupants
          || (next.native_occupants == 0 && next.occupied.empty())
          || std::chrono::steady_clock::now() >= deadline) {
        return next;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
  };
  if (force_live_tabs && !scan.occupied.empty() && scan.problems.empty()) {
    auto caller =
      util::getenv_opt("HC_TERMINAL_ID").value_or(util::getenv_opt("HERDR_TERMINAL").value_or(""));
    if (std::ranges::any_of(scan.occupied,
                            [&](auto const &tab) { return tab.address == caller; })) {
      return err(
        ExitCode::refused,
        "cannot force removal from an occupied calling tab; land it or run from another terminal");
    }
    auto state = util::getenv_opt("XDG_STATE_HOME");
    auto home = util::getenv_opt("HOME");
    if (!state && !home) {
      return err(ExitCode::refused, "cannot locate landing log directory");
    }
    auto dir =
      (state ? std::filesystem::path(*state) : std::filesystem::path(*home) / ".local/state")
      / "shipkit/land";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
      return err(ExitCode::refused, "cannot create landing log directory");
    }
    std::ostringstream log;
    for (const auto &tab : scan.occupied) {
      if (!home) {
        return err(ExitCode::refused, "cannot resolve resume ID for " + tab.label);
      }
      ProcessSpec resolve;
      resolve.cwd = *home;
      resolve.unset_env = {"VIRTUAL_ENV", "DOTFILES_DOCTOR_SCOPE", "MISE_PROJECT_ROOT",
                           "MISE_CONFIG_ROOT"};
      resolve.argv = {"mise", "-C", *home, "run", "-q", "roll:session", tab.address};
      resolve.timeout = std::chrono::seconds{30};
      auto result = runner.run(resolve);
      auto const resume_id = util::trim(result.stdout_str);
      if (result.exit_code != 0 || result.timed_out || resume_id.empty() || resume_id.front() == '-'
          || resume_id.size() > 128
          || resume_id.find_first_not_of(
               "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-")
               != std::string::npos) {
        return err(ExitCode::refused, "cannot capture resume ID for " + tab.label);
      }
      log << root.string() << " " << tab.label << " resume " << resume_id << '\n';
    }
    if (preflight) {
      if (auto ready = preflight(); !ready) {
        return ready;
      }
    }
    auto log_path = dir / "retired-tabs.log";
    if (!append_retirement_log(log_path, log.str())) {
      return err(ExitCode::refused, "cannot persist tab resume IDs; worktree retained");
    }
    std::cerr << "Resume IDs saved in " << log_path << '\n';
    for (const auto &tab : scan.occupied) {
      std::cerr << "WARNING: stopping " << tab.label << '\n';
      ProcessSpec interrupt;
      interrupt.argv = {"hc", "interrupt", tab.address};
      interrupt.timeout = std::chrono::seconds{30};
      auto result = runner.run(interrupt);
      if (result.exit_code != 0 || result.timed_out) {
        return err(ExitCode::refused, "could not interrupt " + tab.label);
      }
      if (auto error = close_terminal(runner, tab.address)) {
        return err(ExitCode::refused, *error);
      }
    }
    scan = rescan_after_close(land_output != nullptr);
  }
  for (const auto &tab : scan.occupied) {
    scan.problems.push_back(tab.label);
  }
  if (scan.problems.empty() && !scan.self_tab.empty()) {
    if (!util::getenv_opt("SHIPKIT_LAND_PARENT")) {
      return err(ExitCode::refused,
                 "self-land requires an independent Herdr landing terminal; worktree retained");
    }
    if (preflight) {
      if (auto ready = preflight(); !ready) {
        return ready;
      }
    }
    *land_output
      << "pr:land: closing this tab before worktree removal; run new work in a fresh tab\n"
      << std::flush;
    if (auto failure = close_terminal(runner, scan.self_tab)) {
      return err(ExitCode::refused, *failure + "; worktree retained");
    }
    // A successful terminal command does not establish that its agent exited.
    scan = rescan_after_close(false);
    for (const auto &tab : scan.occupied) {
      scan.problems.push_back(tab.label);
    }
  }
  if (!scan.problems.empty()) {
    return err(ExitCode::refused,
               "live-agent scan: " + util::join(scan.problems, ", ") + "; worktree retained");
  }
  return {};
}

auto land_handoff_env_names() -> std::vector<std::string_view> const & {
  static std::vector<std::string_view> const kNames = [] {
    std::vector<std::string_view> names{
      "PATH",    "XDG_STATE_HOME", "XDG_CONFIG_HOME",   "PLAN_ID",
      "GH_HOST", "SSH_AUTH_SOCK",  "GIT_CONFIG_GLOBAL", "GIT_CONFIG_NOSYSTEM",
      "GIT_SSH", "MISE_ENV",       "SHIPKIT_LOG"};
    auto const &mise = mise_location_env_names();
    names.insert(names.end(), mise.begin(), mise.end());
    return names;
  }();
  return kNames;
}

auto supervise_land(ProcessRunner &runner, std::filesystem::path const &root,
                    std::vector<std::string> const &command) -> Result<std::optional<int>> {
  if (util::getenv_opt("SHIPKIT_LAND_PARENT")
      || (!util::getenv_opt("HC_TERMINAL_ID") && !util::getenv_opt("HERDR_TERMINAL"))) {
    return std::nullopt;
  }
  auto scan = scan_live_agents(runner, root, true);
  if (!scan.problems.empty()) {
    return err(ExitCode::refused, util::join(scan.problems, ", "));
  }
  if (scan.self_tab.empty()) {
    return std::nullopt;
  }
  auto main_root = GitClient(runner, root).main_root();
  if (!main_root) {
    return std::unexpected(main_root.error());
  }
  ProcessSpec spec;
  spec.argv = {"hc",
               "run",
               "--outlive-parent",
               "--timeout",
               "3600",
               "--no-notify",
               "--rm",
               "--parent",
               scan.self_tab,
               "--cwd",
               main_root->string(),
               "--",
               "env",
               "SHIPKIT_LAND_PARENT=" + scan.self_tab,
               "SHIPKIT_LAND_CALLER=" + std::to_string(::getpid()),
               "SHIPKIT_LAND_WORKTREE=" + root.string()};
  for (auto key : land_handoff_env_names()) {
    if (auto value = util::getenv_opt(std::string(key).c_str())) {
      spec.argv.push_back(std::string(key) + "=" + *value);
    }
  }
  spec.argv.insert(spec.argv.end(), command.begin(), command.end());
  spec.stream_output = true;
  auto run = runner.run(spec);
  if (run.exit_code < 0 && !run.stderr_str.empty()) {
    return err(ExitCode::refused, run.stderr_str);
  }
  if (run.exit_code < 0 || run.timed_out) {
    return err(ExitCode::refused, "independent Herdr landing command did not finish");
  }
  return std::optional<int>{run.exit_code};
}

auto tab_name_from_where(std::string_view where) -> std::string {
  auto pos = where.rfind(" / ");
  if (pos == std::string_view::npos) {
    return std::string(where);
  }
  return std::string(where.substr(pos + 3));
}

auto plan_herdr_tidy(std::vector<HerdrTerminal> const &terms,
                     std::optional<std::filesystem::path> const &cwd,
                     std::vector<std::string> const &keep, std::string_view me_id,
                     std::function<bool(std::filesystem::path const &)> const &exists_fn)
  -> std::vector<HerdrTidyCandidate> {
  std::unordered_set<std::string> keep_set(keep.begin(), keep.end());
  std::optional<std::filesystem::path> home;
  if (auto const home_raw = util::getenv_opt("HOME"); home_raw.has_value()) {
    home = util::normalize_path(std::filesystem::path(*home_raw));
  }
  std::optional<std::filesystem::path> root;
  if (cwd.has_value() && !cwd->empty()) {
    root = util::normalize_path(*cwd);
  } else if (!home.has_value()) {
    return {};
  }
  auto check_exists = [&](std::filesystem::path const &p) -> bool {
    if (exists_fn) {
      return exists_fn(p);
    }
    std::error_code ec;
    return std::filesystem::exists(p, ec);
  };

  std::vector<HerdrTidyCandidate> out;
  for (auto const &term : terms) {
    if (term.address.empty() || term.address.find('/') != std::string::npos
        || term.address.find(':') != std::string::npos || term.cwd.empty()) {
      continue;
    }
    std::filesystem::path folder{term.cwd};
    if (!folder.is_absolute() || !is_managed_agent(term.agent)) {
      continue;
    }
    if (term.address == me_id || keep_set.contains(term.address)
        || keep_set.contains(tab_name_from_where(term.where))) {
      continue;
    }
    auto const norm = util::normalize_path(folder);
    if (root.has_value()) {
      if (is_finished_status(term.status) && util::is_inside(norm, *root)) {
        out.push_back(HerdrTidyCandidate{term, "in landed worktree " + root->filename().string()});
      }
    } else if (home.has_value() && term.status == "done" && util::is_inside(norm, *home)
               && !check_exists(norm)) {
      out.push_back(HerdrTidyCandidate{term, "folder is gone"});
    }
  }
  return out;
}

auto run_herdr_tidy(ProcessRunner &runner, HerdrTidyOptions const &opts, std::ostream &out,
                    std::ostream &err_out) -> Result<HerdrTidyReport> {
  if (opts.cwd.has_value() && opts.cwd->empty()) {
    return err(ExitCode::refused, "empty --cwd path");
  }
  if (!opts.cwd.has_value() && !util::getenv_opt("HOME").has_value()) {
    return err(ExitCode::refused, "HOME is unset; refusing sweep");
  }
  auto terms_res = list_terminals(runner);
  if (!terms_res.has_value()) {
    return std::unexpected(terms_res.error());
  }
  std::string me = opts.me_id;
  if (me.empty()) {
    me = util::getenv_opt("HC_TERMINAL_ID").value_or("");
  }
  if (me.empty()) {
    me = util::getenv_opt("HERDR_TERMINAL").value_or("");
  }
  std::vector<std::string> keep = opts.keep;
  if (auto h_term = util::getenv_opt("HERDR_TERMINAL"); h_term.has_value()) {
    keep.push_back(*h_term);
  }
  if (auto h_tab = util::getenv_opt("HERDR_TAB"); h_tab.has_value()) {
    keep.push_back(*h_tab);
    keep.push_back(tab_name_from_where(*h_tab));
  }
  std::optional<std::filesystem::path> abs_cwd;
  if (opts.cwd.has_value()) {
    std::error_code ec;
    abs_cwd = std::filesystem::absolute(*opts.cwd, ec);
    if (ec) {
      abs_cwd = *opts.cwd;
    }
  }

  HerdrTidyReport report;
  report.planned = plan_herdr_tidy(*terms_res, abs_cwd, keep, me);
  if (report.planned.empty()) {
    out << "herdr:tidy: no finished agent tabs to close\n";
    return report;
  }

  std::string_view const verb = opts.apply ? "closed" : "would close";
  for (auto const &cand : report.planned) {
    auto const &t = cand.terminal;
    std::string label = tab_name_from_where(t.where) + " (" + t.address + ") [" + t.agent + ", "
                        + t.status + "]: " + cand.reason;
    if (opts.apply) {
      if (auto close_err = close_terminal(runner, t.address); close_err.has_value()) {
        report.failed.push_back(label + ": " + *close_err);
        err_out << "herdr:tidy: FAILED " << label << ": " << *close_err << '\n';
      } else {
        report.closed.push_back(t.address);
        out << "herdr:tidy: " << verb << ' ' << label << '\n';
      }
    } else {
      out << "herdr:tidy: " << verb << ' ' << label << '\n';
    }
  }
  if (!opts.apply) {
    out << "herdr:tidy: dry run; pass --apply to close them\n";
  }
  if (!report.failed.empty()) {
    return err(ExitCode::check_failed, "one or more tabs failed to close");
  }
  return report;
}

} // namespace shipkit
