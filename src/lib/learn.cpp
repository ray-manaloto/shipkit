#include "shipkit/learn.hpp"

#include <charconv>
#include <chrono>
#include <fstream>
#include <glaze/glaze.hpp>
#include <optional>
#include <string>
#include <string_view>

#include "shipkit/util.hpp"

namespace shipkit {
namespace detail {

struct ReviewRecord {
  std::optional<std::string> plan_id;
  std::optional<std::string> worktree_slug;
  std::optional<std::string> outcome;
  std::optional<std::int64_t> timestamp_unix_ns;
};

} // namespace detail

namespace {

auto is_done_outcome(std::optional<std::string> const &outcome) -> bool {
  if (!outcome.has_value()) {
    return false;
  }
  return *outcome == "proposed" || *outcome == "no_new_proposals" || *outcome == "applied";
}

auto parse_two_digits(std::string_view s, std::size_t pos, unsigned &out) -> bool {
  if (pos + 2 > s.size()) {
    return false;
  }
  if (std::isdigit(static_cast<unsigned char>(s[pos])) == 0
      || std::isdigit(static_cast<unsigned char>(s[pos + 1])) == 0) {
    return false;
  }
  unsigned v = 0;
  auto [ptr, ec] = std::from_chars(s.data() + pos, s.data() + pos + 2, v);
  if (ec != std::errc{} || ptr != s.data() + pos + 2) {
    return false;
  }
  out = v;
  return true;
}

auto parse_four_digits(std::string_view s, std::size_t pos, int &out) -> bool {
  if (pos + 4 > s.size()) {
    return false;
  }
  for (std::size_t i = 0; i < 4; ++i) {
    if (std::isdigit(static_cast<unsigned char>(s[pos + i])) == 0) {
      return false;
    }
  }
  int v = 0;
  auto [ptr, ec] = std::from_chars(s.data() + pos, s.data() + pos + 4, v);
  if (ec != std::errc{} || ptr != s.data() + pos + 4) {
    return false;
  }
  out = v;
  return true;
}

auto open_ledger_if_present(std::filesystem::path const &ledger_path)
  -> Result<std::optional<std::ifstream>> {
  std::error_code ec;
  auto sym = std::filesystem::symlink_status(ledger_path, ec);
  if (sym.type() == std::filesystem::file_type::not_found) {
    return std::optional<std::ifstream>{};
  }
  if (ec) {
    return err(ExitCode::refused,
               "cannot stat learn ledger " + ledger_path.string() + ": " + ec.message());
  }
  auto st = std::filesystem::status(ledger_path, ec);
  if (ec || !std::filesystem::is_regular_file(st)) {
    return err(ExitCode::refused,
               "learn ledger is not a readable regular file: " + ledger_path.string());
  }
  std::ifstream ifs(ledger_path);
  if (!ifs.is_open()) {
    return err(ExitCode::refused, "cannot open learn ledger: " + ledger_path.string());
  }
  return ifs;
}

} // namespace

auto reviews_ledger_path() -> std::filesystem::path {
  if (auto xdg = util::getenv_opt("XDG_STATE_HOME"); xdg.has_value()) {
    return std::filesystem::path(*xdg) / "agy-learn" / "reviews.jsonl";
  }
  if (auto home = util::getenv_opt("HOME"); home.has_value()) {
    return std::filesystem::path(*home) / ".local" / "state" / "agy-learn" / "reviews.jsonl";
  }
  return std::filesystem::path(".local") / "state" / "agy-learn" / "reviews.jsonl";
}

auto parse_iso8601_utc_ns(std::string_view iso) -> Result<std::int64_t> {
  // Minimum form: YYYY-MM-DDTHH:MM:SSZ (20 chars)
  auto s = util::trim(iso);
  if (s.size() < 20 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != 't') || s[13] != ':'
      || s[16] != ':') {
    return err(ExitCode::refused, "invalid ISO-8601 timestamp: " + std::string(s));
  }
  int year = 0;
  unsigned month = 0;
  unsigned day = 0;
  unsigned hour = 0;
  unsigned minute = 0;
  unsigned second = 0;
  if (!parse_four_digits(s, 0, year) || !parse_two_digits(s, 5, month)
      || !parse_two_digits(s, 8, day) || !parse_two_digits(s, 11, hour)
      || !parse_two_digits(s, 14, minute) || !parse_two_digits(s, 17, second)) {
    return err(ExitCode::refused, "invalid ISO-8601 fields: " + std::string(s));
  }
  std::chrono::year_month_day ymd{std::chrono::year{year}, std::chrono::month{month},
                                  std::chrono::day{day}};
  if (!ymd.ok() || year < 1678 || year > 2261 || hour > 23 || minute > 59 || second > 60) {
    return err(ExitCode::refused, "out-of-range ISO-8601 date: " + std::string(s));
  }

  std::size_t idx = 19;
  std::int64_t sub_ns = 0;
  if (idx < s.size() && s[idx] == '.') {
    ++idx;
    if (idx >= s.size() || std::isdigit(static_cast<unsigned char>(s[idx])) == 0) {
      return err(ExitCode::refused, "expected fractional digits after '.' in: " + std::string(s));
    }
    std::int64_t scale = 100'000'000;
    while (idx < s.size() && std::isdigit(static_cast<unsigned char>(s[idx])) != 0) {
      if (scale > 0) {
        sub_ns += static_cast<std::int64_t>(s[idx] - '0') * scale;
        scale /= 10;
      }
      ++idx;
    }
  }

