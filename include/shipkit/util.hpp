#pragma once

#include <stdlib.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace shipkit::util {

namespace detail {
struct CloseFile {
  void operator()(std::FILE *file) const { (void)std::fclose(file); }
};
using OpenFile = std::unique_ptr<std::FILE, CloseFile>;

// The next bytes, fewer than `part` holds only at the end of the file. Nothing after a failed read,
// which a std::ifstream of libc++ reports as the end.
[[nodiscard]] inline auto read_part(OpenFile const &file, std::span<char> part)
  -> std::optional<std::size_t> {
  auto const count = std::fread(part.data(), 1, part.size(), file.get());
  return std::ferror(file.get()) != 0 ? std::nullopt : std::optional(count);
}
} // namespace detail

// The whole file or an error, never only the part before a failed read.
[[nodiscard]] inline auto read_file(std::filesystem::path const &path)
  -> std::expected<std::string, std::string> {
  detail::OpenFile const file(std::fopen(path.c_str(), "rb"));
  std::string text;
  std::array<char, 16384> part{};
  while (file) {
    auto const count = detail::read_part(file, part);
    if (!count) {
      break;
    }
    text.append(part.data(), *count);
    if (*count < part.size()) {
      return text;
    }
  }
  return std::unexpected(path.string() + ": cannot read");
}

[[nodiscard]] inline auto trim(std::string_view sv) -> std::string_view {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
    sv.remove_suffix(1);
  }
  return sv;
}

[[nodiscard]] inline auto split_lines(std::string_view text) -> std::vector<std::string> {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start <= text.size()) {
    auto const nl = text.find('\n', start);
    if (nl == std::string_view::npos) {
      if (start < text.size()) {
        auto line = text.substr(start);
        if (!line.empty() && line.back() == '\r') {
          line.remove_suffix(1);
        }
        lines.emplace_back(line);
      }
      break;
    }
    auto line = text.substr(start, nl - start);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    lines.emplace_back(line);
    start = nl + 1;
  }
  return lines;
}

[[nodiscard]] inline auto join(std::vector<std::string> const &items, std::string_view sep)
  -> std::string {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0) {
      out.append(sep);
    }
    out.append(items[i]);
  }
  return out;
}

[[nodiscard]] inline auto normalize_path(std::filesystem::path const &p) -> std::filesystem::path {
  auto strip_trailing = [](std::filesystem::path norm) {
    while (norm.has_relative_path() && norm.filename().empty()) {
      norm = norm.parent_path();
    }
    return norm;
  };
  std::error_code ec;
  auto resolved = std::filesystem::weakly_canonical(p, ec);
  if (!ec) {
    return strip_trailing(std::move(resolved));
  }
  auto abs = std::filesystem::absolute(p, ec);
  return strip_trailing(ec ? p.lexically_normal() : abs.lexically_normal());
}

[[nodiscard]] inline auto is_inside(std::filesystem::path const &path,
                                    std::filesystem::path const &root) -> bool {
  if (path.empty() || root.empty()) {
    return false;
  }
  auto const p_norm = normalize_path(path);
  auto const r_norm = normalize_path(root);
  if (p_norm == r_norm) {
    return true;
  }
  auto it_r = r_norm.begin();
  auto it_p = p_norm.begin();
  for (; it_r != r_norm.end() && it_p != p_norm.end(); ++it_r, ++it_p) {
    if (*it_r != *it_p) {
      return false;
    }
  }
  return it_r == r_norm.end();
}

