#pragma once

#include <algorithm>
#include <cctype>
#include <expected>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace shipkit::util {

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

[[nodiscard]] inline auto copy_entry_merge(std::filesystem::path const &src,
                                           std::filesystem::path const &dst)
  -> std::expected<void, std::string> {
  namespace fs = std::filesystem;
  auto fail = [](fs::path const &where, std::string_view what, std::error_code const &ec) {
    return std::unexpected(where.string() + ": " + std::string(what) + ": " + ec.message());
  };
  std::error_code ec;
  auto const src_st = fs::symlink_status(src, ec);
  if (ec) {
    return fail(src, "cannot inspect", ec);
  }
  auto const dst_st = fs::symlink_status(dst, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) {
    return fail(dst, "cannot inspect", ec);
  }
  ec.clear();
  bool const dst_exists = fs::exists(dst_st);

  if (fs::is_directory(src_st)) {
    // A non-directory (file or symlink, even one pointing at a directory) is replaced.
    // remove() unlinks a symlink without following it.
    if (dst_exists && !fs::is_directory(dst_st)) {
      fs::remove(dst, ec);
      if (ec) {
        return fail(dst, "cannot replace non-directory", ec);
      }
    }
    fs::create_directories(dst, ec);
    if (ec) {
      return fail(dst, "cannot create directory", ec);
    }
    for (fs::directory_iterator it(src, ec), end; !ec && it != end; it.increment(ec)) {
      if (auto sub = copy_entry_merge(it->path(), dst / it->path().filename()); !sub) {
        return sub;
      }
    }
    if (ec) {
      return fail(src, "cannot list", ec);
    }
    return {};
  }

  // A link to what it would replace: the link would remain and its content would be gone.
  if (fs::is_symlink(src_st) && dst_exists && !fs::is_symlink(dst_st)) {
    // A link that does not resolve has no content to lose.
    if (auto const target = fs::canonical(src, ec); !ec) {
      auto const replaced = fs::canonical(dst, ec);
      if (ec) {
        return fail(dst, "cannot resolve", ec);
      }
      if (is_inside(target, replaced)) {
        return std::unexpected(src.string() + ": links to the entry it would replace");
      }
    }
    ec.clear();
  }

  // Anything that is not a directory replaces whatever the destination holds. It is written beside
  // the destination first, so that a failed copy leaves the older entry alone.
  auto const tmp = dst.parent_path() / ("." + dst.filename().string() + ".shipkit-tmp");
  auto give_up = [&](fs::path const &where, std::string_view what, std::error_code const &why) {
    std::error_code ignored;
    fs::remove(tmp, ignored);
    return fail(where, what, why);
  };
  fs::remove(tmp, ec);
  if (ec) {
    return fail(tmp, "cannot remove old temporary file", ec);
  }
  if (fs::is_symlink(src_st)) {
    auto const target = fs::read_symlink(src, ec);
    if (ec) {
      return fail(src, "cannot read symlink", ec);
    }
    fs::create_symlink(target, tmp, ec);
    if (ec) {
      return give_up(dst, "cannot create symlink", ec);
    }
  } else if (fs::is_regular_file(src_st)) {
    fs::copy_file(src, tmp, ec);
    if (ec) {
      return give_up(dst, "cannot copy file", ec);
    }
  } else {
    return std::unexpected(src.string() + ": unsupported file type");
  }
  if (fs::is_directory(dst_st)) {
    fs::remove_all(dst, ec);
    if (ec) {
      return give_up(dst, "cannot replace existing entry", ec);
    }
  }
  // rename() replaces a symlink itself, never its target.
  fs::rename(tmp, dst, ec);
  if (ec) {
    return give_up(dst, "cannot replace existing entry", ec);
  }
  return {};
}

} // namespace detail

// Merge the plan tree `src` into `dst`: symlinks are recreated as symlinks (never
// dereferenced or followed out of the tree), existing destination entries are
// overwritten, and an entry whose type differs from the source is replaced. Files
// that exist only in `dst` are kept (unless a directory there is replaced by a non-directory).
// Symlink targets are copied verbatim. The error names the offending path.
// The same folder reached by two paths is refused, and so is a link to the entry it would
// replace: both would delete the files.
[[nodiscard]] inline auto copy_plan_tree(std::filesystem::path const &src,
                                         std::filesystem::path const &dst)
  -> std::expected<void, std::string> {
  std::error_code ec;
  auto const st = std::filesystem::symlink_status(src, ec);
  if (ec || !std::filesystem::is_directory(st)) {
    return std::unexpected(src.string() + ": not a plain directory");
  }
  auto const dst_st = std::filesystem::symlink_status(dst, ec);
  if (std::filesystem::is_directory(dst_st)) {
    bool const same = std::filesystem::equivalent(src, dst, ec);
    if (ec || same) {
      return std::unexpected(dst.string() + ": "
                             + (ec ? "cannot compare with the source: " + ec.message()
                                   : std::string("is the source folder itself")));
    }
  }
  return detail::copy_entry_merge(src, dst);
}

} // namespace shipkit::util