  if (idx >= s.size()) {
    return err(ExitCode::refused,
               "missing timezone offset in ISO-8601 timestamp: " + std::string(s));
  }
  std::int64_t tz_offset_s = 0;
  if (s[idx] == 'Z' || s[idx] == 'z') {
    ++idx;
  } else if (s[idx] == '+' || s[idx] == '-') {
    int sign = (s[idx] == '+') ? 1 : -1;
    ++idx;
    unsigned tz_h = 0;
    unsigned tz_m = 0;
    if (!parse_two_digits(s, idx, tz_h) || tz_h > 23) {
      return err(ExitCode::refused, "invalid ISO-8601 tz offset: " + std::string(s));
    }
    idx += 2;
    if (idx < s.size() && s[idx] == ':') {
      ++idx;
    }
    if (!parse_two_digits(s, idx, tz_m) || tz_m > 59) {
      return err(ExitCode::refused, "invalid ISO-8601 tz offset minutes: " + std::string(s));
    }
    idx += 2;
    tz_offset_s =
      sign * (static_cast<std::int64_t>(tz_h) * 3600 + static_cast<std::int64_t>(tz_m) * 60);
  } else {
    return err(ExitCode::refused, "invalid timezone in ISO-8601 timestamp: " + std::string(s));
  }
  if (idx != s.size()) {
    return err(ExitCode::refused, "trailing characters in ISO-8601 timestamp: " + std::string(s));
  }

  auto days = std::chrono::sys_days{ymd};
  auto tp = days + std::chrono::hours{hour} + std::chrono::minutes{minute}
            + std::chrono::seconds{second} - std::chrono::seconds{tz_offset_s};
  auto sec_since_epoch =
    std::chrono::duration_cast<std::chrono::seconds>(tp.time_since_epoch()).count();
  return sec_since_epoch * 1'000'000'000LL + sub_ns;
}

auto has_review_for_land(std::filesystem::path const &ledger_path, std::string_view plan_id,
                         std::string_view worktree_slug, std::string_view first_commit_at)
  -> Result<bool> {
  if (plan_id.empty() && worktree_slug.empty()) {
    return false;
  }
  auto since_res = parse_iso8601_utc_ns(first_commit_at);
  if (!since_res.has_value()) {
    return std::unexpected(since_res.error());
  }
  std::int64_t const since_ns = *since_res;
  auto ifs_res = open_ledger_if_present(ledger_path);
  if (!ifs_res.has_value()) {
    return std::unexpected(ifs_res.error());
  }
  if (!ifs_res->has_value()) {
    return false;
  }
  auto &ifs = **ifs_res;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::string line;
  std::size_t line_no = 0;
  bool matched = false;
  while (std::getline(ifs, line)) {
    ++line_no;
    auto clean = util::trim(line);
    if (clean.empty()) {
      continue;
    }
    detail::ReviewRecord rec;
    if (glz::read<kOpts>(rec, clean)) {
      return err(ExitCode::refused, "malformed review record at " + ledger_path.string() + ":"
                                      + std::to_string(line_no));
    }
    bool const same = !plan_id.empty()
                        ? (rec.plan_id.has_value() && *rec.plan_id == plan_id)
                        : (rec.worktree_slug.has_value() && *rec.worktree_slug == worktree_slug);
    if (same && is_done_outcome(rec.outcome) && rec.timestamp_unix_ns.has_value()
        && *rec.timestamp_unix_ns >= since_ns) {
      matched = true;
    }
  }
  if (ifs.bad()) {
    return err(ExitCode::refused, "I/O error reading learn ledger: " + ledger_path.string());
  }
  return matched;
}

auto has_review_for_plan(std::filesystem::path const &ledger_path, std::string_view plan_id)
  -> Result<bool> {
  if (plan_id.empty()) {
    return false;
  }
  auto ifs_res = open_ledger_if_present(ledger_path);
  if (!ifs_res.has_value()) {
    return std::unexpected(ifs_res.error());
  }
  if (!ifs_res->has_value()) {
    return false;
  }
  auto &ifs = **ifs_res;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::string line;
  std::size_t line_no = 0;
  bool matched = false;
  while (std::getline(ifs, line)) {
    ++line_no;
    auto clean = util::trim(line);
    if (clean.empty()) {
      continue;
    }
    detail::ReviewRecord rec;
    if (glz::read<kOpts>(rec, clean)) {
      return err(ExitCode::refused, "malformed review record at " + ledger_path.string() + ":"
                                      + std::to_string(line_no));
    }
    if (rec.plan_id.has_value() && *rec.plan_id == plan_id && is_done_outcome(rec.outcome)) {
      matched = true;
    }
  }
  if (ifs.bad()) {
    return err(ExitCode::refused, "I/O error reading learn ledger: " + ledger_path.string());
  }
  return matched;
}

} // namespace shipkit