[[nodiscard]] inline auto redact_secrets(std::string_view s) -> std::string {
  std::string out;
  out.reserve(s.size());

  auto is_tok_char = [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; };
  auto is_auth_stop = [](unsigned char c) {
    return std::isspace(c) != 0 || c == '/' || c == '?' || c == '#' || c == '\'' || c == '"';
  };
  auto iequals_at = [&](std::size_t pos, std::string_view lit) {
    if (pos + lit.size() > s.size()) {
      return false;
    }
    for (std::size_t k = 0; k < lit.size(); ++k) {
      if (std::tolower(static_cast<unsigned char>(s[pos + k]))
          != std::tolower(static_cast<unsigned char>(lit[k]))) {
        return false;
      }
    }
    return true;
  };

  constexpr std::string_view kTokenPrefixes[] = {
    "github_pat_", "ghp_", "gho_", "ghu_", "ghs_", "ghr_",
  };

  std::size_t i = 0;
  while (i < s.size()) {
    // URL userinfo: scheme://userinfo@host
    if (s.substr(i).starts_with("://")) {
      out.append("://");
      i += 3;
      std::size_t end = i;
      std::size_t at_pos = std::string_view::npos;
      while (end < s.size() && !is_auth_stop(static_cast<unsigned char>(s[end]))) {
        if (s[end] == '@') {
          at_pos = end;
        }
        ++end;
      }
      if (at_pos != std::string_view::npos && at_pos > i) {
        out.append("<redacted>@");
        i = at_pos + 1;
      }
      continue;
    }

    // Authorization: header values
    if (iequals_at(i, "authorization:")) {
      out.append("Authorization: <redacted>");
      i += std::string_view("authorization:").size();
      while (i < s.size() && s[i] != '\n' && s[i] != '\r') {
        ++i;
      }
      continue;
    }

    // Bearer <token>
    if (iequals_at(i, "bearer ")
        && (i == 0 || std::isspace(static_cast<unsigned char>(s[i - 1])) != 0 || s[i - 1] == ':')) {
      out.append("Bearer <redacted>");
      i += std::string_view("bearer ").size();
      while (i < s.size() && s[i] == ' ') {
        ++i;
      }
      while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) == 0 && s[i] != '"'
             && s[i] != '\'') {
        ++i;
      }
      continue;
    }

    // GitHub PAT prefixes
    bool matched_prefix = false;
    for (auto prefix : kTokenPrefixes) {
      if (s.substr(i).starts_with(prefix) && i + prefix.size() < s.size()
          && is_tok_char(static_cast<unsigned char>(s[i + prefix.size()]))) {
        out.append("<redacted>");
        i += prefix.size();
        while (i < s.size() && is_tok_char(static_cast<unsigned char>(s[i]))) {
          ++i;
        }
        matched_prefix = true;
        break;
      }
    }
    if (matched_prefix) {
      continue;
    }

    out.push_back(s[i]);
    ++i;
  }
  return out;
}

[[nodiscard]] inline auto truncate_for_error(std::string_view s, std::size_t max_len = 240)
  -> std::string {
  auto const safe = redact_secrets(s);
  auto const t = trim(safe);
  if (t.size() <= max_len) {
    return std::string(t);
  }
  return std::string(t.substr(0, max_len)) + "...";
}

