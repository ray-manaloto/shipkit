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
  unsigned v = 0;
  auto [ptr, ec] = std::from_chars(s.data() + pos, s.data() + pos + 2, v);
  if (ec != std::errc{} || ptr != s.data() + pos + 2) {
    return false;
  }
  out = v;
  return true;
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
  auto [yptr, yec] = std::from_chars(s.data(), s.data() + 4, year);
  if (yec != std::errc{} || yptr != s.data() + 4 || !parse_two_digits(s, 5, month)
      || !parse_two_digits(s, 8, day) || !parse_two_digits(s, 11, hour)
      || !parse_two_digits(s, 14, minute) || !parse_two_digits(s, 17, second)) {
    return err(ExitCode::refused, "invalid ISO-8601 fields: " + std::string(s));
  }
  std::chrono::year_month_day ymd{std::chrono::year{year}, std::chrono::month{month},
                                  std::chrono::day{day}};
  if (!ymd.ok() || hour > 23 || minute > 59 || second > 60) {
    return err(ExitCode::refused, "out-of-range ISO-8601 date: " + std::string(s));
  }

  std::size_t idx = 19;
  std::int64_t sub_ns = 0;
  if (idx < s.size() && s[idx] == '.') {
    ++idx;
    std::int64_t scale = 100'000'000;
    while (idx < s.size() && std::isdigit(static_cast<unsigned char>(s[idx])) != 0) {
      if (scale > 0) {
        sub_ns += static_cast<std::int64_t>(s[idx] - '0') * scale;
        scale /= 10;
      }
      ++idx;
    }
  }

  std::int64_t tz_offset_s = 0;
  if (idx < s.size()) {
    if (s[idx] == 'Z' || s[idx] == 'z') {
      ++idx;
    } else if (s[idx] == '+' || s[idx] == '-') {
      int sign = (s[idx] == '+') ? 1 : -1;
      ++idx;
      unsigned tz_h = 0;
      unsigned tz_m = 0;
      if (!parse_two_digits(s, idx, tz_h)) {
        return err(ExitCode::refused, "invalid ISO-8601 tz offset: " + std::string(s));
      }
      idx += 2;
      if (idx < s.size() && s[idx] == ':') {
        ++idx;
      }
      if (!parse_two_digits(s, idx, tz_m)) {
        return err(ExitCode::refused, "invalid ISO-8601 tz offset minutes: " + std::string(s));
      }
      idx += 2;
      tz_offset_s =
        sign * (static_cast<std::int64_t>(tz_h) * 3600 + static_cast<std::int64_t>(tz_m) * 60);
    }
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
                         std::string_view worktree_slug, std::string_view first_commit_at) -> bool {
  auto since_res = parse_iso8601_utc_ns(first_commit_at);
  if (!since_res.has_value()) {
    return false;
  }
  std::int64_t const since_ns = *since_res;
  std::ifstream ifs(ledger_path);
  if (!ifs.is_open()) {
    return false;
  }
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::string line;
  while (std::getline(ifs, line)) {
    auto clean = util::trim(line);
    if (clean.empty()) {
      continue;
    }
    detail::ReviewRecord rec;
    if (glz::read<kOpts>(rec, clean)) {
      continue;
    }
    bool const same = !plan_id.empty()
                        ? (rec.plan_id.has_value() && *rec.plan_id == plan_id)
                        : (rec.worktree_slug.has_value() && *rec.worktree_slug == worktree_slug);
    std::int64_t const ts = rec.timestamp_unix_ns.value_or(0);
    if (same && is_done_outcome(rec.outcome) && ts >= since_ns) {
      return true;
    }
  }
  return false;
}

auto has_review_for_plan(std::filesystem::path const &ledger_path, std::string_view plan_id)
  -> bool {
  if (plan_id.empty()) {
    return false;
  }
  std::ifstream ifs(ledger_path);
  if (!ifs.is_open()) {
    return false;
  }
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  std::string line;
  while (std::getline(ifs, line)) {
    auto clean = util::trim(line);
    if (clean.empty()) {
      continue;
    }
    detail::ReviewRecord rec;
    if (glz::read<kOpts>(rec, clean)) {
      continue;
    }
    if (rec.plan_id.has_value() && *rec.plan_id == plan_id && is_done_outcome(rec.outcome)) {
      return true;
    }
  }
  return false;
}

} // namespace shipkit
