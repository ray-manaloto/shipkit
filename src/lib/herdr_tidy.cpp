#include "shipkit/herdr_tidy.hpp"

#include <glaze/glaze.hpp>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "shipkit/util.hpp"

namespace shipkit {
namespace detail {

struct HcTerminalJson {
  std::optional<std::string> address;
  std::optional<std::string> agent;
  std::optional<std::string> status;
  std::optional<std::string> cwd;
  std::optional<std::string> where;
};

struct HcLsObjectJson {
  std::optional<std::vector<HcTerminalJson>> terminals;
};

} // namespace detail

namespace {

auto is_managed_agent(std::string_view agent) -> bool {
  return agent == "claude-code" || agent == "codex" || agent == "antigravity"
         || agent == "opencode";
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
    row.where = t.where.value_or("");
    out.push_back(std::move(row));
  }
  return out;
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