[[nodiscard]] inline auto is_safe_single_name(std::string_view name) -> bool {
  if (name.empty() || name == "." || name == "..") {
    return false;
  }
  for (char ch : name) {
    auto uc = static_cast<unsigned char>(ch);
    if (ch == '/' || ch == '\\' || uc < 0x20 || uc == 0x7f) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] inline auto is_valid_slug(std::string_view slug) -> bool {
  if (slug.empty()) {
    return false;
  }
  auto is_alnum_lower = [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
  };
  if (!is_alnum_lower(static_cast<unsigned char>(slug.front()))) {
    return false;
  }
  for (char ch : slug) {
    auto const c = static_cast<unsigned char>(ch);
    if (!is_alnum_lower(c) && ch != '-' && ch != '_') {
      return false;
    }
  }
  return true;
}

[[nodiscard]] inline auto getenv_opt(char const *name) -> std::optional<std::string> {
  if (name == nullptr) {
    return std::nullopt;
  }
  if (char const *v = std::getenv(name); v != nullptr && *v != '\0') {
    return std::string(v);
  }
  return std::nullopt;
}

namespace detail {

[[nodiscard]] inline auto plan_error(std::filesystem::path const &where, std::string_view what,
                                     std::error_code const &ec) -> std::unexpected<std::string> {
  return std::unexpected(where.string() + ": " + std::string(what) + ": " + ec.message());
}

[[nodiscard]] inline auto list_plan_names(std::filesystem::path const &dir)
  -> std::expected<std::set<std::filesystem::path>, std::string> {
  std::set<std::filesystem::path> names;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    names.insert(it->path().filename());
  }
  if (ec) {
    return plan_error(dir, "cannot list", ec);
  }
  return names;
}

[[nodiscard]] inline auto same_file_bytes(std::filesystem::path const &a,
                                          std::filesystem::path const &b)
  -> std::expected<bool, std::string> {
  std::error_code ec;
  auto const size = std::filesystem::file_size(a, ec);
  if (ec) {
    return plan_error(a, "cannot read", ec);
  }
  auto const size_b = std::filesystem::file_size(b, ec);
  if (ec) {
    return plan_error(b, "cannot read", ec);
  }
  if (size != size_b) {
    return false;
  }
  OpenFile const in_a(std::fopen(a.c_str(), "rb"));
  OpenFile const in_b(std::fopen(b.c_str(), "rb"));
  if (!in_a || !in_b) {
    return std::unexpected((in_a ? b : a).string() + ": cannot read");
  }
  std::array<char, 16384> part_a{};
  std::array<char, 16384> part_b{};
  for (std::uintmax_t total = 0;;) {
    auto const count = read_part(in_a, part_a);
    auto const count_b = read_part(in_b, part_b);
    if (!count || !count_b) {
      return std::unexpected((count ? b : a).string() + ": cannot read");
    }
    if (!std::ranges::equal(std::span(part_a).first(*count), std::span(part_b).first(*count_b))) {
      return false;
    }
    total += *count;
    if (*count == part_a.size()) {
      continue;
    }
    if (total != size) {
      return std::unexpected(a.string() + ": changed while it was read");
    }
    return true;
  }
}

// The same names, kinds, bytes and link targets on both sides, and nothing more on either. Times
// and permissions do not count. The error names the first entry that differs.
[[nodiscard]] inline auto compare_plan_entry(std::filesystem::path const &src,
                                             std::filesystem::path const &dst)
  -> std::expected<void, std::string> {
  namespace fs = std::filesystem;
  std::error_code ec;
  auto const type = fs::symlink_status(src, ec).type();
  if (ec) {
    return plan_error(src, "cannot inspect", ec);
  }
  auto const dst_type = fs::symlink_status(dst, ec).type();
  if (ec) {
    return plan_error(dst, "cannot inspect", ec);
  }
  auto const differs = std::unexpected(dst.string() + ": differs from " + src.string());
  if (type != dst_type) {
    return differs;
  }
  if (type == fs::file_type::symlink) {
    auto const target = fs::read_symlink(src, ec);
    if (ec) {
      return plan_error(src, "cannot read symlink", ec);
    }
    auto const dst_target = fs::read_symlink(dst, ec);
    if (ec) {
      return plan_error(dst, "cannot read symlink", ec);
    }
    if (target.native() != dst_target.native()) {
      return differs;
    }
    return {};
  }
  if (type == fs::file_type::regular) {
    auto const same = same_file_bytes(src, dst);
    if (!same) {
      return std::unexpected(same.error());
    }
    if (!*same) {
      return differs;
    }
    return {};
  }
  if (type != fs::file_type::directory) {
    return std::unexpected(src.string() + ": unsupported file type");
  }
  auto const names = list_plan_names(src);
  if (!names) {
    return std::unexpected(names.error());
  }
  auto const dst_names = list_plan_names(dst);
  if (!dst_names) {
    return std::unexpected(dst_names.error());
  }
  for (auto const &name : *dst_names) {
    if (!names->contains(name)) {
      return std::unexpected((dst / name).string() + ": is missing in " + src.string());
    }
  }
  for (auto const &name : *names) {
    if (!dst_names->contains(name)) {
      return std::unexpected((src / name).string() + ": is missing in " + dst.string());
    }
    if (auto same = compare_plan_entry(src / name, dst / name); !same) {
      return same;
    }
  }
  return {};
}

// `dst` must not exist. Links are copied as links and never followed.
[[nodiscard]] inline auto copy_plan_entry(std::filesystem::path const &src,
                                          std::filesystem::path const &dst)
  -> std::expected<void, std::string> {
  namespace fs = std::filesystem;
  std::error_code ec;
  auto const status = fs::symlink_status(src, ec);
  auto const type = status.type();
  if (ec) {
    return plan_error(src, "cannot inspect", ec);
  }
  if (type == fs::file_type::directory) {
    fs::create_directory(dst, ec);
    if (!ec) {
      // A private folder stays private. The owner has to be able to fill it.
      fs::permissions(dst, status.permissions() | fs::perms::owner_all, ec);
    }
    if (ec) {
      return plan_error(dst, "cannot create directory", ec);
    }
    auto const names = list_plan_names(src);
    if (!names) {
      return std::unexpected(names.error());
    }
    for (auto const &name : *names) {
      if (auto copied = copy_plan_entry(src / name, dst / name); !copied) {
        return copied;
      }
    }
    return {};
  }
  if (type == fs::file_type::symlink) {
    auto const target = fs::read_symlink(src, ec);
    if (ec) {
      return plan_error(src, "cannot read symlink", ec);
    }
    fs::create_symlink(target, dst, ec);
  } else if (type == fs::file_type::regular) {
    fs::copy_file(src, dst, ec);
  } else {
    return std::unexpected(src.string() + ": unsupported file type");
  }
  if (ec) {
    return plan_error(src, "cannot copy", ec);
  }
  return {};
}

// False when nothing has the name `dst`, true when it holds the same plan already. Anything else is
// an error, because a saved plan is never changed.
[[nodiscard]] inline auto plan_is_saved(std::filesystem::path const &src,
                                        std::filesystem::path const &dst)
  -> std::expected<bool, std::string> {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (!fs::is_directory(fs::symlink_status(src, ec))) {
    return std::unexpected(src.string() + ": not a plain directory");
  }
  auto const there = fs::symlink_status(dst, ec);
  if (there.type() == fs::file_type::not_found) {
    return false;
  }
  if (ec) {
    return plan_error(dst, "cannot inspect", ec);
  }
  if (fs::is_directory(there)) {
    bool const same_folder = fs::equivalent(src, dst, ec);
    if (ec) {
      return plan_error(dst, "cannot compare with the source", ec);
    }
    if (same_folder) {
      return std::unexpected(dst.string() + ": is the source folder itself");
    }
  }
  if (auto same = compare_plan_entry(src, dst); !same) {
    return std::unexpected(
      same.error() + ". Nothing was overwritten. Compare " + src.string() + " with " + dst.string()
      + ", keep what you need, then make both the same or move the second away");
  }
  return true;
}

// A new folder of our own in `parent`, which is created when it is missing. Both go away again,
// `parent` only if it was created here and is empty.
class StagingFolder {
public:
  explicit StagingFolder(std::filesystem::path parent) : parent_(std::move(parent)) {
    std::error_code ec;
    new_parent_ = std::filesystem::create_directory(parent_, ec);
    if (ec) {
      ready_ = plan_error(parent_, "cannot create directory", ec);
      return;
    }
    std::string name = (parent_ / ".shipkit-save-XXXXXX").string();
    if (::mkdtemp(name.data()) == nullptr) {
      ready_ = plan_error(parent_, "cannot create a folder in it",
                          std::error_code(errno, std::generic_category()));
      return;
    }
    path_ = name;
  }
  StagingFolder(StagingFolder const &) = delete;
  auto operator=(StagingFolder const &) -> StagingFolder & = delete;
  ~StagingFolder() {
    std::error_code ignored;
    if (!path_.empty()) {
      std::filesystem::remove_all(path_, ignored);
    }
    if (new_parent_) {
      std::filesystem::remove(parent_, ignored); // Only when it is empty.
    }
  }
  [[nodiscard]] auto ready() const -> std::expected<void, std::string> const & { return ready_; }
  [[nodiscard]] auto path() const -> std::filesystem::path const & { return path_; }

private:
  std::filesystem::path parent_;
  std::filesystem::path path_;
  bool new_parent_ = false;
  std::expected<void, std::string> ready_;
};

} // namespace detail

