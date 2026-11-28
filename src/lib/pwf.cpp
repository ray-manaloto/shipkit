#include "shipkit/pwf.hpp"

#include <ctime>
#include <format>
#include <fstream>
#include <glaze/glaze.hpp>
#include <sstream>
#include <string>
#include <vector>

#include "shipkit/util.hpp"

namespace shipkit {
namespace detail {

struct PwfReleaseManifest {
  std::string skill_pkg_rel;
};

struct WorktreeEvidence {
  std::string verified_at;
  std::string worktree;
  std::string branch;
  std::string plan_id;
  std::optional<int> github_issue;
  std::optional<std::string> github_issue_url;
};

} // namespace detail

namespace {

auto read_text_file(std::filesystem::path const &p) -> Result<std::string> {
  std::ifstream ifs(p, std::ios::binary);
  if (!ifs.is_open()) {
    return err(ExitCode::refused, "cannot open file: " + p.string());
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

auto write_text_file(std::filesystem::path const &p, std::string_view content) -> Result<void> {
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return err(ExitCode::refused, "cannot write file: " + p.string());
  }
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
  if (!ofs.good()) {
    return err(ExitCode::refused, "failed writing file: " + p.string());
  }
  return {};
}

auto is_heading_prefix(std::string_view line) -> bool {
  if (!line.starts_with('#')) {
    return false;
  }
  std::size_t hashes = 0;
  while (hashes < line.size() && line[hashes] == '#') {
    ++hashes;
  }
  return hashes >= 1 && hashes <= 6 && hashes < line.size()
         && (line[hashes] == ' ' || line[hashes] == '\t');
}

auto is_goal_heading(std::string_view line) -> bool {
  if (!line.starts_with("##")) {
    return false;
  }
  std::size_t i = 2;
  if (i >= line.size() || (line[i] != ' ' && line[i] != '\t')) {
    return false;
  }
  while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
    ++i;
  }
  return util::trim(line.substr(i)) == "Goal";
}

auto doctor_line_is_failure(std::string_view line) -> bool {
  return line.starts_with("FAIL ") || line.find("PLAN TAMPERED") != std::string_view::npos
         || line.find("hash mismatches") != std::string_view::npos
         || line.starts_with("WARN  injection:") || line.starts_with("WARN  PLANNING_DISABLED");
}

} // namespace

auto format_ns_timestamp(std::chrono::system_clock::time_point tp) -> std::string {
  auto const ns_since_epoch =
    std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
  std::int64_t sec = ns_since_epoch / 1'000'000'000LL;
  std::int64_t rem = ns_since_epoch % 1'000'000'000LL;
  if (rem < 0) {
    --sec;
    rem += 1'000'000'000LL;
  }
  std::time_t tt = static_cast<std::time_t>(sec);
  std::tm local_tm{};
  if (::localtime_r(&tt, &local_tm) == nullptr) {
    return std::format("19700101T000000.{:09d}+0000", rem);
  }
  char date_buf[32]{};
  char tz_buf[16]{};
  if (std::strftime(date_buf, sizeof(date_buf), "%Y%m%dT%H%M%S", &local_tm) == 0
      || std::strftime(tz_buf, sizeof(tz_buf), "%z", &local_tm) == 0) {
    return std::format("19700101T000000.{:09d}+0000", rem);
  }
  return std::format("{}.{:09d}{}", date_buf, rem, tz_buf);
}

auto resolve_pwf_scripts_dir() -> Result<std::filesystem::path> {
  auto home = util::getenv_opt("HOME");
  if (!home.has_value()) {
    return err(ExitCode::refused, "HOME is unset; cannot locate planning-with-files");
  }
  auto const pwf_base = std::filesystem::path(*home) / ".local" / "share" / "agy-pwf" / "current";
  auto const rel_json = pwf_base / ".agy-pwf-release.json";
  std::error_code ec;
  if (!std::filesystem::is_regular_file(rel_json, ec) || ec) {
    return err(ExitCode::refused,
               "planning-with-files release manifest missing: " + rel_json.string());
  }
  auto content = read_text_file(rel_json);
  if (!content.has_value()) {
    return std::unexpected(content.error());
  }
  detail::PwfReleaseManifest manifest;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  if (glz::read<kOpts>(manifest, *content) || manifest.skill_pkg_rel.empty()) {
    return err(ExitCode::refused, "could not read skill_pkg_rel from " + rel_json.string());
  }
  std::filesystem::path rel_pkg{manifest.skill_pkg_rel};
  if (rel_pkg.is_absolute()) {
    return err(ExitCode::refused, "invalid absolute skill_pkg_rel in " + rel_json.string());
  }
  auto const pwf_dir = pwf_base / rel_pkg;
  if (!util::is_inside(pwf_dir, pwf_base)) {
    return err(ExitCode::refused, "skill_pkg_rel escapes agy-pwf base directory");
  }
  for (std::string_view script :
       {"init-session.sh", "resolve-plan-dir.sh", "attest-plan.sh", "plan-doctor.sh"}) {
    std::error_code sec;
    if (!std::filesystem::is_regular_file(pwf_dir / "scripts" / script, sec) || sec) {
      return err(ExitCode::refused,
                 "planning-with-files script missing: " + (pwf_dir / "scripts" / script).string());
    }
  }
  return pwf_dir;
}

auto rewrite_task_plan_for_issue(std::filesystem::path const &task_plan_path,
                                 IssueInfo const &issue) -> Result<void> {
  auto raw = read_text_file(task_plan_path);
  if (!raw.has_value()) {
    return std::unexpected(raw.error());
  }
  auto lines = util::split_lines(*raw);
  if (lines.empty()) {
    lines.emplace_back();
  }
  lines[0] = std::format("# Task Plan: #{} {}", issue.number, issue.title);

  std::optional<std::size_t> goal_idx;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (is_goal_heading(lines[i])) {
      goal_idx = i;
      break;
    }
  }
  std::vector<std::string> rebuilt;
  std::string const goal_line = "Implement " + issue.url;
  if (goal_idx.has_value()) {
    std::size_t end_idx = lines.size();
    for (std::size_t i = *goal_idx + 1; i < lines.size(); ++i) {
      if (is_heading_prefix(lines[i])) {
        end_idx = i;
        break;
      }
    }
    for (std::size_t i = 0; i <= *goal_idx; ++i) {
      rebuilt.push_back(lines[i]);
    }
    rebuilt.push_back(goal_line);
    rebuilt.emplace_back();
    for (std::size_t i = end_idx; i < lines.size(); ++i) {
      rebuilt.push_back(lines[i]);
    }
  } else {
    rebuilt.push_back(lines[0]);
    rebuilt.emplace_back();
    rebuilt.emplace_back("## Goal");
    rebuilt.push_back(goal_line);
    rebuilt.emplace_back();
    for (std::size_t i = 1; i < lines.size(); ++i) {
      rebuilt.push_back(lines[i]);
    }
  }
  while (!rebuilt.empty() && util::trim(rebuilt.back()).empty()) {
    rebuilt.pop_back();
  }
  std::string out = util::join(rebuilt, "\n") + "\n";
  return write_text_file(task_plan_path, out);
}

