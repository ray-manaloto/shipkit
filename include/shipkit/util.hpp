#pragma once

#include <algorithm>
#include <cctype>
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
  std::error_code ec;
  auto resolved = std::filesystem::weakly_canonical(p, ec);
  if (!ec) {
    return resolved;
  }
  auto abs = std::filesystem::absolute(p, ec);
  return ec ? p.lexically_normal() : abs.lexically_normal();
}

[[nodiscard]] inline auto is_inside(std::filesystem::path const &path,
                                    std::filesystem::path const &root) -> bool {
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

[[nodiscard]] inline auto truncate_for_error(std::string_view s, std::size_t max_len = 240)
  -> std::string {
  auto const t = trim(s);
  if (t.size() <= max_len) {
    return std::string(t);
  }
  return std::string(t.substr(0, max_len)) + "...";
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

} // namespace shipkit::util