// Save the plan folder `src` as `dst`. Nothing that exists is ever changed: a missing `dst` is
// created, an identical one is left alone and anything else is refused. The copy is made in a
// folder of its own beside `dst` and renamed when it is complete, so that a copy that breaks off
// never looks like a saved plan. A killed run can leave such a `.shipkit-save-*` folder behind. It
// does not disturb a later run. Call check_plan_save first when `src` is removed afterwards.
[[nodiscard]] inline auto copy_plan_tree(std::filesystem::path const &src,
                                         std::filesystem::path const &dst)
  -> std::expected<void, std::string> {
  namespace fs = std::filesystem;
  auto const saved = detail::plan_is_saved(src, dst);
  if (!saved) {
    return std::unexpected(saved.error());
  }
  if (*saved) {
    return {};
  }
  detail::StagingFolder const stage(dst.parent_path());
  if (!stage.ready()) {
    return stage.ready();
  }
  auto const copy = stage.path() / "plan";
  if (auto copied = detail::copy_plan_entry(src, copy); !copied) {
    return copied;
  }
  if (auto same = detail::compare_plan_entry(src, copy); !same) {
    return same;
  }
  // A destination that appeared meanwhile stays: rename() refuses a file, a link and a folder
  // that holds anything.
  std::error_code ec;
  fs::rename(copy, dst, ec);
  if (ec) {
    return detail::plan_error(dst, "cannot save the copy", ec);
  }
  return {};
}