auto init_worktree_plan(ProcessRunner &runner, std::filesystem::path const &wt_dir,
                        std::string_view slug, std::optional<IssueInfo> const &issue)
  -> Result<PwfInitResult> {
  if (!util::is_valid_slug(slug)) {
    return err(ExitCode::refused, "invalid slug for PWF plan initialization");
  }
  auto pwf_dir_res = resolve_pwf_scripts_dir();
  if (!pwf_dir_res.has_value()) {
    return std::unexpected(pwf_dir_res.error());
  }
  auto const &pwf_dir = *pwf_dir_res;

  {
    ProcessSpec spec;
    spec.argv = {"sh", (pwf_dir / "scripts" / "init-session.sh").string(), std::string(slug)};
    spec.cwd = wt_dir;
    spec.unset_env = {"PWF_PLAN_ROOT", "PLAN_ID"};
    auto res = runner.run(spec);
    if (res.exit_code != 0) {
      return err(ExitCode::refused, "init-session.sh failed in " + wt_dir.string() + ": "
                                      + util::truncate_for_error(
                                        res.stderr_str.empty() ? res.stdout_str : res.stderr_str));
    }
  }

  auto const active_file = wt_dir / ".planning" / ".active_plan";
  auto active_raw = read_text_file(active_file);
  if (!active_raw.has_value()) {
    return err(ExitCode::refused, "init-session.sh did not create " + active_file.string());
  }
  std::string_view active_sv{*active_raw};
  if (active_sv.starts_with("\xEF\xBB\xBF")) {
    active_sv.remove_prefix(3);
  }
  std::string plan_id;
  for (char ch : active_sv) {
    if (std::isspace(static_cast<unsigned char>(ch)) == 0) {
      plan_id.push_back(ch);
    }
  }
  if (!util::is_safe_single_name(plan_id)) {
    return err(ExitCode::refused, "invalid or empty PLAN_ID in " + active_file.string());
  }

  std::filesystem::path resolved_dir;
  {
    ProcessSpec spec;
    spec.argv = {"sh", (pwf_dir / "scripts" / "resolve-plan-dir.sh").string()};
    spec.cwd = wt_dir;
    spec.unset_env = {"PWF_PLAN_ROOT"};
    spec.set_env = {{"PLAN_ID", plan_id}};
    auto res = runner.run(spec);
    auto out = std::string(util::trim(res.stdout_str));
    std::error_code rec;
    if (res.exit_code != 0 || out.empty()
        || !std::filesystem::is_regular_file(std::filesystem::path(out) / "task_plan.md", rec)
        || rec) {
      return err(ExitCode::refused,
                 "resolve-plan-dir.sh failed for PLAN_ID=" + plan_id + " in " + wt_dir.string());
    }
    resolved_dir = std::filesystem::path(out);
  }

  if (issue.has_value()) {
    auto rw = rewrite_task_plan_for_issue(resolved_dir / "task_plan.md", *issue);
    if (!rw.has_value()) {
      return std::unexpected(rw.error());
    }
    ProcessSpec attest;
    attest.argv = {"sh", (pwf_dir / "scripts" / "attest-plan.sh").string(), "--target", plan_id};
    attest.cwd = wt_dir;
    attest.unset_env = {"PWF_PLAN_ROOT", "PLAN_ID"};
    auto ares = runner.run(attest);
    if (ares.exit_code != 0) {
      return err(
        ExitCode::refused,
        "attest-plan.sh failed for " + plan_id + ": "
          + util::truncate_for_error(ares.stderr_str.empty() ? ares.stdout_str : ares.stderr_str));
    }
  }

  PwfInitResult result;
  result.plan_id = std::move(plan_id);
  result.plan_dir = std::move(resolved_dir);
  return result;
}

