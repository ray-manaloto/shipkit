#include "shipkit/config.hpp"

#include <charconv>
#include <fstream>
#include <glaze/glaze.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "shipkit/util.hpp"

namespace shipkit {
namespace detail {

struct MiseTaskEntry {
  std::string name;
  std::string source;
};

} // namespace detail

namespace {

auto strip_toml_comment(std::string_view line) -> std::string_view {
  bool in_double = false;
  bool in_single = false;
  bool escaped = false;
  for (std::size_t i = 0; i < line.size(); ++i) {
    char ch = line[i];
    if (in_double) {
      if (escaped) {
        escaped = false;
      } else if (ch == '\\') {
        escaped = true;
      } else if (ch == '"') {
        in_double = false;
      }
    } else if (in_single) {
      if (ch == '\'') {
        in_single = false;
      }
    } else {
      if (ch == '"') {
        in_double = true;
      } else if (ch == '\'') {
        in_single = true;
      } else if (ch == '#') {
        return line.substr(0, i);
      }
    }
  }
  return line;
}

auto parse_toml_string(std::string_view raw) -> std::optional<std::string> {
  auto s = util::trim(raw);
  if (s.size() < 2) {
    return std::nullopt;
  }
  if (s.front() == '\'' && s.back() == '\'') {
    auto inner = s.substr(1, s.size() - 2);
    if (inner.find('\'') != std::string_view::npos) {
      return std::nullopt;
    }
    return std::string(inner);
  }
  if (s.front() == '"' && s.back() == '"') {
    std::string out;
    bool escaped = false;
    for (std::size_t i = 1; i + 1 < s.size(); ++i) {
      char ch = s[i];
      if (escaped) {
        switch (ch) {
        case '\\':
        case '"':
          out.push_back(ch);
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        default:
          return std::nullopt;
        }
        escaped = false;
      } else if (ch == '\\') {
        escaped = true;
      } else if (ch == '"') {
        return std::nullopt;
      } else {
        out.push_back(ch);
      }
    }
    if (escaped) {
      return std::nullopt;
    }
    return out;
  }
  return std::nullopt;
}

auto array_brackets_balanced(std::string_view buf) -> bool {
  int depth = 0;
  bool in_double = false;
  bool in_single = false;
  bool escaped = false;
  for (char ch : buf) {
    if (in_double) {
      if (escaped) {
        escaped = false;
      } else if (ch == '\\') {
        escaped = true;
      } else if (ch == '"') {
        in_double = false;
      }
    } else if (in_single) {
      if (ch == '\'') {
        in_single = false;
      }
    } else {
      if (ch == '"') {
        in_double = true;
      } else if (ch == '\'') {
        in_single = true;
      } else if (ch == '[') {
        ++depth;
      } else if (ch == ']') {
        --depth;
        if (depth <= 0) {
          return true;
        }
      }
    }
  }
  return false;
}

auto parse_toml_string_array(std::string_view raw) -> std::optional<std::vector<std::string>> {
  auto s = util::trim(raw);
  if (s.size() < 2 || s.front() != '[' || s.back() != ']') {
    return std::nullopt;
  }
  std::string_view inner = s.substr(1, s.size() - 2);
  std::vector<std::string> items;
  std::size_t i = 0;
  while (i < inner.size()) {
    while (i < inner.size()
           && (std::isspace(static_cast<unsigned char>(inner[i])) != 0 || inner[i] == ',')) {
      ++i;
    }
    if (i >= inner.size()) {
      break;
    }
    char quote = inner[i];
    if (quote != '"' && quote != '\'') {
      return std::nullopt;
    }
    std::size_t start = i++;
    bool escaped = false;
    while (i < inner.size()) {
      char ch = inner[i];
      if (quote == '"' && escaped) {
        escaped = false;
      } else if (quote == '"' && ch == '\\') {
        escaped = true;
      } else if (ch == quote) {
        break;
      }
      ++i;
    }
    if (i >= inner.size()) {
      return std::nullopt;
    }
    auto parsed = parse_toml_string(inner.substr(start, i - start + 1));
    if (!parsed.has_value()) {
      return std::nullopt;
    }
    if (!parsed->empty()) {
      items.push_back(std::move(*parsed));
    }
    ++i;
    while (i < inner.size() && std::isspace(static_cast<unsigned char>(inner[i])) != 0) {
      ++i;
    }
    if (i < inner.size() && inner[i] != ',') {
      return std::nullopt;
    }
  }
  return items;
}

auto read_file_text(std::filesystem::path const &p) -> std::optional<std::string> {
  std::ifstream ifs(p, std::ios::binary);
  if (!ifs.is_open()) {
    return std::nullopt;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

} // namespace

auto split_declared_checks(std::string_view raw) -> std::vector<std::string> {
  std::vector<std::string> out;
  char sep = (raw.find('\n') != std::string_view::npos) ? '\n' : ',';
  std::size_t start = 0;
  while (start <= raw.size()) {
    auto pos = raw.find(sep, start);
    auto tok = (pos == std::string_view::npos) ? raw.substr(start) : raw.substr(start, pos - start);
    auto trimmed = util::trim(tok);
    if (!trimmed.empty()) {
      out.emplace_back(trimmed);
    }
    if (pos == std::string_view::npos) {
      break;
    }
    start = pos + 1;
  }
  return out;
}

auto load_repo_config(std::filesystem::path const &repo_root) -> Result<ShipConfig> {
  ShipConfig cfg;
  auto const path = repo_root / ".shipkit.toml";
  std::error_code fs_ec;
  auto sym_st = std::filesystem::symlink_status(path, fs_ec);
  if (sym_st.type() == std::filesystem::file_type::not_found) {
    return cfg;
  }
  if (fs_ec) {
    return err(ExitCode::refused, "cannot inspect " + path.string() + ": " + fs_ec.message());
  }
  auto tgt_st = std::filesystem::status(path, fs_ec);
  if (fs_ec || !std::filesystem::is_regular_file(tgt_st)) {
    return err(ExitCode::refused, path.string() + " is not a readable regular file");
  }
  auto raw = read_file_text(path);
  if (!raw.has_value()) {
    return err(ExitCode::refused, "cannot read " + path.string());
  }

  auto lines = util::split_lines(*raw);
  std::string section;
  for (std::size_t idx = 0; idx < lines.size(); ++idx) {
    auto clean = util::trim(strip_toml_comment(lines[idx]));
    if (clean.empty()) {
      continue;
    }
    if (clean.front() == '[' && clean.back() == ']') {
      section = std::string(util::trim(clean.substr(1, clean.size() - 2)));
      if (section != "ship" && section != "hooks" && section != "worktree") {
        return err(ExitCode::refused, path.string() + ":" + std::to_string(idx + 1)
                                        + ": unknown section [" + section + "]");
      }
      continue;
    }
    auto eq = clean.find('=');
    if (eq == std::string_view::npos) {
      return err(ExitCode::refused,
                 path.string() + ":" + std::to_string(idx + 1) + ": expected key = value");
    }
    auto key = util::trim(clean.substr(0, eq));
    std::string val_buf{util::trim(clean.substr(eq + 1))};
    if (!val_buf.empty() && val_buf.front() == '[') {
      while (!array_brackets_balanced(val_buf) && idx + 1 < lines.size()) {
        ++idx;
        val_buf.push_back(' ');
        val_buf.append(util::trim(strip_toml_comment(lines[idx])));
      }
    }

    if (section == "ship") {
      if (key == "required_checks") {
        auto arr = parse_toml_string_array(val_buf);
        if (!arr.has_value()) {
          return err(ExitCode::refused,
                     path.string()
                       + ": required_checks must be an array of check names, separated by commas");
        }
        cfg.required_checks = std::move(*arr);
      } else if (key == "allow_skipped_checks") {
        auto names = parse_toml_string_array(val_buf);
        if (!names.has_value() && val_buf != "true" && val_buf != "false") {
          return err(ExitCode::refused,
                     path.string()
                       + ": allow_skipped_checks must be true, false or an array of check names, "
                         "separated by commas");
        }
        cfg.allow_skipped_checks = val_buf == "true";
        cfg.allowed_skips = std::move(names).value_or(std::vector<std::string>{});
      } else if (key == "author_email") {
        auto s = parse_toml_string(val_buf);
        if (!s.has_value()) {
          return err(ExitCode::refused, path.string() + ": invalid string for author_email");
        }
        cfg.author_email = std::move(*s);
      } else if (key == "base_branch") {
        auto s = parse_toml_string(val_buf);
        if (!s.has_value()) {
          return err(ExitCode::refused, path.string() + ": invalid string for base_branch");
        }
        cfg.base_branch = std::move(*s);
      } else if (key == "wait_timeout") {
        auto s = parse_toml_string(val_buf);
        if (!s.has_value()) {
          return err(ExitCode::refused, path.string() + ": invalid string for wait_timeout");
        }
        cfg.wait_timeout = std::move(*s);
      } else if (key == "max_waits") {
        int n = 0;
        auto [ptr, ec] = std::from_chars(val_buf.data(), val_buf.data() + val_buf.size(), n);
        if (ec != std::errc{} || ptr != val_buf.data() + val_buf.size() || n < 0) {
          return err(ExitCode::refused, path.string() + ": invalid integer for max_waits");
        }
        cfg.max_waits = n;
      } else {
        return err(ExitCode::refused, path.string() + ":" + std::to_string(idx + 1)
                                        + ": unknown key [ship]." + std::string(key));
      }
    } else if (section == "worktree") {
      if (key != "root") {
        return err(ExitCode::refused, path.string() + ":" + std::to_string(idx + 1)
                                        + ": unknown key [worktree]." + std::string(key));
      }
      auto s = parse_toml_string(val_buf);
      if (!s.has_value()) {
        return err(ExitCode::refused, path.string() + ": invalid string for worktree.root");
      }
      cfg.worktree_root = std::move(*s);
    } else if (section == "hooks") {
      auto s = parse_toml_string(val_buf);
      if (!s.has_value()) {
        return err(ExitCode::refused,
                   path.string() + ": invalid string for hooks." + std::string(key));
      }
      if (key == "ship_gates") {
        cfg.ship_gates_hook = std::move(*s);
      } else if (key == "land_post") {
        cfg.land_post_hook = std::move(*s);
      } else if (key == "worktree_post") {
        cfg.worktree_post_hook = std::move(*s);
      } else {
        return err(ExitCode::refused, path.string() + ":" + std::to_string(idx + 1)
                                        + ": unknown key [hooks]." + std::string(key));
      }
    } else {
      return err(ExitCode::refused, path.string() + ":" + std::to_string(idx + 1)
                                      + ": top-level key outside [ship], [hooks] or [worktree]");
    }
  }
  return cfg;
}

auto discover_mise_hook(ProcessRunner &runner, std::filesystem::path const &repo_root,
                        std::vector<std::string_view> const &candidates)
  -> std::optional<std::string> {
  if (!runner.find_in_path("mise").has_value()) {
    return std::nullopt;
  }
  ProcessSpec spec;
  spec.argv = {"mise", "tasks", "ls", "--local", "--json"};
  spec.cwd = repo_root;
  spec.unset_env = {"MISE_PROJECT_ROOT", "MISE_CONFIG_ROOT"};
  spec.timeout = std::chrono::seconds{15};
  auto res = runner.run(spec);
  if (res.exit_code != 0) {
    return std::nullopt;
  }
  std::vector<detail::MiseTaskEntry> tasks;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  if (glz::read<kOpts>(tasks, res.stdout_str)) {
    return std::nullopt;
  }
  auto const root_norm = util::normalize_path(repo_root);
  for (auto cand : candidates) {
    for (auto const &t : tasks) {
      if (t.name != cand || t.source.empty()) {
        continue;
      }
      std::filesystem::path src_path{t.source};
      if (src_path.is_relative()) {
        src_path = repo_root / src_path;
      }
      if (!util::is_inside(src_path, root_norm)) {
        continue;
      }
      return "mise run -q " + std::string(cand);
    }
  }
  return std::nullopt;
}

auto read_mise_local_plan_id(std::filesystem::path const &worktree_root) -> std::string {
  auto raw = read_file_text(worktree_root / "mise.local.toml");
  if (!raw.has_value()) {
    return "";
  }
  std::string section;
  for (auto const &line : util::split_lines(*raw)) {
    auto clean = util::trim(strip_toml_comment(line));
    if (clean.empty()) {
      continue;
    }
    if (clean.front() == '[' && clean.back() == ']') {
      section = std::string(util::trim(clean.substr(1, clean.size() - 2)));
      continue;
    }
    if (!section.empty() && section != "env") {
      continue;
    }
    auto eq = clean.find('=');
    if (eq == std::string_view::npos) {
      continue;
    }
    if (util::trim(clean.substr(0, eq)) == "PLAN_ID") {
      if (auto val = parse_toml_string(clean.substr(eq + 1)); val.has_value()) {
        return *val;
      }
    }
  }
  return "";
}

} // namespace shipkit