// Whether every entry of a plan can be saved: files that can be read, folders and links. Links are
// saved as links, so every link must work from inside its own plan folder alone: it is relative,
// never climbs above that folder and leads nowhere else, also not on the way through another link.
// A link that leads nowhere may stay.
[[nodiscard]] inline auto check_plan_entries(std::filesystem::path const &plan)
  -> std::expected<void, std::string> {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (!fs::is_directory(fs::symlink_status(plan, ec))) {
    return std::unexpected(plan.string() + ": not a plain directory");
  }
  auto const real_plan = fs::canonical(plan, ec);
  if (ec) {
    return std::unexpected(plan.string() + ": cannot resolve: " + ec.message());
  }
  for (fs::recursive_directory_iterator it(plan, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code link_ec;
    auto const type = it->symlink_status(link_ec).type();
    if (link_ec) {
      return std::unexpected(it->path().string() + ": cannot inspect: " + link_ec.message());
    }
    if (type == fs::file_type::directory) {
      continue;
    }
    if (type == fs::file_type::regular) {
      if (!std::ifstream(it->path()).is_open()) {
        return std::unexpected(it->path().string() + ": cannot read");
      }
      continue;
    }
    if (type != fs::file_type::symlink) {
      return std::unexpected(it->path().string() + ": unsupported file type");
    }
    auto const link = fs::read_symlink(it->path(), link_ec);
    if (link_ec) {
      return std::unexpected(it->path().string() + ": cannot read symlink: " + link_ec.message());
    }
    auto refuse = [&](fs::path const &where) {
      return std::unexpected(it->path().string() + ": links to " + where.string()
                             + ", outside its plan folder");
    };
    if (!link.is_relative()) {
      return refuse(link);
    }
    int depth = it.depth(); // Folders between the plan and the link.
    auto at = it->path().parent_path();
    bool exists = true;
    for (auto const &part : link) {
      if (part.empty() || part == ".") {
        continue;
      }
      depth += part == ".." ? -1 : 1;
      if (depth < 0) {
        return refuse(link);
      }
      if (!exists) {
        continue;
      }
      at /= part;
      auto const real = fs::canonical(at, link_ec);
      if (!link_ec) {
        if (!is_inside(real, real_plan)) {
          return refuse(real);
        }
      } else if (link_ec == std::errc::no_such_file_or_directory
                 || link_ec == std::errc::not_a_directory
                 || link_ec == std::errc::too_many_symbolic_link_levels) {
        exists = false;
      } else {
        return std::unexpected(it->path().string() + ": cannot resolve: " + link_ec.message());
      }
    }
  }
  if (ec) {
    return std::unexpected(plan.string() + ": cannot list: " + ec.message());
  }
  return {};
}

// Whether `plan` can be saved as `dst` before its worktree is removed. Changes nothing, so check
// every plan of a worktree before the first one is copied.
[[nodiscard]] inline auto check_plan_save(std::filesystem::path const &plan,
                                          std::filesystem::path const &dst,
                                          std::filesystem::path const &worktree)
  -> std::expected<void, std::string> {
  if (auto entries = check_plan_entries(plan); !entries) {
    return entries;
  }
  std::error_code ec;
  auto const removed = std::filesystem::canonical(worktree, ec);
  if (ec) {
    return detail::plan_error(worktree, "cannot resolve", ec);
  }
  auto const target = std::filesystem::weakly_canonical(dst.parent_path(), ec);
  if (ec) {
    return detail::plan_error(dst.parent_path(), "cannot resolve", ec);
  }
  if (is_inside(target, removed)) {
    return std::unexpected(dst.string() + ": lies in the worktree that would be removed");
  }
  if (auto saved = detail::plan_is_saved(plan, dst); !saved) {
    return std::unexpected(saved.error());
  }
  return {};
}

// The plan folders of a worktree, sorted. Nothing else in `.planning` would be saved, so any other
// entry is an error, with two exceptions: `.active_plan`, which the planning tool writes as a
// pointer to a plan, and what is in `tracked`, the unchanged files that Git holds, relative to the
// worktree. Without `tracked` those are errors too, because the commits of the worktree may go.
[[nodiscard]] inline auto list_plans(std::filesystem::path const &worktree,
                                     std::optional<std::set<std::string>> const &tracked)
  -> std::expected<std::vector<std::filesystem::path>, std::string> {
  namespace fs = std::filesystem;
  std::vector<fs::path> plans;
  auto const planning = worktree / ".planning";
  std::error_code ec;
  auto const type = fs::symlink_status(planning, ec).type();
  if (type == fs::file_type::not_found) {
    return plans;
  }
  if (ec) {
    return detail::plan_error(planning, "cannot inspect", ec);
  }
  auto may_go = [&](std::string const &name) { return tracked && tracked->contains(name); };
  auto refuse = [&](std::string const &what, std::string const &it) {
    return std::unexpected(
      what + (tracked ? "" : ". Commit that if Git tracks " + it + ", and run this again"));
  };
  if (type == fs::file_type::symlink) {
    return refuse(planning.string()
                    + ": is a link. Remove it, or replace it with a folder that holds the plans of "
                      "this worktree",
                  "it");
  }
  auto refuse_loose = [&](std::string const &what, std::string const &it) {
    return refuse(what + " and would be deleted with the worktree. Move " + it
                    + " into a plan folder or out of the worktree",
                  it);
  };
  if (type != fs::file_type::directory) {
    if (may_go(".planning")) {
      return plans;
    }
    return refuse_loose(planning.string() + ": is not a folder", "it");
  }
  std::vector<std::string> loose;
  for (fs::directory_iterator it(planning, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code entry_ec;
    auto const entry = it->symlink_status(entry_ec).type();
    if (entry_ec) {
      return detail::plan_error(it->path(), "cannot inspect", entry_ec);
    }
    auto const name = it->path().filename().string();
    if (entry == fs::file_type::directory) {
      plans.push_back(it->path());
    } else if (name != ".active_plan" && !may_go(".planning/" + name)) {
      loose.push_back(it->path().string());
    }
  }
  if (ec) {
    return detail::plan_error(planning, "cannot list", ec);
  }
  if (!loose.empty()) {
    std::ranges::sort(loose);
    bool const one = loose.size() == 1;
    return refuse_loose(join(loose, ", ")
                          + (one ? ": is not a plan folder" : ": are not plan folders"),
                        one ? "it" : "them");
  }
  std::ranges::sort(plans);
  return plans;
}

// Whether every plan of `worktree` can be saved in `archive`. Leaves nothing behind, but when a
// plan has to be copied, it tries whether `archive` can be written.
[[nodiscard]] inline auto check_plans(std::filesystem::path const &worktree,
                                      std::filesystem::path const &archive,
                                      std::optional<std::set<std::string>> const &tracked)
  -> std::expected<std::vector<std::filesystem::path>, std::string> {
  auto plans = list_plans(worktree, tracked);
  if (!plans) {
    return plans;
  }
  bool copies = false;
  for (auto const &plan : *plans) {
    auto const dst = archive / plan.filename();
    if (auto check = check_plan_save(plan, dst, worktree); !check) {
      return std::unexpected(check.error());
    }
    std::error_code ec;
    copies =
      copies
      || std::filesystem::symlink_status(dst, ec).type() == std::filesystem::file_type::not_found;
  }
  if (copies) {
    detail::StagingFolder const attempt(archive);
    if (!attempt.ready()) {
      return std::unexpected(attempt.ready().error());
    }
  }
  return plans;
}

// Save every plan of `worktree` in `archive`, after all of them were checked. `saved` receives each
// folder that `archive` holds then, also when a later one fails.
[[nodiscard]] inline auto save_plans(std::filesystem::path const &worktree,
                                     std::filesystem::path const &archive,
                                     std::optional<std::set<std::string>> const &tracked,
                                     std::vector<std::filesystem::path> &saved)
  -> std::expected<void, std::string> {
  auto const plans = check_plans(worktree, archive, tracked);
  if (!plans) {
    return std::unexpected(plans.error());
  }
  for (auto const &plan : *plans) {
    auto dst = archive / plan.filename();
    if (auto copied = copy_plan_tree(plan, dst); !copied) {
      return copied;
    }
    saved.push_back(std::move(dst));
  }
  return {};
}

// Whether `archive` holds every plan of `worktree` as it is now.
[[nodiscard]] inline auto plans_are_saved(std::filesystem::path const &worktree,
                                          std::filesystem::path const &archive,
                                          std::optional<std::set<std::string>> const &tracked)
  -> std::expected<void, std::string> {
  auto const plans = list_plans(worktree, tracked);
  if (!plans) {
    return std::unexpected(plans.error());
  }
  for (auto const &plan : *plans) {
    auto const saved = detail::plan_is_saved(plan, archive / plan.filename());
    if (!saved) {
      return std::unexpected(saved.error());
    }
    if (!*saved) {
      return std::unexpected(plan.string() + ": appeared while the plans were saved");
    }
  }
  return {};
}

} // namespace shipkit::util