auto run_plan_doctor(ProcessRunner &runner, std::filesystem::path const &wt_dir,
                     std::string_view plan_id) -> Result<std::string> {
  auto pwf_dir_res = resolve_pwf_scripts_dir();
  if (!pwf_dir_res.has_value()) {
    return std::unexpected(pwf_dir_res.error());
  }
  ProcessSpec doc_spec;
  doc_spec.argv = {"sh", (*pwf_dir_res / "scripts" / "plan-doctor.sh").string()};
  doc_spec.cwd = wt_dir;
  doc_spec.unset_env = {"PWF_PLAN_ROOT"};
  doc_spec.set_env = {{"PLAN_ID", std::string(plan_id)}};
  doc_spec.merge_stderr_to_stdout = true;
  doc_spec.timeout = std::chrono::seconds{30};
  auto doc_res = runner.run(doc_spec);
  if (doc_res.timed_out || doc_res.exit_code != 0) {
    return err(ExitCode::refused, "plan-doctor failed in " + wt_dir.string() + " (rc "
                                    + std::to_string(doc_res.exit_code)
                                    + "): " + util::truncate_for_error(doc_res.stdout_str));
  }
  bool saw_pass_injection = false;
  for (auto const &line : util::split_lines(doc_res.stdout_str)) {
    if (doctor_line_is_failure(line)) {
      return err(ExitCode::refused,
                 "plan-doctor reported failure in " + wt_dir.string() + ": " + line);
    }
    if (line.starts_with("PASS  injection: emits plan context")) {
      saw_pass_injection = true;
    }
  }
  if (!saw_pass_injection) {
    return err(ExitCode::refused,
               "plan-doctor did not confirm hook injection in " + wt_dir.string());
  }
  return doc_res.stdout_str;
}

auto write_worktree_evidence(std::filesystem::path const &evidence_path,
                             std::filesystem::path const &wt_dir, std::string_view branch,
                             std::string_view plan_id, std::optional<IssueInfo> const &issue)
  -> Result<std::string> {
  std::string ts = format_ns_timestamp();
  detail::WorktreeEvidence ev;
  ev.verified_at = ts;
  ev.worktree = wt_dir.string();
  ev.branch = std::string(branch);
  ev.plan_id = std::string(plan_id);
  if (issue.has_value()) {
    ev.github_issue = issue->number;
    ev.github_issue_url = issue->url;
  }
  std::string json_buf;
  if (auto ec = glz::write<glz::opts{.prettify = true}>(ev, json_buf); ec) {
    return err(ExitCode::refused, "failed to serialize worktree evidence");
  }
  json_buf.push_back('\n');
  auto wr = write_text_file(evidence_path, json_buf);
  if (!wr.has_value()) {
    return std::unexpected(wr.error());
  }
  return ts;
}

} // namespace shipkit
