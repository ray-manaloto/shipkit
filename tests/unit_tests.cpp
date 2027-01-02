#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

#include <algorithm>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <glaze/glaze.hpp>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "shipkit/config.hpp"
#include "shipkit/git.hpp"
#include "shipkit/github.hpp"
#include "shipkit/herdr_tidy.hpp"
#include "shipkit/learn.hpp"
#include "shipkit/pr_land.hpp"
#include "shipkit/pr_merged.hpp"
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

// Every entry below `root` with its kind and its bytes or link target.
auto snapshot(std::filesystem::path const &root) -> std::map<std::string, std::string> {
  namespace fs = std::filesystem;
  std::map<std::string, std::string> entries;
  if (!fs::is_directory(fs::symlink_status(root))) {
    return entries;
  }
  for (auto const &entry : fs::recursive_directory_iterator(root)) {
    std::string text = "other";
    if (entry.is_symlink()) {
      text = "link " + fs::read_symlink(entry.path()).string();
    } else if (entry.is_directory()) {
      text = "folder";
    } else if (entry.is_regular_file()) {
      std::ifstream in(entry.path(), std::ios::binary);
      text = "file "
             + std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    entries[entry.path().lexically_relative(root).string()] = text;
  }
  return entries;
}

void write_script(std::filesystem::path const &p, std::string_view body) {
  write_file(p, std::string("#!/bin/sh\n") + std::string(body));
  std::filesystem::permissions(p, std::filesystem::perms::owner_all);
}

class MockRunner final : public shipkit::ProcessRunner {
public:
  using Handler = std::function<shipkit::ProcessResult(shipkit::ProcessSpec const &)>;

  Handler handler;
  std::vector<std::string> tools_on_path{"git", "gh", "shipkit-land-gh", "hc", "sh", "hk"};
  std::vector<std::vector<std::string>> recorded;
  shipkit::SystemProcessRunner real;
  // When set, time stands still except for the pauses the code under test asks for.
  std::optional<std::chrono::steady_clock::time_point> fake_now;
  std::function<void()> on_pause; // Runs before each pause.

  auto now() const -> std::chrono::steady_clock::time_point override {
    return fake_now.has_value() ? *fake_now : shipkit::ProcessRunner::now();
  }

  void pause_until(std::chrono::steady_clock::time_point until) override {
    if (on_pause) {
      on_pause();
    }
    if (fake_now.has_value()) {
      fake_now = std::max(*fake_now, until);
    } else {
      shipkit::ProcessRunner::pause_until(until);
    }
  }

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
    return std::nullopt;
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

// A merge that waits for its commit. The tree is clean, and only the merge knows the stashed change.
auto merge_with_stash(shipkit::ProcessRunner &runner, std::filesystem::path const &worktree,
                      std::string const &file, std::string const &other) -> std::string {
  write_file(worktree / file, "stashed\n");
  (void)git_cmd(runner, worktree,
                {"merge", "-q", "--autostash", "--no-commit", "--no-ff", "-s", "ours", other});
  expect(git_cmd(runner, worktree, {"status", "--porcelain"}).empty());
  return git_cmd(runner, worktree, {"rev-parse", "MERGE_AUTOSTASH"});
}

auto merged_pr_response(shipkit::SystemProcessRunner &real_runner,
                        shipkit::ProcessSpec const &request, std::string const &head,
                        std::string const &merged_sha) -> shipkit::ProcessResult {
  auto spec = request;
  if (spec.argv.front() == "shipkit-land-gh") {
    spec.argv.front() = "gh";
  } else {
    expect(spec.argv.front() != "gh");
  }
  if (spec.argv[0] == "ps") {
    return {0, "1 0 S init\n", "", false};
  }
  if (spec.argv[0] == "hc" && spec.argv[1] == "ls") {
    return {0, "[]", "", false};
  }
  if (spec.argv[0] != "gh") {
    return real_runner.run(spec);
  }
  auto joined = shipkit::util::join(spec.argv, " ");
  if (joined.find("repo view") != std::string::npos) {
    expect(joined.find("autoMergeAllowed") == std::string::npos);
    return {0, R"({"nameWithOwner":"ray-manaloto/demo","defaultBranchRef":{"name":"main"}})", "",
            false};
  }
  if (spec.argv.size() == 3 && spec.argv[1] == "api" && spec.argv[2] == "repos/ray-manaloto/demo") {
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
}

} // namespace

suite shipkit_tests = [] {
  "worktree removal refuses occupied or uninspectable targets before invoking git"_test = [] {
    for (std::string const mode : {"occupied", "outside", "unreadable", "empty"}) {
      MockRunner runner;
      bool removed = false;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (spec.argv[0] == "ps") {
          return {0, "1 0 S init\n", "", false};
        }
        if (spec.argv[0] == "git") {
          removed = true;
          return {0, "", "", false};
        }
        if (spec.argv[1] == "ls") {
          if (mode == "unreadable") {
            return {1, "", "unavailable", false};
          }
          return {0,
                  mode == "empty"
                    ? "[]"
                    : R"([{"address":"t1","agent":"codex","state":"live","where":"space / busy"}])",
                  "", false};
        }
        expect(spec.argv[1] == "get");
        std::string cwd = mode == "occupied" ? "/repo/wt/nested" : "/repo/wt-sibling";
        return {0, R"({"address":"t1","state":"live","foreground":{"cwd":")" + cwd + R"("}})", "",
                false};
      };
      shipkit::GitClient git(runner, "/repo/main");
      auto result = git.worktree_remove("/repo/wt", true);
      expect(removed == (mode == "empty" || mode == "outside"));
      expect(result.has_value() == removed);
      if (mode == "occupied" && !result) {
        expect(result.error().message.find("busy (t1)") != std::string::npos);
      }
    }
  };

  "forced tab retirement waits for a removable worktree"_test = [] {
    for (auto const &[blocker, reason] : std::vector<std::pair<std::string, std::string>>{
           {"locked", "unlocked linked worktree"},
           {"dirty", "topic has modified or untracked files"},
           {"config.lock", "Git lock prevents retirement"},
           {"archive", "archive: cannot create a folder in it"},
           {"saved archive", ""},
           {"index.lock", "Git lock prevents retirement"},
           {"modules", "submodule administration directory"},
           {"gitlink", "submodule gitlink"},
           {"uninitialized", ""}}) {
      TempDir tmp("force-preflight");
      ScopedEnv caller("HC_TERMINAL_ID", "fixture-caller");
      ScopedEnv home("HOME", tmp.path.string());
      ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
      MockRunner runner;
      auto repo = tmp.path / "repo";
      auto target = tmp.path / "topic";
      (void)git_cmd(runner.real, tmp.path, {"init", "-q", "-b", "main", repo.string()});
      commit_file(runner.real, repo, "README");
      (void)git_cmd(runner.real, repo,
                    {"worktree", "add", "-q", "-b", "wt/topic", target.string()});
      // The plans go to a folder without write permission. That only matters if one has to be copied.
      std::optional<std::filesystem::path> archive;
      if (blocker.ends_with("archive")) {
        if (::geteuid() == 0) {
          continue; // Root can write everywhere.
        }
        archive = tmp.path / "archive";
        commit_file(runner.real, target, ".gitignore", ".planning\n");
        write_file(target / ".planning/plan/notes.md", "notes");
        std::filesystem::create_directory(*archive);
        if (blocker == "saved archive") {
          write_file(*archive / "plan/notes.md", "notes");
        }
        std::filesystem::permissions(*archive, std::filesystem::perms::owner_read
                                                 | std::filesystem::perms::owner_exec);
      }
      if (archive) {
        // Nothing else blocks.
      } else if (blocker == "config.lock") {
        write_file(repo / ".git/config.lock", "");
      } else if (blocker == "locked") {
        (void)git_cmd(runner.real, repo, {"worktree", "lock", target.string()});
      } else if (blocker == "dirty") {
        write_file(target / "untracked", "retain");
      } else if (blocker == "gitlink" || blocker == "uninitialized") {
        std::string const child = "sub\tmodule\npath";
        (void)git_cmd(runner.real, target, {"init", "-q", child});
        commit_file(runner.real, target / child, "README");
        (void)git_cmd(runner.real, target, {"add", child});
        (void)git_cmd(runner.real, target, {"commit", "-qm", "add gitlink"});
        if (blocker == "uninitialized") {
          std::filesystem::rename(target / child, tmp.path / "child-repo");
          std::filesystem::create_directory(target / child);
        }
      } else {
        auto admin = git_cmd(runner.real, target, {"rev-parse", "--absolute-git-dir"});
        if (blocker == "modules") {
          std::filesystem::create_directory(std::filesystem::path(admin) / "modules");
        } else {
          write_file(std::filesystem::path(admin) / "index.lock", "");
        }
      }
      bool closed = false;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto const &args = spec.argv;
        if (args[0] == "git") {
          // Git 2.43 treats the unknown builtin_objectmode attribute as unset.
          if (blocker == "gitlink" && args.back() == ":(attr:builtin_objectmode=160000)") {
            return {0, "", "", false};
          }
          return runner.real.run(spec);
        }
        if (args[0] == "ps") {
          return {0, "1 0 S init\n", "", false};
        }
        if (args[0] == "mise") {
          return {0, "session-id", "", false};
        }
        if (args[1] == "ls") {
          return {0, closed ? "[]" : R"([{"address":"t2","agent":"codex","name":"busy"}])", "",
                  false};
        }
        if (reason.empty() && (args[1] == "interrupt" || args[1] == "rm")) {
          closed = args[1] == "rm";
          return {0, "", "", false};
        }
        if (args[1] != "get") {
          return {1, "", "unexpected retirement attempt", false};
        }
        return {
          0, R"({"address":"t2","state":"live","foreground":{"cwd":")" + target.string() + R"("}})",
          "", false};
      };
      auto result =
        shipkit::GitClient(runner, repo).worktree_remove(target, false, nullptr, true, {}, archive);
      if (archive) {
        std::filesystem::permissions(*archive, std::filesystem::perms::owner_all);
      }
      if (reason.empty()) {
        expect(result.has_value()) << (result ? "" : result.error().message);
        expect(closed);
        expect(!std::filesystem::exists(target));
        continue;
      }
      expect(!result.has_value());
      if (!result) {
        expect(result.error().message.find(reason) != std::string::npos)
          << blocker << result.error().message;
      }
      expect(std::filesystem::is_directory(target));
      expect(!std::filesystem::exists(tmp.path / "state/shipkit/land/retired-tabs.log"));
      for (auto const &args : runner.recorded) {
        expect(args.front() != "hc" || args[1] == "ls" || args[1] == "get");
      }
    }
  };

  "a tracked plan file that is hidden and edited while the plans are saved stays"_test = [] {
    for (std::string const mark : {"--assume-unchanged", "--skip-worktree", "index unreadable"}) {
      TempDir tmp("late-plan-edit");
      ScopedEnv home("HOME", tmp.path.string());
      ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
      MockRunner runner;
      auto const repo = tmp.path / "repo";
      auto const target = tmp.path / "topic";
      auto const archive = repo / ".planning";
      std::string const tracked = ".planning/README";
      (void)git_cmd(runner.real, tmp.path, {"init", "-q", "-b", "main", repo.string()});
      commit_file(runner.real, repo, ".gitignore", ".planning/*\n!.planning/README\n");
      commit_file(runner.real, repo, tracked);
      (void)git_cmd(runner.real, repo,
                    {"worktree", "add", "-q", "-b", "wt/topic", target.string()});
      write_file(target / ".planning/plan/notes.md", "notes\n");
      bool edited = false;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto const &args = spec.argv;
        if (args[0] == "ps") {
          return {0, "1 0 S init\n", "", false};
        }
        if (args[0] == "hc" && args[1] == "ls") {
          return {0, "[]", "", false};
        }
        if (args[0] != "git") {
          return {1, "", "unexpected command", false};
        }
        if (!edited && std::filesystem::exists(archive / "plan/notes.md")) {
          edited = true;
          (void)git_cmd(
            runner.real, target,
            {"update-index", mark.starts_with("--") ? mark : "--assume-unchanged", tracked});
          write_file(target / tracked, "the only copy\n");
          expect(git_cmd(runner.real, target, {"status", "--porcelain"}).empty()) << mark;
        }
        // Only the question about the plans, which comes after the other checks.
        if (edited && mark == "index unreadable" && args.back() == ".planning") {
          return {128, "", mark, false};
        }
        return runner.real.run(spec);
      };
      auto const result = shipkit::GitClient(runner, repo)
                            .worktree_remove(target, false, nullptr, false, {}, archive);
      expect(edited) << mark;
      expect(!result
             && result.error().message.contains(mark.starts_with("--") ? (target / tracked).string()
                                                                       : mark)
             && result.error().message.contains("Already saved"))
        << mark << (result ? "removed" : result.error().message);
      expect(snapshot(target)[tracked] == "file the only copy\n") << mark;
    }
  };

  // G27: hk (flock LOCK_EX) and the dotfiles-local gates (fcntl.flock) leave persistent 0-byte lock
  // files in the worktree gitdir. Only a live holder may block retirement.
  "persistent flock lock files block retirement only while a process holds them"_test = [] {
    using Rel = std::string;
    for (std::string const mode : {"stale", "flock-held", "fcntl-held"}) {
      for (Rel const rel :
           {"hk/output.lock", "dotfiles-local-pytest-v2.lock", "dotfiles-local-gates-v2.lock"}) {
        TempDir tmp("g27-flock-lock");
        ScopedEnv caller("HC_TERMINAL_ID", "fixture-caller");
        ScopedEnv home("HOME", tmp.path.string());
        ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
        MockRunner runner;
        // A repository under a directory named like a git lock directory must not be misclassified.
        auto repo = tmp.path / "logs" / "repo";
        auto target = tmp.path / "topic";
        (void)git_cmd(runner.real, tmp.path, {"init", "-q", "-b", "main", repo.string()});
        commit_file(runner.real, repo, "README");
        (void)git_cmd(runner.real, repo,
                      {"worktree", "add", "-q", "-b", "wt/topic", target.string()});
        auto admin =
          std::filesystem::path(git_cmd(runner.real, target, {"rev-parse", "--absolute-git-dir"}));
        auto lock = admin / rel;
        std::filesystem::create_directories(lock.parent_path());
        write_file(lock, "");
        bool closed = false;
        int holder_fd = -1;
        pid_t child = -1;
        if (mode == "flock-held") {
          holder_fd = ::open(lock.c_str(), O_RDWR | O_CLOEXEC);
          expect(holder_fd >= 0 && ::flock(holder_fd, LOCK_EX | LOCK_NB) == 0);
        } else if (mode == "fcntl-held") {
          int ready[2];
          expect(::pipe(ready) == 0);
          child = ::fork();
          if (child == 0) {
            int fd = ::open(lock.c_str(), O_RDWR);
            struct flock fl{};
            fl.l_type = F_WRLCK;
            fl.l_whence = SEEK_SET;
            char ok = (fd >= 0 && ::fcntl(fd, F_SETLK, &fl) == 0) ? 'y' : 'n';
            (void)!::write(ready[1], &ok, 1);
            ::pause();
            ::_exit(0);
          }
          char ok = 'n';
          expect(::read(ready[0], &ok, 1) == 1 && ok == 'y');
          ::close(ready[0]);
          ::close(ready[1]);
        }
        runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
          auto const &args = spec.argv;
          if (args[0] == "git" || args[0] == "lsof") {
            return runner.real.run(spec);
          }
          if (args[0] == "ps") {
            return {0, "1 0 S init\n", "", false};
          }
          if (args[0] == "mise") {
            return {0, "session-id", "", false};
          }
          if (args[1] == "ls") {
            return {0, closed ? "[]" : R"([{"address":"t2","agent":"codex","name":"busy"}])", "",
                    false};
          }
          if (args[1] == "interrupt" || args[1] == "rm") {
            closed = closed || args[1] == "rm";
            return {0, "", "", false};
          }
          return {0,
                  R"({"address":"t2","state":"live","foreground":{"cwd":")" + target.string()
                    + R"("}})",
                  "", false};
        };
        auto result =
          shipkit::GitClient(runner, repo).worktree_remove(target, false, nullptr, true);
        if (mode == "stale") {
          expect(result.has_value()) << rel << (result ? "" : result.error().message);
          expect(!std::filesystem::exists(target));
          expect(!std::filesystem::exists(admin));
        } else {
          expect(!result.has_value()) << rel << " held by a live process must refuse";
          if (!result) {
            expect(result.error().message.find("held by a running process") != std::string::npos)
              << result.error().message;
            if (mode == "fcntl-held") {
              expect(result.error().message.find("pid " + std::to_string(child))
                     != std::string::npos)
                << result.error().message;
            }
          }
          expect(std::filesystem::is_directory(target));
          expect(std::filesystem::exists(lock));
        }
        if (holder_fd >= 0) {
          ::close(holder_fd);
        }
        if (child > 0) {
          ::kill(child, SIGKILL);
          (void)::waitpid(child, nullptr, 0);
        }
      }
    }
  };

  "git exclusive lock files keep existence semantics and report their age"_test = [] {
    for (std::string const rel : {"index.lock", "HEAD.lock", "refs/heads/topic.lock"}) {
      TempDir tmp("g27-git-lock");
      ScopedEnv caller("HC_TERMINAL_ID", "fixture-caller");
      ScopedEnv home("HOME", tmp.path.string());
      ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
      MockRunner runner;
      auto repo = tmp.path / "repo";
      auto target = tmp.path / "topic";
      (void)git_cmd(runner.real, tmp.path, {"init", "-q", "-b", "main", repo.string()});
      commit_file(runner.real, repo, "README");
      (void)git_cmd(runner.real, repo,
                    {"worktree", "add", "-q", "-b", "wt/topic", target.string()});
      auto admin =
        std::filesystem::path(git_cmd(runner.real, target, {"rev-parse", "--absolute-git-dir"}));
      std::filesystem::create_directories((admin / rel).parent_path());
      write_file(admin / rel, "");
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto const &args = spec.argv;
        if (args[0] == "git") {
          return runner.real.run(spec);
        }
        if (args[0] == "ps") {
          return {0, "1 0 S init\n", "", false};
        }
        if (args[0] == "mise") {
          return {0, "session-id", "", false};
        }
        if (args[1] == "ls") {
          return {0, R"([{"address":"t2","agent":"codex","name":"busy"}])", "", false};
        }
        return {
          0, R"({"address":"t2","state":"live","foreground":{"cwd":")" + target.string() + R"("}})",
          "", false};
      };
      auto result = shipkit::GitClient(runner, repo).worktree_remove(target, false, nullptr, true);
      expect(!result.has_value()) << rel;
      if (!result) {
        expect(result.error().message.find("Git lock prevents retirement") != std::string::npos
               && result.error().message.find("s old") != std::string::npos)
          << result.error().message;
      }
    }
  };

  "occupied shells survive force unless their idleness can be verified"_test = [] {
    for (bool finished : {false, true}) {
      MockRunner runner;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (spec.argv.front() == "ps") {
          return {0, "1 0 S init\n", "", false};
        }
        if (spec.argv[1] == "ls") {
          return {0,
                  finished ? R"([{"address":"t1","agent":"zsh","state":"finished"}])"
                           : R"([{"address":"t1","agent":"zsh","name":"console","state":"live"}])",
                  "", false};
        }
        expect(spec.argv[1] == "get");
        return {0, R"({"address":"t1","state":"live","foreground":{"cwd":"/target/subdirectory"}})",
                "", false};
      };
      auto result = shipkit::guard_worktree_removal(runner, "/target", nullptr, true);
      expect(result.has_value() == finished);
      if (!result) {
        expect(result.error().message.contains("console (t1)"));
      }
    }
  };

  "forced removal records recoverable tabs before interrupt and checks their exit"_test = [] {
    for (std::string const mode :
         {"success", "unknown-session", "resume-option", "failed-interrupt", "still-live"}) {
      TempDir state("land-force");
      ScopedEnv state_env("XDG_STATE_HOME", state.path.string());
      MockRunner runner;
      bool interrupted = false;
      bool closed = false;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto const &args = spec.argv;
        if (args.front() == "ps") {
          return {0, "1 0 S init\n", "", false};
        }
        if (args.front() == "mise") {
          expect(args.back() == "t2");
          return {mode == "unknown-session" ? 1 : 0,
                  mode == "resume-option" ? "--last" : "fixture-session", "", false};
        }
        if (args[1] == "ls") {
          return {0,
                  closed && mode != "still-live"
                    ? "[]"
                    : R"([{"address":"t2","agent":"codex","where":"space / busy"}])",
                  "", false};
        }
        if (args[1] == "get") {
          std::string argv = mode == "unknown-session" ? "[]" : R"(["codex","resume","--last"])";
          return {0,
                  R"({"address":"t2","state":"live","foreground":{"cwd":"/target","argv":)" + argv
                    + "}}",
                  "", false};
        }
        if (args[1] == "interrupt") {
          std::ifstream log(state.path / "shipkit/land/retired-tabs.log");
          std::string line;
          expect(static_cast<bool>(std::getline(log, line)));
          expect(line.find("busy (t2) resume fixture-session") != std::string::npos);
          interrupted = true;
          return {mode == "failed-interrupt" ? 1 : 0, "", "", false};
        }
        if (args[1] == "rm") {
          closed = interrupted;
        }
        return {0, "", "", false};
      };
      auto result = shipkit::guard_worktree_removal(runner, "/target", nullptr, true);
      expect(result.has_value() == (mode == "success"));
      expect(interrupted == (mode != "unknown-session" && mode != "resume-option"));
      expect(closed == (mode == "success" || mode == "still-live"));
    }
  };

  "native agent process outside Herdr retains its working directory"_test = [] {
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv[0] == "ps") {
        return {0, std::to_string(::getpid()) + " 1 S codex\n", "", false};
      }
      return {0, "[]", "", false};
    };
    auto result = shipkit::guard_worktree_removal(runner, std::filesystem::current_path(), nullptr);
    expect(!result.has_value());
    if (!result) {
      expect(result.error().message.find("codex (PID " + std::to_string(::getpid()) + ")")
             != std::string::npos);
    }
  };

#ifdef __linux__
  "an ended agent process is gone, one with a running thread is not"_test = [] {
    TempDir tmp("shipkit-ended");
    auto const root = std::filesystem::canonical(tmp.path);
    for (bool const goes_on : {false, true}) {
      pid_t const child = ::fork();
      if (child == 0) {
        bool const ready = ::chdir(root.c_str()) == 0 && ::prctl(PR_SET_NAME, "codex") == 0;
        if (ready && goes_on) {
          std::thread([] {
            ::sleep(60);
            ::_exit(0);
          }).detach();
          ::syscall(SYS_exit, 0); // Ends the main thread only.
        }
        ::_exit(ready ? 0 : 1);
      }
      expect(child > 0);
      if (child < 0) {
        return;
      }
      // The child is not reaped before the checks, so its main thread stays in /proc as a zombie.
      auto const proc = "/proc/" + std::to_string(child);
      std::string state;
      for (int i = 0; i < 400 && state != "Z"; ++i) {
        ::usleep(25'000);
        std::ifstream stat(proc + "/stat");
        stat >> state >> state >> state;
      }
      expect(state == "Z") << state;

      auto const cwd = shipkit::process_cwd(child);
      expect(cwd.has_value()) << (cwd ? "" : cwd.error().message);
      expect(cwd.value_or("unread") == (goes_on ? root : std::filesystem::path{}));

      shipkit::SystemProcessRunner real;
      MockRunner runner;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (spec.argv.front() != "ps") {
          return {0, "[]", "", false};
        }
        auto only_child = spec;
        only_child.argv[1] = "-p" + std::to_string(child);
        return real.run(only_child);
      };
      auto const scan = shipkit::scan_live_agents(runner, root, false);
      auto const found = "codex (PID " + std::to_string(child) + ")";
      expect(scan.problems == (goes_on ? std::vector{found} : std::vector<std::string>{}))
        << shipkit::util::join(scan.problems, ", ");
      ::kill(child, SIGKILL);
      expect(::waitpid(child, nullptr, 0) == child);
    }
    // A process that may not be read is not taken for gone.
    std::error_code denied;
    (void)std::filesystem::read_symlink("/proc/1/cwd", denied);
    expect(shipkit::process_cwd(1).has_value() == !denied);
  };

  "an agent process can end or change its threads while it is read"_test = [] {
    // Reaped at any moment of the read: its folder or none, never an exception.
    for (int i = 0; i < 300; ++i) {
      pid_t const child = ::fork();
      if (child == 0) {
        ::_exit(0);
      }
      expect(child > 0);
      if (child < 0) {
        return;
      }
      std::jthread const reaper([child] { (void)::waitpid(child, nullptr, 0); });
      bool ended = false;
      while (!ended) {
        auto const cwd = shipkit::process_cwd(child);
        expect(cwd.has_value());
        ended = !cwd || cwd->empty();
      }
    }

    // The main thread has ended, and each thread starts the next one and ends. The process never
    // leaves its folder, so it is found there or refused.
    TempDir tmp("shipkit-relay");
    auto const root = std::filesystem::canonical(tmp.path);
    pid_t const child = ::fork();
    if (child == 0) {
      static void *(*relay)(void *) = [](void *left) -> void * {
        ::usleep(300);
        auto const next = reinterpret_cast<std::intptr_t>(left) - 1;
        pthread_t thread{};
        if (next == 0
            || ::pthread_create(&thread, nullptr, relay, reinterpret_cast<void *>(next)) != 0) {
          ::_exit(0);
        }
        (void)::pthread_detach(thread);
        return nullptr;
      };
      pthread_t thread{};
      if (::chdir(root.c_str()) != 0
          || ::pthread_create(&thread, nullptr, relay, reinterpret_cast<void *>(100'000)) != 0) {
        ::_exit(1);
      }
      (void)::pthread_detach(thread);
      ::syscall(SYS_exit, 0);
    }
    expect(child > 0);
    if (child < 0) {
      return;
    }
    ::usleep(200'000);
    int found = 0;
    int missed = 0;
    for (int i = 0; i < 3000; ++i) {
      auto const cwd = shipkit::process_cwd(child);
      found += cwd && *cwd == root ? 1 : 0;
      missed += cwd && *cwd != root ? 1 : 0;
    }
    expect(found > 0 && missed == 0) << found << "found," << missed << "missed";
    expect(::waitpid(child, nullptr, WNOHANG) == 0) << "the relay has ended too early";
    ::kill(child, SIGKILL);
    (void)::waitpid(child, nullptr, 0);
  };
#endif

  "terminal occupancy refusal names the pid, live cwd and launch folder"_test = [] {
    TempDir tmp("shipkit-occupancy");
    auto const root = tmp.path / "wt";
    std::filesystem::create_directories(root / "sub");
    ScopedEnv no_term("HC_TERMINAL_ID", std::nullopt);
    ScopedEnv no_herdr("HERDR_TERMINAL", std::nullopt);
    ScopedEnv no_parent("SHIPKIT_LAND_PARENT", std::nullopt);
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.front() == "ps") {
        return {0, "1 0 S init\n", "", false};
      }
      if (spec.argv[1] == "ls") {
        return {0, R"([{"address":"t4dr","agent":"","state":"live","where":"space / t4dr"}])", "",
                false};
      }
      // The launch folder (top-level cwd) is elsewhere; the foreground shell is inside.
      return {0,
              R"({"address":"t4dr","state":"live","cwd":"/srv/launch","pid":66770,)"
              R"("argv":["/bin/zsh"],"foreground":{"argv":["/usr/bin/zsh","-l"],"cwd":")"
                + (root / "sub").string() + R"(","pid":66771}})",
              "", false};
    };
    auto scan = shipkit::scan_live_agents(runner, root, false);
    expect(scan.problems.size() == std::size_t{1});
    if (!scan.problems.empty()) {
      expect(scan.problems.front()
             == "t4dr (t4dr): terminal occupies worktree (zsh pid 66771, live foreground cwd "
                  + (root / "sub").string()
                  + "; launched in /srv/launch); move it or close it first")
        << scan.problems.front();
    }

    // Native cwd: the foreground cwd is elsewhere, the terminal process itself sits inside.
    // `hc get` has a null launch folder, so the `hc ls` cwd is used; unknown pid and name show
    // as unknown rather than as values.
    auto const here = std::filesystem::current_path();
    auto const me = std::to_string(::getpid());
    for (bool with_argv : {true, false}) {
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (spec.argv.front() == "ps") {
          return {0, "1 0 S init\n", "", false};
        }
        if (spec.argv[1] == "ls") {
          return {
            0,
            R"([{"address":"t5","agent":"","state":"live","cwd":"/srv/from-ls","where":"s / t5"}])",
            "", false};
        }
        return {0,
                R"({"address":"t5","state":"live","cwd":null,"pid":)" + me + R"(,"argv":)"
                  + (with_argv ? R"(["/bin/bash"])" : "[]")
                  + R"(,"foreground":{"argv":[],"cwd":"/srv/elsewhere","pid":0}})",
                "", false};
      };
      auto native = shipkit::scan_live_agents(runner, here, false);
      expect(native.problems.size() == std::size_t{1});
      if (!native.problems.empty()) {
        expect(native.problems.front()
               == "t5 (t5): terminal occupies worktree ("
                    + std::string(with_argv ? "bash" : "unknown process") + " pid " + me
                    + ", live native cwd " + here.string()
                    + "; launched in /srv/from-ls); move it or close it first")
          << native.problems.front();
      }
    }

    // A process that rewrote its title has its arguments in argv[0]. They are never shown.
    for (bool native : {false, true}) {
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (spec.argv.front() == "ps") {
          return {0, "1 0 S init\n", "", false};
        }
        if (spec.argv[1] == "ls") {
          return {0, R"([{"address":"t7","agent":"","state":"live","where":"s / t7"}])", "", false};
        }
        std::string const title = R"(["/srv/bin/tool run --key=hidden/value"])";
        return {0,
                R"({"address":"t7","state":"live","pid":)" + me + R"(,"argv":)" + title
                  + R"(,"foreground":{"argv":)" + title + R"(,"cwd":")"
                  + (native ? std::string("/srv/elsewhere") : here.string()) + R"(","pid":7}})",
                "", false};
      };
      auto titled = shipkit::scan_live_agents(runner, here, false);
      expect(titled.problems.size() == std::size_t{1});
      if (!titled.problems.empty()) {
        expect(titled.problems.front().contains("(tool pid " + (native ? me : "7") + ", live "))
          << titled.problems.front();
        expect(!titled.problems.front().contains("value")) << titled.problems.front();
      }
    }

    // A foreground match with no pid or argv says so instead of printing pid 0.
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.front() == "ps") {
        return {0, "1 0 S init\n", "", false};
      }
      if (spec.argv[1] == "ls") {
        return {0, R"([{"address":"t6","agent":"","state":"live","where":"s / t6"}])", "", false};
      }
      return {0,
              R"({"address":"t6","state":"live","foreground":{"argv":[],"cwd":")"
                + (root / "sub").string() + R"("}})",
              "", false};
    };
    auto unknown = shipkit::scan_live_agents(runner, root, false);
    expect(unknown.problems.size() == std::size_t{1});
    if (!unknown.problems.empty()) {
      expect(unknown.problems.front()
             == "t6 (t6): terminal occupies worktree (unknown process pid unknown, live foreground "
                "cwd "
                  + (root / "sub").string() + "; launched in unknown); move it or close it first")
        << unknown.problems.front();
    }
  };

  "landing env keeps the mise location variables and drops other MISE_* names"_test = [] {
    auto contains = [](std::vector<std::string_view> const &names, std::string_view name) {
      return std::ranges::find(names, name) != names.end();
    };
    for (auto const *names : {&shipkit::landing_env_names(), &shipkit::land_handoff_env_names()}) {
      for (auto name : {"MISE_DATA_DIR", "MISE_CONFIG_DIR", "MISE_CACHE_DIR", "MISE_STATE_DIR",
                        "MISE_ENV", "SHIPKIT_LOG"}) {
        expect(contains(*names, name)) << name;
      }
      expect(!contains(*names, "MISE_GITHUB_TOKEN"));
      expect(!contains(*names, "GH_TOKEN"));
    }

    ScopedEnv data("MISE_DATA_DIR", "/opt/mise");
    ScopedEnv config("MISE_CONFIG_DIR", "/opt/mise-config");
    ScopedEnv token("MISE_GITHUB_TOKEN", "not" + std::string("-a-real-one"));
    shipkit::SystemProcessRunner landing(true);
    shipkit::ProcessSpec spec;
    spec.argv = {"sh", "-c",
                 R"(printf '%s|%s|%s' "$MISE_DATA_DIR" "$MISE_CONFIG_DIR" )"
                 R"("${MISE_GITHUB_TOKEN:-unset}")"};
    auto res = landing.run(spec);
    expect(res.exit_code == 0 && res.stdout_str == "/opt/mise|/opt/mise-config|unset")
      << res.stdout_str << res.stderr_str;
  };

  "landing debug lines carry env names and redacted argv, never env values"_test = [] {
    std::string const secret = "not" + std::string("-a-real-value");
    auto lines = shipkit::landing_debug_lines(
      {"shipkit-land-gh", "api", "repos/o/r"},
      {"PATH=/usr/bin", "MISE_DATA_DIR=/opt/" + secret, "HOME=/home/" + secret});
    expect(lines.size() == std::size_t{2});
    auto joined = shipkit::util::join(lines, "\n");
    expect(joined.find("landing argv: shipkit-land-gh api repos/o/r") != std::string::npos)
      << joined;
    expect(joined.find("landing env names: HOME MISE_DATA_DIR PATH") != std::string::npos)
      << joined;
    expect(joined.find(secret) == std::string::npos);
    expect(joined.find("/usr/bin") == std::string::npos);

    // The Herdr handoff passes variables as `env NAME=value` arguments.
    auto handoff = shipkit::util::join(
      shipkit::landing_debug_lines({"hc", "run", "--", "env", "SSH_AUTH_SOCK=/run/" + secret, "-c",
                                    "user.email=x@example.com", "shipkit", "pr", "land"},
                                   {}),
      "\n");
    expect(handoff.find("env SSH_AUTH_SOCK=<hidden> -c user.email=x@example.com shipkit")
           != std::string::npos)
      << handoff;
    expect(handoff.find(secret) == std::string::npos);
  };

  "a landing run logs names and redacted arguments only at debug level"_test = [] {
    // Assembled from pieces so that the secret scan of this file stays clean.
    std::string const hidden = "not" + std::string("-a-real-one");
    std::string const token = "ghs" + std::string("_") + "NotARealToken";
    ScopedEnv plan("PLAN_ID", "plan-" + hidden);
    ScopedEnv data("MISE_DATA_DIR", "/opt/" + hidden);
    ScopedEnv dropped("MISE_GITHUB_TOKEN", hidden);
    shipkit::ProcessSpec spec;
    spec.argv = {"true",
                 token,
                 "--header=" + token,
                 "https://user:" + hidden + "@example.com/repo",
                 "SSH_AUTH_SOCK=/run/" + hidden,
                 "http.extraHeader=Authorization: Basic " + hidden};
    auto logged = [&](bool landing, std::optional<std::string> level) {
      ScopedEnv log("SHIPKIT_LOG", std::move(level));
      std::ostringstream captured;
      auto *previous = std::cerr.rdbuf(captured.rdbuf());
      auto const res = shipkit::SystemProcessRunner(landing).run(spec);
      std::cerr.rdbuf(previous);
      expect(res.exit_code == 0);
      return captured.str();
    };
    auto const text = logged(true, "debug");
    expect(text.contains("landing argv: true <redacted>")) << text;
    expect(text.contains("SSH_AUTH_SOCK=<hidden>")) << text;
    auto const shell = shipkit::util::join(
      shipkit::landing_debug_lines({"sh", "-c", "KEY=" + hidden + " run --key " + hidden}, {}),
      "\n");
    expect(shell.contains("landing argv: sh -c <hidden>\n")) << shell;
    expect(!shell.contains(hidden)) << shell;
    expect(text.contains("MISE_DATA_DIR") && text.contains("PLAN_ID")) << text;
    expect(!text.contains(hidden) && !text.contains(token));
    expect(!text.contains("MISE_GITHUB_TOKEN")) << text;
    expect(logged(true, std::nullopt).empty());
    expect(logged(false, "debug").empty());
  };

  "nested agent processes belong to their terminal until it disappears"_test = [] {
    MockRunner runner;
    auto pid = std::to_string(::getpid());
    runner.handler = [&](shipkit::ProcessSpec const &) -> shipkit::ProcessResult {
      return {0, "20 1 S shell\n21 20 S shell\n" + pid + " 21 S codex\n22 1 Z claude\n", "", false};
    };
    for (bool self : {false, true}) {
      shipkit::LiveAgents scan;
      ScopedEnv handoff("SHIPKIT_LAND_PARENT", "caller");
      if (self) {
        scan.self_tab = "caller";
        scan.terminal_pid = 20;
      } else {
        scan.occupied.push_back({"t1", "caller (t1)", 23, 20});
      }
      shipkit::scan_agent_processes(runner, std::filesystem::current_path(), self, scan);
      expect(scan.problems.empty());
    }
  };

  "self land verifies retirement before allowing removal"_test = [] {
    ScopedEnv me("HC_TERMINAL_ID", "finisher");
    ScopedEnv parent("SHIPKIT_LAND_PARENT", "fixture");
    for (bool shutdown_succeeds : {false, true}) {
      MockRunner runner;
      bool stopped = false;
      int remaining_scans = 1;
      bool kill_requested = false;
      bool close_requested = false;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (spec.argv.front() == "ps") {
          return {0, "1 0 S init\n", "", false};
        }
        if (spec.argv[1] == "ls") {
          return {
            0,
            stopped && remaining_scans-- <= 0
              ? "[]"
              : R"([{"address":"fixture","agent":"codex","state":"live","where":"space / caller"}])",
            "", false};
        }
        if (spec.argv[1] == "get" && spec.argv[2] == "finisher") {
          return {0, R"({"address":"finisher","parent":"fixture","die_with_parent":false})", "",
                  false};
        }
        if (spec.argv[1] == "get") {
          return {
            0,
            R"({"address":"fixture","state":"live","foreground":{"cwd":"/repo/worktree/subdir"}})",
            "", false};
        }
        expect(spec.argv.back() == "fixture");
        if (spec.argv[1] == "kill") {
          kill_requested = true;
        } else if (spec.argv[1] == "rm") {
          close_requested = true;
          stopped = kill_requested && shutdown_succeeds;
        }
        return {0, "", "", false};
      };
      std::ostringstream output;
      auto result = shipkit::guard_worktree_removal(runner, "/repo/worktree", &output);
      expect(kill_requested && close_requested);
      expect(result.has_value() == shutdown_succeeds);
      if (!result) {
        expect(result.error().message.find("caller (fixture)") != std::string::npos);
      }
    }
  };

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

    write_file(tmp.path / ".shipkit.toml",
               "[ship]\nallow_skipped_checks = [\n  'Lint, all',\n  \"bot\",\n]\n");
    auto listed = shipkit::load_repo_config(tmp.path);
    expect(listed.has_value() && !listed->allow_skipped_checks);
    expect(listed.has_value()
           && listed->allowed_skips == std::vector<std::string>{"Lint, all", "bot"});
    write_file(tmp.path / ".shipkit.toml", "[ship]\nallow_skipped_checks = []\n");
    auto none_listed = shipkit::load_repo_config(tmp.path);
    expect(none_listed.has_value() && !none_listed->allow_skipped_checks
           && none_listed->allowed_skips.empty());
    for (std::string const wrong : {"\"bot\"", "[true]", "yes"}) {
      write_file(tmp.path / ".shipkit.toml", "[ship]\nallow_skipped_checks = " + wrong + "\n");
      expect(!shipkit::load_repo_config(tmp.path).has_value()) << wrong;
    }
    // A missing comma is no valid TOML, on one line, over several lines and without a space.
    for (std::string const key : {"required_checks", "allow_skipped_checks"}) {
      for (std::string const wrong :
           {"['ci' \"deploy\"]", "[\n  'ci',\n  'deploy' # comment\n  'bot',\n]",
            "['ci''deploy']"}) {
        write_file(tmp.path / ".shipkit.toml", "[ship]\n" + key + " = " + wrong + "\n");
        auto const refused = shipkit::load_repo_config(tmp.path);
        expect(!refused.has_value() && refused.error().message.contains(key)
               && refused.error().message.contains("separated by commas"))
          << key << wrong;
      }
    }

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

  "worktree guard refuses incomplete process scans even with force"_test = [] {
    TempDir tmp("shipkit-incomplete-scan");
    for (auto const &failure : std::vector<shipkit::ProcessResult>{
           {1, "", "", false}, {0, "1 0 S init\n", "", true}, {0, "unreadable row\n", "", false}}) {
      MockRunner runner;
      bool scanned = false;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (spec.argv.front() == "ps") {
          scanned = true;
          return failure;
        }
        expect(spec.argv.size() >= 2 && spec.argv[0] == "hc" && spec.argv[1] == "ls");
        return {0, "[]", "", false};
      };
      for (bool force : {false, true}) {
        scanned = false;
        auto result = shipkit::guard_worktree_removal(runner, tmp.path, nullptr, force);
        expect(scanned && !result.has_value());
      }
    }
  };

  "worktree audit classification and prune-merged allowlist"_test = [] {
    TempDir tmp("shipkit-audit");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.front() == "hc") {
        return {0, "[]", "", false};
      }
      if (spec.argv.front() == "ps") {
        return {0, "1 0 S init\n", "", false};
      }
      return runner.real.run(spec);
    };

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

    // A merged branch in the middle of a merge: only that merge knows the stashed change.
    auto const wt_merging = tmp.path / "repo-merging";
    (void)git_cmd(runner, main_repo,
                  {"worktree", "add", "-q", "-b", "wt/merging", wt_merging.string()});
    commit_file(runner, wt_merging, "merging.txt");
    (void)git_cmd(runner, main_repo, {"merge", "-q", "--no-ff", "-m", "merge it", "wt/merging"});
    (void)git_cmd(runner, main_repo, {"push", "-q", "origin", "main"});
    write_file(wt_merging / "mise.local.toml", "[env]\nPLAN_ID = \"plan-merged\"\n");
    (void)merge_with_stash(runner, wt_merging, "README", "main");
    err_out.str("");
    auto const merging = shipkit::run_worktree_audit(
      runner, {main_repo, std::nullopt, true, false, 3.0}, out, err_out);
    expect(!merging && std::filesystem::exists(wt_merging));
    expect((out.str() + err_out.str()).contains("(MERGE_HEAD)")) << out.str() << err_out.str();
    (void)git_cmd(runner, main_repo, {"worktree", "remove", "--force", wt_merging.string()});
    (void)git_cmd(runner, main_repo, {"branch", "-D", "wt/merging"});

    // Unreadable stashes do not stop the pruning. The run fails and says what is gone.
    // Git prints real paths, and the temp folder of macOS is behind a link.
    auto wt_again = std::filesystem::canonical(tmp.path) / "repo-again";
    (void)git_cmd(runner, main_repo,
                  {"worktree", "add", "-q", "-b", "wt/again", wt_again.string()});
    commit_file(runner, wt_again, "again.txt");
    write_file(wt_again / "mise.local.toml", "[env]\nPLAN_ID = \"plan-merged\"\n");
    (void)git_cmd(runner, main_repo, {"merge", "-q", "--no-ff", "-m", "merge again", "wt/again"});
    (void)git_cmd(runner, main_repo, {"push", "-q", "origin", "main"});
    write_file(main_repo / ".git" / "refs" / "stash", "garbage\n");
    auto no_stash = shipkit::run_worktree_audit(runner, {main_repo, std::nullopt, true, false, 3.0},
                                                out, err_out);
    std::filesystem::remove(main_repo / ".git" / "refs" / "stash");
    expect(!std::filesystem::exists(wt_again));
    expect(
      !no_stash.has_value()
      && no_stash.error().message.contains("pruned before: removed worktree " + wt_again.string()));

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

  "worktree audit shows how old uncommitted changes are"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("shipkit-audit-dirty-age");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    MockRunner runner;
    auto const repo = tmp.path / "repo";
    (void)git_cmd(runner, tmp.path, {"init", "-q", "-b", "main", repo.string()});
    write_file(repo / ".gitignore", "*.log\n");
    write_file(repo / "folder" / "inner.txt", "inner");
    // Read as a status record, this name would point at the unchanged clean.txt.
    write_file(repo / "?? clean.txt", "a file that is renamed below\n");
    write_file(repo / "clean.txt", "clean");
    (void)git_cmd(runner, repo, {"add", "."});
    commit_file(runner, repo, "a.txt");
    // With this setting git puts a header before the changed files.
    (void)git_cmd(runner, repo, {"config", "status.showStash", "true"});
    write_file(repo / "a.txt", "parked");
    (void)git_cmd(runner, repo, {"stash", "push", "-q"});
    auto const outside = tmp.path / "outside";
    write_file(outside / "inner.txt", "written today");

    auto write_old = [](fs::path const &file, int days) {
      if (!fs::is_symlink(fs::symlink_status(file))) {
        write_file(file, "changed " + std::to_string(days));
      }
      timespec const when{::time(nullptr) - (days * 86400) - 3600, 0};
      timespec const times[2] = {when, when};
      expect(::utimensat(AT_FDCWD, file.c_str(), times, AT_SYMLINK_NOFOLLOW) == 0);
    };
    auto add_submodule = [&](fs::path const &wt) {
      (void)git_cmd(
        runner, wt,
        {"-c", "protocol.file.allow=always", "submodule", "add", "-q", repo.string(), "sub"});
      (void)git_cmd(runner, wt, {"commit", "-q", "-m", "submodule"});
    };
    struct Case {
      std::string name;
      std::function<void(fs::path const &)> change;
      std::optional<int> days;
    };
    std::vector<Case> const cases{
      {"changed", [&](fs::path const &wt) { write_old(wt / "a.txt", 5); }, 5},
      {"today", [&](fs::path const &wt) { write_file(wt / "a.txt", "now"); }, 0},
      {"space",
       [&](fs::path const &wt) {
         write_old(wt / "a.txt", 9);
         write_old(wt / " with space ", 8);
       },
       8},
      {"quote",
       [&](fs::path const &wt) {
         write_old(wt / "a.txt", 9);
         write_old(wt / "quo\"te\\", 7);
       },
       7},
      {"line-break",
       [&](fs::path const &wt) {
         write_old(wt / "a.txt", 9);
         write_old(wt / "line\nbreak", 6);
       },
       6},
      {"renamed",
       [&](fs::path const &wt) {
         (void)git_cmd(runner, wt, {"mv", "?? clean.txt", "new name.txt"});
         timespec const when{::time(nullptr) - (6 * 86400) - 3600, 0};
         timespec const times[2] = {when, when};
         expect(::utimensat(AT_FDCWD, (wt / "new name.txt").c_str(), times, 0) == 0);
       },
       6},
      {"new-folder",
       [&](fs::path const &wt) {
         write_old(wt / "new" / "one", 11);
         write_old(wt / "new" / "deep" / "two", 4);
         write_file(wt / "new" / "ignored.log", "now");
       },
       4},
      {"other-repository",
       [&](fs::path const &wt) {
         (void)git_cmd(runner, wt, {"init", "-q", "nested"});
         write_old(wt / "nested" / "deep" / "file", 3);
         fs::create_directory_symlink(outside, wt / "nested" / "folder-link");
         write_old(wt / "nested" / "folder-link", 10);
         fs::create_symlink(outside / "inner.txt", wt / "nested" / "link");
         write_old(wt / "nested" / "link", 10);
         // Git would run this command in every status of that repository.
         write_script(tmp.path / "command.sh", "touch '" + (tmp.path / "ran").string() + "'\n");
         (void)git_cmd(runner, wt / "nested",
                       {"config", "core.fsmonitor", (tmp.path / "command.sh").string()});
       },
       3},
      {"own-worktree-inside",
       [&](fs::path const &wt) {
         (void)git_cmd(runner, wt, {"worktree", "add", "-q", "-b", "inner", "inner"});
         write_file(wt / "inner" / "today", "now");
         write_old(wt / "a.txt", 5);
       },
       5},
      {"submodule",
       [&](fs::path const &wt) {
         add_submodule(wt);
         write_file(wt / "sub" / "ignored.log", "now");
         write_old(wt / "sub" / "a.txt", 13);
         write_old(wt / "sub" / "new", 7);
       },
       7},
      {"submodule-new-commit",
       [&](fs::path const &wt) {
         add_submodule(wt);
         commit_file(runner, wt / "sub", "committed");
       },
       std::nullopt},
      {"links",
       [&](fs::path const &wt) {
         fs::create_symlink(outside / "inner.txt", wt / "link");
         write_old(wt / "link", 14);
         // folder/inner.txt counts as deleted, although the path leads to a file.
         fs::remove_all(wt / "folder");
         fs::create_directory_symlink(outside, wt / "folder");
         write_old(wt / "folder", 12);
       },
       12},
      {"deleted-and-changed",
       [&](fs::path const &wt) {
         fs::remove(wt / "clean.txt");
         write_old(wt / "a.txt", 2);
       },
       2},
      {"deleted", [&](fs::path const &wt) { fs::remove(wt / "a.txt"); }, std::nullopt},
    };
    // Git prints real paths, and the temp folder of macOS is behind a link.
    auto const real_tmp = fs::canonical(tmp.path);
    auto const place = [&](std::string const &name) { return real_tmp / ("repo-" + name); };
    auto add = [&](std::string const &name) {
      (void)git_cmd(runner, repo,
                    {"worktree", "add", "-q", "-b", "wt/" + name, place(name).string()});
    };
    add("clean");
    for (auto const &c : cases) {
      add(c.name);
      c.change(place(c.name));
    }
    // Root may read every folder.
    bool const can_lock = ::geteuid() != 0;
    auto const locked = place("unreadable") / "locked";
    if (can_lock) {
      add("unreadable");
      write_old(place("unreadable") / "a.txt", 5);
      write_file(locked / "file", "now");
      fs::permissions(locked, fs::perms::none);
    }

    std::ostringstream out;
    std::ostringstream err_out;
    auto const res =
      shipkit::run_worktree_audit(runner, {repo, std::nullopt, false, false, 3.0}, out, err_out);
    if (can_lock) {
      fs::permissions(locked, fs::perms::owner_all);
    }
    expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
    auto check = [&](std::string const &name, bool dirty, std::optional<int> days) {
      auto const it = std::ranges::find(res->entries, std::optional<std::string>("wt/" + name),
                                        &shipkit::WorktreeAuditEntry::branch);
      expect(it != res->entries.end()) << name;
      expect(it->dirty == dirty) << name;
      expect(it->dirty_age_days.has_value() == days.has_value()) << name;
      if (days.has_value() && it->dirty_age_days.has_value()) {
        expect(static_cast<int>(*it->dirty_age_days) == *days) << name << *it->dirty_age_days;
      }
      std::string const note = !dirty ? ""
                               : days.has_value()
                                 ? std::format("; dirty (newest file {}d old)", *days)
                                 : "; dirty (age unknown)";
      expect(out.str().contains("worktree " + place(name).string() + note + "\n")) << name;
    };
    check("clean", false, std::nullopt);
    for (auto const &c : cases) {
      check(c.name, true, c.days);
    }
    if (can_lock) {
      check("unreadable", true, std::nullopt);
    }
    expect(!fs::exists(tmp.path / "ran")) << "the audit ran a command of another repository";

    // The doctor run has a time budget and looks at neither.
    runner.recorded.clear();
    auto const doctor =
      shipkit::run_worktree_audit(runner, {repo, std::nullopt, false, true, 3.0}, out, err_out);
    expect(doctor.has_value() && !doctor->stashes.has_value());
    // The report must not look as if there were no stashes.
    auto const json = glz::write_json(*doctor).value_or("");
    expect(json.contains("doctor_summary") && !json.contains("stashes")) << json;
    expect(!runner.recorded.empty());
    for (auto const &argv : runner.recorded) {
      expect(!std::ranges::contains(argv, std::string("status"))
             && !std::ranges::contains(argv, std::string("refs/stash")));
    }
  };

  "worktree audit lists the stashes and fails when git cannot read them"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("shipkit-audit-stashes");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    shipkit::SystemProcessRunner runner;
    auto const repo = tmp.path / "repo";
    (void)git_cmd(runner, tmp.path, {"init", "-q", "-b", "main", repo.string()});
    commit_file(runner, repo, "a.txt");
    (void)git_cmd(runner, repo, {"branch", "same"});
    (void)git_cmd(runner, repo, {"checkout", "-q", "-b", "topic"});
    commit_file(runner, repo, "b.txt");
    (void)git_cmd(runner, repo, {"checkout", "-q", "main"});
    (void)git_cmd(runner, repo, {"merge", "-q", "--no-ff", "-m", "merge topic", "topic"});
    auto const linked = tmp.path / "linked";
    (void)git_cmd(runner, repo, {"worktree", "add", "-q", "-b", "wt/linked", linked.string()});

    std::ostringstream out;
    std::ostringstream err_out;
    auto audit = [&](fs::path const &where, bool prune = false) {
      out.str("");
      return shipkit::run_worktree_audit(runner, {where, std::nullopt, prune, false, 3.0}, out,
                                         err_out);
    };
    auto const none = audit(repo);
    expect(none.has_value() && none->stashes.has_value() && none->stashes->empty());
    expect(out.str().contains("stashes: 0\n"));
    expect(glz::write_json(*none).value_or("").contains(R"("stashes":[])"));
    auto const bare = tmp.path / "bare.git";
    (void)git_cmd(runner, tmp.path, {"clone", "-q", "--bare", repo.string(), bare.string()});
    expect(audit(bare).has_value());
    {
      ScopedEnv trace("GIT_TRACE", "1"); // Git repeats its command line on stderr.
      expect(audit(repo).has_value());
    }
    // A ref below refs/stash is no stash, even when it is broken.
    (void)git_cmd(runner, repo, {"update-ref", "refs/stash/other", "HEAD"});
    auto const other = audit(repo);
    expect(other.has_value() && other->stashes.has_value() && other->stashes->empty());
    write_file(repo / ".git" / "refs" / "stash" / "other", "garbage\n");
    expect(audit(repo).has_value());
    fs::remove_all(repo / ".git" / "refs" / "stash");

    std::vector<std::string> const subjects{
      "three days", "colour \x1b[31m calf\xe9 \xc3\xa9 \xc2\x9b \xed\xa0\x80 \xe2\x82", "today"};
    std::vector<int> const days{3, 1, 0};
    for (std::size_t i = 0; i < subjects.size(); ++i) {
      ScopedEnv when("GIT_COMMITTER_DATE",
                     "@" + std::to_string(::time(nullptr) - (days[i] * 86400) - 3600) + " +0000");
      write_file(repo / "a.txt", subjects[i]);
      (void)git_cmd(runner, repo, {"stash", "push", "-q", "-m", subjects[i]});
    }
    // They belong to the repository, so every worktree shows the same list once.
    for (auto const &where : {repo, linked}) {
      auto const res = audit(where);
      expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
      expect(res.has_value() && res->stashes.has_value() && res->stashes->size() == std::size_t{3});
      if (!res.has_value() || !res->stashes.has_value() || res->stashes->size() != 3) {
        continue;
      }
      auto const &found = *res->stashes;
      expect(found[0].subject == "On main: today");
      // The control characters are gone, a valid letter stays and the rest is not UTF-8.
      expect(found[1].subject == "On main: colour  [31m calf? \xc3\xa9   ??? ??")
        << found[1].subject;
      expect(found[2].subject == "On main: three days");
      for (std::size_t i = 0; i < 3; ++i) {
        expect(static_cast<int>(found[i].age_days) == days[2 - i]);
        expect(found[i].commit
               == git_cmd(runner, repo, {"rev-parse", std::format("stash@{{{}}}", i)}));
      }
      expect(out.str().contains("stashes: 3\n"));
      expect(out.str().contains("   3d  On main: three days\n"));
    }

    // With all but a missing newest commit `git stash list` succeeds, and its list is too short.
    auto const git_dir = repo / ".git";
    auto object = [&](std::string const &stash) {
      auto const sha = git_cmd(runner, repo, {"rev-parse", stash});
      return git_dir / "objects" / sha.substr(0, 2) / sha.substr(2);
    };
    auto const log = git_dir / "logs" / "refs" / "stash";
    std::ifstream log_file(log, std::ios::binary);
    std::string entries((std::istreambuf_iterator<char>(log_file)),
                        std::istreambuf_iterator<char>());
    entries.resize(entries.rfind('\n', entries.size() - 2) + 1);
    std::vector<std::pair<fs::path, std::optional<std::string>>> const damages{
      {git_dir / "refs" / "stash", "garbage\n"},
      {log, ""},
      {log, entries}, // Without the newest one.
      {object("stash@{0}"), std::nullopt},
      {object("stash@{1}"), std::nullopt},
      {object("stash@{2}"), std::nullopt}};
    for (auto const &[broken, content] : damages) {
      auto const kept = tmp.path / "kept";
      fs::rename(broken, kept);
      if (content.has_value()) {
        write_file(broken, *content);
      }
      auto const res = audit(repo);
      expect(!res.has_value() && res.error().message.contains("cannot read the stashes"))
        << broken.string();
      // Pruning still does what it did before, then the run fails.
      expect(!audit(repo, true).has_value());
      expect(out.str().contains("kept: topic: ")) << out.str();
      fs::rename(kept, broken);
    }
    expect(audit(repo).has_value());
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

  "docs-only snapshot agreement"_test = [] {
    using Verdict = shipkit::DocsOnlyVerdict;
    struct Snapshot {
      std::string status;
      std::string conclusion;
    };
    std::vector<Snapshot> const target_states{
      {"in_progress", ""}, {"completed", "skipped"}, {"completed", "failure"}};
    auto job_json = [](int id, std::string const &name, Snapshot const &state) {
      return std::string(R"({"id":)") + std::to_string(id)
             + R"(,"run_id":7,"run_attempt":1,"head_sha":"head","name":")" + name
             + R"(","status":")" + state.status + R"(","conclusion":")" + state.conclusion
             + R"("})";
    };
    for (auto const &check : target_states) {
      for (auto const &job : target_states) {
        for (auto const &listed : target_states) {
          for (Snapshot const &attempt : std::vector<Snapshot>{
                 {"in_progress", ""}, {"completed", ""}, {"completed", "success"}}) {
            for (Snapshot const &classifier : std::vector<Snapshot>{
                   {"in_progress", ""}, {"completed", "success"}, {"completed", "failure"}}) {
              shipkit::CheckRun check_run{"Build", check.status, check.conclusion, 11, true};
              MockRunner runner;
              runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
                auto const args = shipkit::util::join(spec.argv, " ");
                if (args.ends_with("/jobs/11")) {
                  return {0, job_json(11, "Build", job), "", false};
                }
                if (args.ends_with("/attempts/1")) {
                  return {0,
                          R"({"id":7,"run_attempt":1,"head_sha":"head","conclusion":")"
                            + attempt.conclusion + R"(","status":")" + attempt.status + R"("})",
                          "", false};
                }
                if (args.ends_with("/jobs?per_page=100")) {
                  return {0,
                          R"([{"jobs":[)" + job_json(20, "Changes", classifier) + ","
                            + job_json(11, "Build", listed) + "]}]",
                          "", false};
                }
                expect(args.ends_with("--job 20 --log"));
                return {0, "Changes\tClassify changed paths\t2026-12-03T00:00:00Z docs_only=true\n",
                        "", false};
              };
              auto const agrees = attempt.status == "completed" && !attempt.conclusion.empty()
                                  && check.conclusion == "skipped" && job.conclusion == "skipped"
                                  && listed.conclusion == "skipped"
                                  && classifier.status == "completed";
              auto expected = Verdict::pending;
              if (agrees) {
                expected = classifier.conclusion == "success" ? Verdict::passed : Verdict::failed;
              }
              auto actual = shipkit::GitHubClient(runner, ".")
                              .docs_only_verdict("owner/repo", "head", check_run);
              expect(actual == expected)
                << attempt.status << attempt.conclusion << check.status << check.conclusion
                << job.status << job.conclusion << listed.status << listed.conclusion
                << classifier.status << classifier.conclusion;
            }
          }
        }
      }
    }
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
    write_file(main_repo / ".shipkit.toml",
               "[ship]\nallow_skipped_checks = true\n[hooks]\nship_gates = \"true\"\n");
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
    runner.tools_on_path = {"git", "gh", "sh", "hc"};
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv[0] == "hc" && spec.argv[1] == "ls") {
        return {0, "[]", "", false};
      }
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
    // Which of the gates and the push ran since the last call.
    auto const steps = [&] {
      std::string seen;
      for (auto const &argv : std::exchange(runner.recorded, {})) {
        if (argv == std::vector<std::string>{"sh", "-c", "true"}) {
          seen += "gates ";
        } else if (argv.front() == "git" && std::ranges::contains(argv, std::string("push"))) {
          seen += "push ";
        }
      }
      return seen;
    };
    (void)steps();
    for (std::string const missing : {"title", "empty title", "body"}) {
      auto opts = ship_opts;
      if (missing == "title") {
        opts.title.reset();
      } else if (missing == "body") {
        opts.body_file.reset();
      } else {
        opts.title = "";
      }
      auto const refused = shipkit::run_pr_ship(runner, opts, out, err_out);
      expect(!refused.has_value() && refused.error().code == shipkit::ExitCode::refused
             && refused.error().message
                  == "no open PR for wt/feat; pass --title and --body-file to open one")
        << missing;
      auto const ran = steps();
      expect(ran.empty()) << missing << ran;
    }

    auto ship_res = shipkit::run_pr_ship(runner, ship_opts, out, err_out);
    expect(ship_res.has_value()) << (ship_res.has_value() ? "" : ship_res.error().message);
    expect(ship_res->verdict == "GREEN");
    expect(ship_res->required_source == "head-check-runs");
    expect(ship_res->ready_command.find("--match-head-commit " + head) != std::string::npos);
    expect(steps() == "gates push ");

    {
      // With an open PR no title is needed, also when only the lookup after the push works.
      auto const usual = runner.handler;
      auto opts = ship_opts;
      opts.title.reset();
      opts.body_file.reset();
      for (bool const early_lookup : {true, false}) {
        bool pushed = early_lookup;
        runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
          pushed = pushed || std::ranges::contains(spec.argv, std::string("push"));
          if (!pushed && shipkit::util::join(spec.argv, " ").starts_with("gh pr list")) {
            return {1, "", "gh: Bad Gateway (HTTP 502)\n", false};
          }
          return usual(spec);
        };
        auto const again = shipkit::run_pr_ship(runner, opts, out, err_out);
        expect(again.has_value() && again->pr_number == 7)
          << (again.has_value() ? "" : again.error().message);
        expect(steps() == "gates push ");
      }
      runner.handler = usual;
    }

    {
      // A GitHub App token cannot read /user. The ship then takes git's noreply address, and
      // refuses a private one before the push without showing it.
      auto const signed_in = runner.handler;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (shipkit::util::join(spec.argv, " ") == "gh api user") {
          return {1, "", "gh: Resource not accessible by integration (HTTP 403)\n", false};
        }
        return signed_in(spec);
      };
      std::string const app = "123456+my-app[bot]@users.noreply.github.com";
      (void)git_cmd(real_runner, main_repo, {"config", "user.email", app});
      auto as_app = shipkit::run_pr_ship(runner, ship_opts, out, err_out);
      expect(as_app.has_value() && as_app->author_email == app)
        << (as_app.has_value() ? as_app->author_email : as_app.error().message);
      expect(as_app.has_value() && as_app->ready_command.ends_with("--author-email '" + app + "'"));

      std::string const address = "someone@example.com";
      (void)git_cmd(real_runner, main_repo, {"config", "user.email", address});
      runner.recorded.clear();
      std::ostringstream said;
      auto refused = shipkit::run_pr_ship(runner, ship_opts, said, said);
      expect(!refused.has_value() && refused.error().code == shipkit::ExitCode::refused);
      expect(!refused.has_value() && !(said.str() + refused.error().message).contains(address));
      expect(std::ranges::none_of(runner.recorded, [](std::vector<std::string> const &argv) {
        return std::ranges::find(argv, std::string("push")) != argv.end();
      }));
      (void)git_cmd(real_runner, main_repo, {"config", "--unset", "user.email"});
      runner.handler = signed_in;
    }

    struct VerdictCase {
      std::string check;
      std::string other;
      std::string changes;
      std::string output;
      int run;
      int attempt;
      bool same_head;
      bool green;
      int unavailable_polls = 0;
      bool actions_check = true;
      int unfinished_polls = 0;
      std::string step = "Classify changed paths";
      std::vector<std::string> eligible = {"Bootstrap Convergence", "Lint, Gates, and Tests"};
      std::string older = ""; // The result of an older run with the name of the skipped one.
    };
    auto const existing_pr = runner.handler;
    ship_opts.max_waits = 1;
    for (auto const &row : std::vector<VerdictCase>{
           {"skipped", "success", "success", "true", 7, 1, true, true},
           {"skipped",
            "success",
            "success",
            "true",
            7,
            1,
            true,
            false,
            0,
            true,
            0,
            "Classify changed paths",
            {"Bootstrap Convergence"}},
           {"skipped",
            "success",
            "success",
            "true",
            7,
            1,
            true,
            false,
            0,
            true,
            0,
            "Classify changed paths",
            {}},
           {"skipped",
            "success",
            "success",
            "true",
            7,
            1,
            true,
            false,
            0,
            true,
            0,
            "Classify changed paths",
            {"Lint, Gates, and Tests"},
            "failure"},
           {"skipped", "success", "success", "false", 7, 1, true, false},
           {"skipped", "success", "failure", "true", 7, 1, true, false},
           {"skipped", "success", "success", "true", 8, 1, true, false},
           {"skipped", "success", "success", "true", 7, 1, false, false},
           {"skipped", "success", "success", "true", 7, 2, true, false},
           {"success", "success", "", "", 0, 0, false, true},
           {"skipped", "failure", "success", "true", 7, 1, true, false},
           {"neutral", "success", "success", "true", 7, 1, true, false},
           {"skipped", "success", "success", "true", 7, 1, true, true, 1},
           {"skipped", "success", "success", "true", 7, 1, true, true, 0, true, 1},
           {"skipped", "success", "failure", "true", 7, 1, true, false, 0, true, 1},
           {"skipped", "success", "success", "true", 7, 1, true, false, 0, true, 2},
           {"skipped", "success", "success", "true", 7, 1, true, false, 0, true, 0, "Other step"},
           {"skipped", "success", "success", "false", 7, 1, true, false, 1},
           {"skipped", "success", "success", "true", 7, 1, true, false, 2},
           {"skipped", "success", "success", "true", 7, 1, true, false, 0, false},
           {"skipped", "success", "success",
            "true\nChanges\tClassify changed paths\t2026-12-03T00:00:01Z docs_only=true", 7, 1,
            true, false},
         }) {
      ship_opts.docs_only_skip_checks = row.eligible;
      int polls = 0;
      int log_reads = 0;
      std::ostringstream poll_output;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto args = shipkit::util::join(spec.argv, " ");
        auto ok = [](std::string json) -> shipkit::ProcessResult {
          return {0, std::move(json), "", false};
        };
        if (args.find("/check-runs?") != std::string::npos) {
          if (!args.contains("filter=all")) {
            ++polls; // The second request of a poll looks behind the skips.
          }
          auto sibling_status = polls <= row.unfinished_polls ? "in_progress" : "completed";
          return ok(
            std::string(R"({"check_runs":[{"id":11,"app":{"slug":")")
            + (row.actions_check ? "github-actions" : "other")
            + R"("},"name":"Lint, Gates, and Tests","status":"completed","conclusion":")"
            + row.check + R"("},{"id":12,"name":"tests","status":")" + sibling_status
            + R"(","conclusion":")" + row.other + R"("})"
            + (row.older.empty()
                 ? ""
                 : R"(,{"id":10,"name":"Lint, Gates, and Tests","status":"completed","conclusion":")"
                     + row.older + R"("})")
            + "]}");
        }
        if (args == "gh api repos/ray-manaloto/demo/actions/jobs/11") {
          return ok(
            R"({"id":11,"name":"Lint, Gates, and Tests","status":"completed","conclusion":"skipped","run_id":7,"run_attempt":1,"head_sha":")"
            + head + R"("})");
        }
        if (
          args
          == "gh api --paginate --slurp repos/ray-manaloto/demo/actions/runs/7/attempts/1/jobs?per_page=100") {
          return ok(
            R"([{"jobs":[{"id":11,"name":"Lint, Gates, and Tests","status":"completed","conclusion":"skipped","run_id":7,"run_attempt":1,"head_sha":")"
            + head + R"("},{"id":20,"name":"Changes","status":"completed","conclusion":")"
            + row.changes + R"(","run_id":)" + std::to_string(row.run) + R"(,"run_attempt":)"
            + std::to_string(row.attempt) + R"(,"head_sha":")" + (row.same_head ? head : "other")
            + R"("}]}])");
        }
        if (args == "gh api repos/ray-manaloto/demo/actions/runs/7/attempts/1") {
          return ok(std::string(R"({"id":7,"run_attempt":1,"conclusion":"success","head_sha":")")
                    + head + R"(","status":")"
                    + (polls <= row.unfinished_polls ? "in_progress" : "completed") + R"("})");
        }
        if (args == "gh run view 7 --repo ray-manaloto/demo --attempt 1 --job 20 --log") {
          if (++log_reads <= row.unavailable_polls) {
            return {1, "", "log not available", false};
          }
          return ok("Changes\t" + row.step
                    + "\t2026-12-03T00:00:00.1234567Z docs_only=" + row.output + "\n");
        }
        return existing_pr(spec);
      };
      auto result = shipkit::run_pr_ship(runner, ship_opts, poll_output, err_out);
      if (row.unfinished_polls > 0) {
        expect(polls == 2);
        expect(log_reads == (row.changes == "success" ? 2 - row.unfinished_polls : 0));
        expect(poll_output.str().find("required 0/2 complete") != std::string::npos);
      }
      if (row.unavailable_polls > 0) {
        expect(polls == 2 && log_reads == 2);
        expect(poll_output.str().find("waiting for docs-only evidence for Lint, Gates, and Tests")
               != std::string::npos);
        expect(poll_output.str().find("required 1/2 complete") != std::string::npos);
      }
      auto expected_error = row.unavailable_polls == 2 || row.unfinished_polls == 2 || row.run != 7
                                || row.attempt != 1 || !row.same_head
                              ? shipkit::ExitCode::timeout
                              : shipkit::ExitCode::check_failed;
      expect(row.green ? (result && result->verdict == "GREEN")
                       : (!result && result.error().code == expected_error))
        << row.check << row.other << row.output
        << (result ? result->verdict : result.error().message);
    }

    // Simulate merge on origin/main and verify pr land refuses without learn review, then succeeds.
    (void)git_cmd(real_runner, main_repo, {"merge", "-q", "--no-ff", "-m", "merge #7", "wt/feat"});
    std::string merged_sha = git_cmd(real_runner, main_repo, {"rev-parse", "HEAD"});
    (void)git_cmd(real_runner, main_repo, {"push", "-q", "origin", "main"});
    (void)git_cmd(real_runner, main_repo, {"reset", "--hard", "HEAD~1"});

    runner.handler = [&](shipkit::ProcessSpec const &request) {
      return merged_pr_response(real_runner, request, head, merged_sha);
    };

    shipkit::PrLandOptions land_opts;
    land_opts.cwd = feature;
    land_opts.no_herdr_tidy = true;
    auto missing_helper = shipkit::run_pr_land(runner, land_opts, out, err_out);
    expect(!missing_helper
           && missing_helper.error().message.find("shipkit-land-gh") != std::string::npos);
    runner.tools_on_path.emplace_back("shipkit-land-gh");
    auto blocked = shipkit::run_pr_land(runner, land_opts, out, err_out);
    expect(!blocked.has_value() && blocked.error().code == shipkit::ExitCode::refused);
    expect(!blocked && blocked.error().message.contains("no post-task-learn review"));
    expect(std::filesystem::is_directory(feature));
    expect(git_cmd(real_runner, main_repo, {"rev-parse", "refs/heads/wt/feat"}) == head);

    write_file(
      tmp.path / "state" / "agy-learn" / "reviews.jsonl",
      "{\"plan_id\":\"plan-feat\",\"outcome\":\"no_new_proposals\",\"timestamp_unix_ns\":1900000000000000000}\n");
    auto landed = shipkit::run_pr_land(runner, land_opts, out, err_out);
    expect(landed.has_value()) << (landed.has_value() ? "" : landed.error().message);
    expect(!std::filesystem::exists(feature));
    expect(git_cmd(real_runner, main_repo, {"branch", "--list", "wt/feat"}).empty());
    expect(
      std::filesystem::is_regular_file(main_repo / ".planning" / "plan-feat" / "task_plan.md"));
  };

  "pr ship tells allowed skips, other skips and failures apart"_test = [] {
    TempDir tmp("shipkit-skips");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv no_sleep("SHIPKIT_NO_SLEEP", "1");
    ScopedEnv no_required("PR_SHIP_REQUIRED", std::nullopt);
    ScopedEnv no_required_either("SHIPKIT_REQUIRED_CHECKS", std::nullopt);
    shipkit::SystemProcessRunner real;
    auto const origin = tmp.path / "origin.git";
    auto const repo = tmp.path / "repo";
    (void)git_cmd(real, tmp.path, {"init", "-q", "--bare", origin.string()});
    (void)git_cmd(real, tmp.path, {"init", "-q", "-b", "wt/feat", repo.string()});
    (void)git_cmd(real, repo, {"remote", "add", "origin", origin.string()});
    commit_file(real, repo, ".gitignore", ".shipkit.toml\n");
    auto const head = git_cmd(real, repo, {"rev-parse", "HEAD"});

    struct Run {
      std::string name;
      std::string conclusion; // Empty for a run that is not finished.
      // From an attempt that was run again. GitHub lists it only with filter=all.
      bool replaced = false;
      // 0: GitHub does not say it. -1: a check of another app.
      int workflow = 1;
      // Its run is started again between two requests, so only the first answer lists it.
      bool vanishes = false;
      bool no_suite = false; // GitHub does not say which suite it is from.
    };
    using Names = std::vector<std::string>;
    struct Case {
      std::string setting;
      std::vector<Run> runs; // The newest first, as GitHub lists them.
      std::string verdict;
      Names says;
      Names never_says;
      std::optional<Names> docs_only;
      bool allow_skipped = false; // The command line option.
      int named_late = 0; // GitHub names workflow 0 after so many questions.
      std::string fails = {}; // The part of a request that GitHub refuses.
    };
    std::string const red = "RED";
    std::string const green = "GREEN";
    std::string const waits = "TIMEOUT";
    std::string const list = "allow_skipped_checks = [\"bot\", \"retry, all\"]\n";
    std::string const every = "allow_skipped_checks = true\n";
    std::string const by_name = "`[ship] allow_skipped_checks`";
    std::string const required = "`[ship] required_checks`";
    std::string const typo = "no check run on this head has that name";
    std::string const each = "several workflows have a check of this name, and each has to pass: ";
    std::string const unread = "waiting: GitHub does not say which workflow";
    std::vector<Case> const cases{
      // The three cases of the issue: an expected skip, an unexpected one, a failure beside one.
      {list,
       {{"ci", "success"}, {"bot", "neutral"}, {"retry, all", "skipped"}},
       green,
       {"required 3/3 complete, skipped or neutral, allowed: bot (neutral); retry, all (skipped)\n",
        required},
       {"failed", typo, "not allowed"}},
      {list,
       {{"ci", "success"}, {"deploy", "skipped"}, {"bot", "skipped"}, {"lint", "neutral"}},
       red,
       {"required 4/4 complete, skipped or neutral, not allowed: deploy (skipped); lint (neutral)"
        ", skipped or neutral, allowed: bot (skipped)\n",
        by_name, "no check failed"},
       {", failed:"}},
      {list,
       {{"ci", "failure"}, {"bot", "skipped"}},
       red,
       {"complete, failed: ci (failure), skipped or neutral, allowed: bot (skipped)\n"},
       {by_name, "no check failed"}},
      // Without a list everything stays as it was, except for the text.
      {"",
       {{"ci", "success"}, {"bot", "skipped"}},
       red,
       {"complete, skipped or neutral, not allowed: bot (skipped)\n", by_name, required},
       {", failed:"}},
      {every, {{"ci", "success"}, {"other", "neutral"}}, green, {"allowed: other (neutral)"}, {}},
      {"required_checks = [\"ci\"]\n",
       {{"ci", "success"}, {"bot", "skipped"}},
       green,
       {"required 1/1 complete\n"},
       {required, "skipped"}},
      {"required_checks = [\"ci\"]\n",
       {{"ci", "skipped"}},
       red,
       {"not allowed: ci (skipped)", by_name},
       {required}},
      // A listed name excuses a skip and nothing else.
      {list, {{"bot", "failure"}}, red, {", failed: bot (failure)"}, {by_name}},
      {list, {{"bot", "cancelled"}}, red, {", failed: bot (cancelled)"}, {}},
      {list, {{"bot", "timed_out"}}, red, {", failed: bot (timed_out)"}, {}},
      {list, {{"bot", "action_required"}}, red, {", failed: bot (action_required)"}, {}},
      {list, {{"bot", ""}}, waits, {"required 0/1 complete\n"}, {}},
      // Two runs with one name: a skip never hides the other one.
      {list,
       {{"bot", "skipped"}, {"bot", "success"}},
       green,
       {"allowed: bot (skipped; older run: success)"},
       {}},
      {list,
       {{"bot", "success"}, {"bot", "skipped"}},
       green,
       {"more than one run: bot (success; older run: skipped)"},
       {"allowed"}},
      {list,
       {{"bot", "skipped"}, {"bot", "failure"}},
       red,
       {", failed: bot (skipped; older run: failure)"},
       {"allowed"}},
      {list,
       {{"bot", "failure"}, {"bot", "skipped"}},
       red,
       {", failed: bot (failure; older run: skipped)"},
       {"allowed"}},
      {list, {{"bot", "skipped"}, {"bot", ""}}, waits, {"required 0/1 complete\n"}, {}},
      {list,
       {{"bot", "neutral"}, {"bot", "skipped"}, {"bot", "failure"}},
       red,
       {", failed: bot (neutral; older runs: skipped, failure)"},
       {}},
      {list,
       {{"ci", "success"}, {"bot", "neutral"}, {"bot", "skipped"}},
       green,
       {"allowed: bot (neutral; older run: skipped)"},
       {}},
      {every,
       {{"other", "skipped"}, {"other", "failure"}},
       red,
       {", failed: other (skipped; older run: failure)"},
       {}},
      {"",
       {{"bot", "skipped"}, {"bot", "success"}},
       red,
       {"not allowed: bot (skipped; older run: success)"},
       {}},
      {"",
       {{"bot", "success"}, {"bot", "skipped"}},
       green,
       {"more than one run: bot (success; older run: skipped)"},
       {}},
      // A skipped rerun does not hide the attempt it replaced.
      {list,
       {{"bot", "skipped"}, {"ci", "success"}, {"bot", "failure", true}},
       red,
       {", failed: bot (skipped; older run: failure)"},
       {by_name}},
      {list,
       {{"bot", "skipped"}, {"bot", "success"}, {"bot", "failure", true}},
       green,
       {"allowed: bot (skipped; older runs: success, failure)"},
       {}},
      {"",
       {{"bot", "skipped"}, {"bot", "failure", true}},
       red,
       {"failed on this head: bot (skipped; older run: failure)"},
       {by_name, "no check failed"}},
      {every,
       {{"report", "skipped"}, {"build", "success"}, {"report", "failure", true}},
       red,
       {", failed: report (skipped; older run: failure)"},
       {}},
      // One name from two workflows: each has to pass, whichever is newer.
      {"",
       {{"ci", "success", false, 1}, {"ci", "failure", false, 2}},
       red,
       {"required 1/1 complete\n", each + "ci in .github/workflows/2.yml (failure)\n"},
       {"no check failed", by_name}},
      {"",
       {{"ci", "failure", false, 1}, {"ci", "success", false, 2}},
       red,
       {", failed: ci (failure; older run: success)\n"},
       {}},
      {"required_checks = [\"ci\"]\n",
       {{"ci", "success", false, 1}, {"lint", "failure"}, {"ci", "cancelled", false, 2}},
       red,
       {each + "ci in .github/workflows/2.yml (cancelled)\n"},
       {}},
      {"required_checks = [\"ci\"]\n",
       {{"ci", "success", false, 1}, {"ci", "", false, 2}},
       waits,
       {each + "ci in .github/workflows/2.yml (in_progress)\n"},
       {}},
      {"", {{"ci", "success", false, 1}, {"ci", "success", false, 2}}, green, {}, {each}},
      // Each workflow has the same rule for skips as a single one.
      {"",
       {{"bot", "success", false, 1}, {"bot", "skipped", false, 2}},
       red,
       {each + "bot in .github/workflows/2.yml (skipped)\n", by_name, "no check failed"},
       {}},
      {list, {{"bot", "success", false, 1}, {"bot", "skipped", false, 2}}, green, {}, {each}},
      {list,
       {{"bot", "success", false, 1}, {"bot", "skipped", false, 2}, {"bot", "failure", true, 2}},
       red,
       {each + "bot in .github/workflows/2.yml (skipped; older run: failure)\n"},
       {by_name}},
      {list,
       {{"bot", "skipped", false, 1}, {"bot", "success", false, 1}, {"bot", "failure", false, 2}},
       red,
       {each + "bot in .github/workflows/2.yml (failure)\n"},
       {}},
      {list,
       {{"bot", "success", false, 1}, {"bot", "skipped", false, -1}},
       red,
       {each + "bot in another app, suite 101 (skipped)\n"},
       {by_name},
       Names{"bot"}},
      {list,
       {{"bot", "success", false, 1}, {"bot", "skipped", false, 2}},
       waits,
       {each + "docs-only evidence for bot in .github/workflows/2.yml (skipped)\n"},
       {},
       Names{"bot"}},
      // A request that fails is never READY. All attempts are read only for a skip.
      {"",
       {{"ci", "success", false, 1}, {"ci", "success", false, 2}},
       waits,
       {each + "ci (waiting: ", "HTTP 403"},
       {},
       {},
       false,
       0,
       "/actions/runs?"},
      {"",
       {{"ci", "success", false, 1}, {"ci", "success", false, 2}},
       green,
       {},
       {each},
       {},
       false,
       0,
       "filter=all"},
      {list,
       {{"bot", "success", false, 1}, {"bot", "skipped", false, 2}},
       waits,
       {each + "bot (waiting: ", "HTTP 403"},
       {},
       {},
       false,
       0,
       "filter=all"},
      // In one workflow the newer run replaces the older one, also when that was cancelled.
      {"", {{"ci", "success"}, {"ci", "cancelled"}}, green, {}, {each}},
      {"",
       {{"ci", "success", false, 1}, {"ci", "success", false, 2}, {"ci", "failure", false, 1}},
       green,
       {},
       {each}},
      // When GitHub does not say which workflow a run is from, wait. It can say so later.
      {"",
       {{"ci", "success", false, 1}, {"ci", "success", false, 0}},
       waits,
       {each + "ci (" + unread},
       {}},
      {"",
       {{"ci", "success", false, 1}, {"ci", "success", false, 0}},
       green,
       {each + "ci (" + unread},
       {},
       {},
       false,
       1},
      // A check of another app has no workflow. It counts by itself, and nobody waits for a name.
      {"", {{"ci", "success", false, 1}, {"ci", "success", false, -1}}, green, {}, {each}},
      {"",
       {{"ci", "success", false, -1}, {"ci", "success", false, -2}},
       green,
       {},
       {each},
       {},
       false,
       0,
       "/actions/runs?"},
      {"",
       {{"ci", "success", false, 1}, {"ci", "failure", false, -1}},
       red,
       {each + "ci in another app, suite 101 (failure)\n"},
       {unread}},
      // Without a suite nobody knows whether two checks belong together (#150). One alone is clear.
      {"",
       {{"ci", "success", false, 1, false, true}, {"ci", "failure", false, 2, false, true}},
       waits,
       {each + "ci (" + unread},
       {}},
      {"",
       {{"ci", "success", false, -1, false, true}, {"ci", "failure", false, -1, false, true}},
       waits,
       {each + "ci (" + unread},
       {}},
      {"",
       {{"ci", "success", false, 1}, {"ci", "success", false, -1, false, true}},
       waits,
       {each + "ci (" + unread},
       {}},
      {"", {{"ci", "success", false, 1, false, true}}, green, {}, {each}},
      // A failure counts although its run is started again before the next request (#138).
      {"",
       {{"lint", "success", false, 3},
        {"tests", "failure", false, 2, true},
        {"deploy", "success", true, 1}},
       red,
       {", failed: tests (failure)\n"},
       {}},
      {"",
       {{"deploy", "success", false, 1},
        {"tests", "failure", false, 2, true},
        {"lint", "success", false, 3},
        {"deploy", "success", true, 1}},
       red,
       {", failed: tests (failure)\n"},
       {}},
      {"required_checks = [\"tests\"]\n",
       {{"tests", "success", false, 3},
        {"tests", "failure", false, 2, true},
        {"tests", "success", true, 1}},
       red,
       {each + "tests in .github/workflows/2.yml (failure)\n"},
       {}},
      // Another run of the same workflow. The newer result counts.
      {list,
       {{"bot", "skipped"}, {"bot", "failure", true}, {"bot", "success"}},
       red,
       {", failed: bot (skipped; older runs: failure, success)"},
       {}},
      {list,
       {{"bot", "skipped"}, {"bot", "success", true}, {"bot", "failure"}},
       green,
       {"allowed: bot (skipped; older runs: success, failure)"},
       {}},
      // But a replaced run is no check of its own: the new attempt may name its checks otherwise,
      // or not have started them yet.
      {"",
       {{"build a", "success"}, {"build <name>", "skipped", true}, {"gate", "failure", true}},
       green,
       {"required 1/1 complete\n"},
       {}},
      {list,
       {{"bot", "skipped"}, {"build", "success"}, {"gate", "failure", true}},
       green,
       {"required 2/2 complete, skipped or neutral, allowed: bot (skipped)\n"},
       {"gate"}},
      {"required_checks = [\"tests\"]\n",
       {{"build", ""}, {"tests", "success", true}, {"build", "failure", true}},
       waits,
       {"required 0/1 complete, no check run yet: tests\n"},
       {}},
      // The same beside a skip, which makes shipkit read the replaced attempts.
      {"required_checks = [\"lint\", \"tests\"]\nallow_skipped_checks = [\"lint\"]\n",
       {{"lint", "skipped"}, {"tests", "success", true}},
       waits,
       {"required 1/2 complete, skipped or neutral, allowed: lint (skipped)"
        ", no check run yet: tests\n"},
       {}},
      {"required_checks = [\"tests\"]\n",
       {{"build", ""}, {"tests", "failure", true}},
       waits,
       {"no check run yet: tests\n"},
       {}},
      // Skips finish at once. READY needs a check that did something.
      {list,
       {{"bot", "skipped"}},
       waits,
       {"allowed: bot (skipped), no check run yet: any check that is not skipped\n"},
       {}},
      {every, {{"bot", "skipped"}}, green, {}, {}},
      // F1 and F2: a skip can follow from a failure, so the advice is not to allow it.
      {"required_checks = [\"ci\"]\n",
       {{"ci", "skipped"}, {"build", "failure"}},
       red,
       {"not allowed: ci (skipped)", "failed on this head: build (failure)"},
       {by_name, "no check failed"}},
      {"",
       {{"bot", "skipped"}, {"bot", "failure"}},
       red,
       {"failed on this head: bot (skipped; older run: failure)"},
       {by_name, "no check failed"}},
      {"",
       {{"bot", "skipped"}, {"ci", "success"}, {"ci", "failure"}},
       red,
       {by_name, "no check failed"},
       {"failed on this head"}},
      // A name no check has is probably mistyped.
      {"allow_skipped_checks = [\"Bot\"]\n", {{"ci", "success"}}, green, {"\"Bot\"", typo}, {}},
      // The docs-only option switches off "all" but not the names, and wants its proof.
      {every, {{"ci", "success"}, {"bot", "skipped"}}, red, {"not allowed: bot"}, {}, Names{}},
      {list, {{"ci", "success"}, {"bot", "skipped"}}, green, {"allowed: bot"}, {}, Names{}},
      {list, {{"bot", "skipped", false, -1}}, red, {"not allowed: bot"}, {by_name}, Names{"bot"}},
      {list, {{"bot", "skipped"}}, waits, {"no check run yet"}, {}, Names{}, true},
    };
    for (auto const &row : cases) {
      write_file(repo / ".shipkit.toml", "[ship]\n" + row.setting);
      std::string runs;
      std::string latest;
      std::string later; // The list after the first request.
      std::string workflows;
      std::string late_workflows;
      std::map<std::pair<std::string, int>, std::size_t> rerun_suite;
      std::map<std::string, int> listed;
      int lists = 0;
      int questions = 0;
      auto id = row.runs.size();
      for (auto const &run : row.runs) {
        // A rerun stays in its suite.
        auto const suite =
          run.replaced
            ? rerun_suite.try_emplace({run.name, run.workflow}, 100 + id).first->second
            : rerun_suite.insert_or_assign({run.name, run.workflow}, 100 + id).first->second;
        auto const json = std::format(
          R"({{"id":{},"app":{{"slug":"{}"}},"check_suite":{},"name":"{}","status":"{}","conclusion":{}}})",
          id--, run.workflow < 0 ? "other" : "github-actions",
          run.no_suite ? "null" : std::format(R"({{"id":{}}})", suite), run.name,
          run.conclusion.empty() ? "in_progress" : "completed",
          run.conclusion.empty() ? "null" : "\"" + run.conclusion + "\"");
        auto const add = [](std::string &to, std::string const &item) {
          to += (to.empty() ? "" : ",") + item;
        };
        add(runs, json);
        if (!run.replaced) {
          ++listed[run.name];
          add(latest, json);
          if (!run.vanishes) {
            add(later, json);
          }
        }
        // One run to a page, and all workflows have the same display name.
        auto const page = std::format(
          R"({{"workflow_runs":[{{"check_suite_id":{},"path":".github/workflows/{}.yml","name":"CI"}}]}})",
          suite, run.workflow);
        if (run.workflow > 0) {
          add(workflows, page);
        }
        if (run.workflow >= 0) {
          add(late_workflows, page);
        }
      }
      MockRunner runner;
      runner.fake_now = std::chrono::steady_clock::time_point{};
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (spec.argv[0] != "gh") {
          return real.run(spec);
        }
        auto const args = shipkit::util::join(spec.argv, " ");
        if (args.contains("repo view")) {
          return {0, R"({"nameWithOwner":"o/demo","defaultBranchRef":{"name":"main"}})", "", false};
        }
        if (args == "gh api repos/o/demo") {
          return {0, R"({"allow_auto_merge":false})", "", false};
        }
        if (args.contains("pr list")) {
          return {0, R"([{"number":7}])", "", false};
        }
        if (args.contains("pr view")) {
          return {
            0,
            R"({"state":"OPEN","url":"https://github.com/o/demo/pull/7","headRefName":"wt/feat","baseRefName":"main","headRefOid":")"
              + head + R"(","mergeCommit":null,"commits":[],"autoMergeRequest":null})",
            "", false};
        }
        if (!row.fails.empty() && args.contains(row.fails)) {
          questions += args.contains("/actions/runs?") ? 1 : 0;
          return {1, "", "gh: Resource not accessible by integration (HTTP 403)", false};
        }
        if (args.contains("/check-runs")) {
          auto const &list = lists++ == 0 ? latest : later;
          return {0, R"({"check_runs":[)" + (args.contains("filter=all") ? runs : list) + "]}", "",
                  false};
        }
        if (args.contains("/actions/runs?")) {
          expect(args.contains("--paginate") && args.contains("head_sha=" + head)) << args;
          bool const names_all = row.named_late > 0 && questions >= row.named_late;
          ++questions;
          return {0, "[" + (names_all ? late_workflows : workflows) + "]", "", false};
        }
        return {0, "[]", "", false};
      };
      shipkit::PrShipOptions opts;
      opts.cwd = repo;
      opts.author_email = "1+o@users.noreply.github.com";
      opts.max_waits = 1;
      opts.docs_only_skip_checks = row.docs_only;
      opts.allow_skipped_checks = row.allow_skipped;
      std::ostringstream said;
      auto const res = shipkit::run_pr_ship(runner, opts, said, said);
      auto const text = said.str() + (res.has_value() ? "" : res.error().message);
      auto const label = row.setting + runs + "\n" + text;
      if (row.verdict == green) {
        expect(res.has_value() && res->verdict == green) << label;
      } else {
        expect(!res.has_value()
               && res.error().code
                    == (row.verdict == red ? shipkit::ExitCode::check_failed
                                           : shipkit::ExitCode::timeout))
          << label;
      }
      expect(questions == 0
             || std::ranges::any_of(listed | std::views::values, [](int n) { return n > 1; }))
        << "needless question\n"
        << label;
      for (auto const &part : row.says) {
        expect(text.contains(part)) << part << " is missing in\n" << label;
      }
      for (auto const &part : row.never_says) {
        expect(!text.contains(part)) << part << " is unexpected in\n" << label;
      }
    }
  };

  "land reports only a leading helper diagnostic and does not retry it"_test = [] {
    ScopedEnv no_sleep("SHIPKIT_NO_SLEEP", "1");
    std::string const line = "shipkit-land-gh: no lease for demo";
    for (std::string const detail : {"shipkit-land-gh: no lease for demo\r\nhidden",
                                     "hidden\nshipkit-land-gh: also hidden", ""}) {
      MockRunner runner;
      runner.handler = [&](shipkit::ProcessSpec const &) -> shipkit::ProcessResult {
        return {1, "shipkit-land-gh: hidden stdout", detail, false};
      };
      auto result = shipkit::GitHubClient(runner, ".", "shipkit-land-gh").detect_repo();
      if (detail.starts_with(line)) {
        expect(!result && result.error().code == shipkit::ExitCode::refused
               && result.error().message == line);
        expect(runner.recorded.size() == 1U);
      } else {
        expect(!result && result.error().code == shipkit::ExitCode::api_unavailable
               && !result.error().message.contains("hidden"));
        expect(runner.recorded.size() == 3U);
      }
    }
  };

  "a landing hands MISE_DATA_DIR to gh in the pull and in land_post"_test = [] {
    TempDir tmp("shipkit-land-mise");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
    shipkit::SystemProcessRunner real;
    auto const upstream = tmp.path / "upstream";
    auto const local = tmp.path / "local";
    auto const topic = tmp.path / "topic";
    (void)git_cmd(real, tmp.path, {"init", "-q", "-b", "main", upstream.string()});
    commit_file(real, upstream, ".gitignore", "mise.local.toml\n");
    (void)git_cmd(real, tmp.path, {"clone", "-q", upstream.string(), local.string()});
    (void)git_cmd(real, local, {"worktree", "add", "-q", "-b", "wt/feat", topic.string()});
    auto const head = git_cmd(real, topic, {"rev-parse", "HEAD"});
    commit_file(real, upstream, "merged.txt");
    auto const merged = git_cmd(real, upstream, {"rev-parse", "HEAD"});
    write_file(topic / "mise.local.toml", "[env]\nPLAN_ID = \"plan-feat\"\n");
    write_file(
      shipkit::reviews_ledger_path(),
      R"({"plan_id":"plan-feat","outcome":"no_new_proposals","timestamp_unix_ns":1900000000000000000})"
      "\n");

    // Like a mise wrapper, this gh works only when it can find the mise data directory. Git
    // starts it during the pull, as it does a credential helper.
    auto const calls = tmp.path / "calls";
    write_script(tmp.path / "bin" / "gh",
                 "test -n \"$MISE_DATA_DIR\" || { echo 'gh: no mise data' >&2; exit 1; }\n"
                 "echo \"$1 $MISE_DATA_DIR\" >> '"
                   + calls.string()
                   + "'\n"
                     "test \"$1\" = upload-pack || exit 0\n"
                     "shift\nexec git upload-pack \"$@\"\n");
    (void)git_cmd(real, local, {"config", "remote.origin.uploadpack", "gh upload-pack"});
    write_file(local / ".shipkit.toml", "[hooks]\nland_post = \"gh land-post\"\n");
    ScopedEnv path("PATH", (tmp.path / "bin").string() + ":" + std::getenv("PATH"));

    shipkit::SystemProcessRunner landing(true);
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) {
      return merged_pr_response(landing, spec, head, merged);
    };
    shipkit::PrLandOptions opts;
    opts.cwd = topic;
    opts.no_herdr_tidy = true;
    opts.no_audit_warn = true;
    std::ostringstream out, errors;
    {
      ScopedEnv no_data("MISE_DATA_DIR", std::nullopt);
      auto refused = shipkit::run_pr_land(runner, opts, out, errors);
      expect(!refused && refused.error().message.contains("no mise data"));
      expect(std::filesystem::exists(topic));
    }
    ScopedEnv data("MISE_DATA_DIR", "/opt/mise");
    auto landed = shipkit::run_pr_land(runner, opts, out, errors);
    expect(landed.has_value()) << (landed.has_value() ? "" : landed.error().message);
    expect(landed.has_value() && landed->warnings.empty()) << errors.str();
    std::ostringstream seen;
    seen << std::ifstream(calls).rdbuf();
    expect(seen.str() == "upload-pack /opt/mise\nland-post /opt/mise\n") << seen.str();
  };

  "pr land waits a limited time for the landing lock"_test = [] {
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    for (std::string const mode :
         {"free", "released", "held", "landed meanwhile", "cancelled", "link"}) {
      TempDir tmp("shipkit-land-lock");
      ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
      shipkit::SystemProcessRunner real;
      auto const upstream = tmp.path / "upstream";
      auto const local = tmp.path / "local";
      auto const topic = tmp.path / "topic";
      (void)git_cmd(real, tmp.path, {"init", "-q", "-b", "main", upstream.string()});
      commit_file(real, upstream, ".gitignore", "mise.local.toml\n.shipkit.toml\n");
      (void)git_cmd(real, tmp.path, {"clone", "-q", upstream.string(), local.string()});
      (void)git_cmd(real, local, {"worktree", "add", "-q", "-b", "wt/feat", topic.string()});
      auto const head = git_cmd(real, topic, {"rev-parse", "HEAD"});
      commit_file(real, upstream, "merged.txt");
      auto const merged = git_cmd(real, upstream, {"rev-parse", "HEAD"});
      auto const posted = tmp.path / "posted";
      write_file(local / ".shipkit.toml",
                 "[hooks]\nland_post = \"touch '" + posted.string() + "'\"\n");

      auto const lock_path = std::filesystem::canonical(local) / ".git" / "shipkit-land.lock";
      int holder = -1;
      if (mode == "link") {
        std::filesystem::create_symlink(tmp.path / "elsewhere", lock_path);
      } else if (mode != "free") {
        holder = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        expect(holder >= 0 && ::flock(holder, LOCK_EX | LOCK_NB) == 0);
      }
      MockRunner runner;
      auto const start = std::chrono::steady_clock::time_point{};
      runner.fake_now = start;
      runner.handler = [&](shipkit::ProcessSpec const &spec) {
        return merged_pr_response(real, spec, head, merged);
      };
      // In a self-landing the caller is another process. It is gone once it has been reaped.
      pid_t const caller = ::fork();
      if (caller == 0) {
        ::pause();
        ::_exit(0);
      }
      ScopedEnv handoff("SHIPKIT_LAND_CALLER", std::to_string(caller));
      auto const end_caller = [&] {
        ::kill(caller, SIGKILL);
        ::waitpid(caller, nullptr, 0);
      };
      int pauses = 0;
      runner.on_pause = [&] {
        if (++pauses == 3 && mode != "held") {
          if (mode == "cancelled") {
            end_caller();
          }
          if (mode == "landed meanwhile") {
            (void)git_cmd(real, local, {"worktree", "remove", topic.string()});
          }
          expect(::flock(holder, LOCK_UN) == 0);
        }
      };
      shipkit::PrLandOptions opts;
      opts.cwd = topic;
      opts.skip_learn_check = true;
      opts.no_herdr_tidy = true;
      opts.no_audit_warn = true;
      std::ostringstream out, errors;
      auto const landed = shipkit::run_pr_land(runner, opts, out, errors);
      if (holder >= 0) {
        ::close(holder);
      }
      if (mode != "cancelled") {
        end_caller();
      }
      auto const label = mode + ": " + out.str() + (landed ? "" : landed.error().message);
      bool const lands = mode == "free" || mode == "released";
      bool const waits = mode != "free" && mode != "link";
      expect(landed.has_value() == lands) << label;
      expect(std::filesystem::exists(posted) == lands) << label;
      bool const refused = mode == "held" || mode == "cancelled" || mode == "link";
      expect(std::filesystem::exists(topic) == refused) << label;
      auto const notice = "pr:land: waiting up to 30 seconds for " + lock_path.string() + "\n";
      auto const first = out.str().find(notice);
      expect((first != std::string::npos) == waits) << label;
      expect(!waits || out.str().find("waiting", first + notice.size()) == std::string::npos)
        << label;
      expect(pauses == (mode == "held" ? 150 : waits ? 3 : 0)) << label << pauses;
      if (mode == "held") {
        expect(*runner.fake_now - start == std::chrono::seconds{30}) << label;
      }
      expect((git_cmd(real, local, {"rev-parse", "main"}) == merged) == lands) << label;
      if (refused) {
        expect(!landed && landed.error().code == shipkit::ExitCode::refused
               && landed.error().message.contains("landing lock " + lock_path.string()))
          << label;
      }
      if (mode == "landed meanwhile") {
        expect(!landed && landed.error().message.contains("cannot find registered worktree"))
          << label;
      }
    }
  };

  "pr land cleans up only the verified squash head"_test = [] {
    TempDir tmp("shipkit-squash");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
    shipkit::SystemProcessRunner real;
    auto const upstream = tmp.path / "upstream";
    auto const source = tmp.path / "source";
    (void)git_cmd(real, tmp.path, {"init", "-q", "-b", "main", upstream.string()});
    commit_file(real, upstream, ".gitignore", ".planning\nmise.local.toml\nscratch/\n");
    auto const base = git_cmd(real, upstream, {"rev-parse", "HEAD"});
    (void)git_cmd(real, upstream, {"worktree", "add", "-q", "-b", "source", source.string()});
    commit_file(real, source, "squashed.txt");
    auto const head = git_cmd(real, source, {"rev-parse", "HEAD"});
    (void)git_cmd(real, upstream, {"merge", "-q", "--squash", "source"});
    (void)git_cmd(real, upstream, {"commit", "-q", "-m", "squash #7"});
    auto const merged = git_cmd(real, upstream, {"rev-parse", "HEAD"});
    commit_file(real, upstream, "unrelated.txt");
    auto const later = git_cmd(real, upstream, {"rev-parse", "HEAD"});
    expect(head != merged && merged != later);
    write_file(
      shipkit::reviews_ledger_path(),
      R"({"plan_id":"plan-feat","outcome":"no_new_proposals","timestamp_unix_ns":1900000000000000000})"
      "\n");

    for (std::string const mode : {"success",
                                   "advanced",
                                   "missing merge",
                                   "dirty",
                                   "locked",
                                   "occupied",
                                   "rebase",
                                   "bisect",
                                   "update-refs",
                                   "moved during pull",
                                   "moved during scan",
                                   "switched",
                                   "moved at delete",
                                   "new checkout",
                                   "failed rescan",
                                   "checkout at delete",
                                   "recreated",
                                   "restore collision",
                                   "link to scratch",
                                   "link to other plan",
                                   "other plan in main",
                                   "same plan in main",
                                   "off base other plan",
                                   "loose file",
                                   "loose link",
                                   "planning is a file",
                                   "active plan only",
                                   "second plan",
                                   "off base second plan",
                                   "second plan differs",
                                   "lock file",
                                   "merge with a stash",
                                   "hidden edit",
                                   "hidden edit after the copy",
                                   "edit after the copy",
                                   "new plan after the copy",
                                   "git refuses after the copy",
                                   "linked planning",
                                   "dangling planning",
                                   "unknown tracked files",
                                   "dirty base",
                                   "base ahead",
                                   "off base",
                                   "off base dirty",
                                   "off base ahead",
                                   "off base missing merge",
                                   "off base occupied"}) {
      bool const off_base = mode.starts_with("off base");
      bool const success = mode == "success" || mode == "off base" || mode == "off base dirty"
                           || mode == "same plan in main" || mode == "active plan only"
                           || mode.ends_with("second plan");
      bool const concurrent_checkout = mode == "checkout at delete" || mode == "restore collision";
      bool const new_owner = mode == "recreated" || mode == "restore collision";
      auto const root = tmp.path / mode;
      auto const local = root / "local";
      auto const topic = root / "topic";
      auto const other = root / "other";
      auto const plan = std::filesystem::path(".planning/plan-feat/task_plan.md");
      auto const ref = "refs/heads/wt/feat";
      (void)git_cmd(real, tmp.path, {"clone", "-q", upstream.string(), local.string()});
      (void)git_cmd(real, local, {"worktree", "add", "-q", "-b", "wt/feat", topic.string(), head});
      expect(git_cmd(real, topic, {"for-each-ref", "--format=%(upstream)", ref}).empty());
      (void)git_cmd(real, topic, {"config", "branch.wt/feat.description", "land me"});
      write_file(topic / "mise.local.toml", "[env]\nPLAN_ID = \"plan-feat\"\n");
      write_file(topic / plan, "# squash plan\n");
      // Ignored files that a plan links to. Landing saves only its own plan folder.
      std::string const linked =
        mode == "link to scratch" ? "scratch/data.md" : ".planning/plan-other/data.md";
      if (mode.starts_with("link to")) {
        write_file(topic / linked, "only copy");
        std::filesystem::create_symlink("../../" + linked,
                                        (topic / plan).parent_path() / "data.md");
      }
      // A plan of the same name that is there already.
      auto const kept_plan = (off_base ? local / ".git" : local) / plan;
      if (mode == "same plan in main") {
        write_file(kept_plan, "# squash plan\n");
      } else if (mode == "other plan in main" || mode == "off base other plan") {
        write_file(kept_plan, "# older plan\n");
        write_file(kept_plan.parent_path() / "only-here.md", "only copy");
      }
      // What else can lie in `.planning`.
      auto const planning = topic / ".planning";
      if (mode == "loose file") {
        write_file(planning / "notes.md", "only copy");
      } else if (mode == "loose link") {
        std::filesystem::create_symlink("plan-feat/task_plan.md", planning / "current.md");
      } else if (mode == "planning is a file") {
        std::filesystem::rename(planning, topic / "scratch");
        write_file(planning, "only copy");
      } else if (mode == "linked planning" || mode == "dangling planning") {
        std::filesystem::rename(planning, topic / "scratch");
        std::filesystem::create_directory_symlink(mode == "linked planning" ? "scratch" : "gone",
                                                  planning);
      } else if (mode == "active plan only") {
        write_file(planning / ".active_plan", "plan-feat\n");
      } else if (mode.contains("second plan")) {
        write_file(planning / "plan-second/notes.md", "second");
        if (mode == "second plan differs") {
          write_file(local / ".planning/plan-second/notes.md", "older");
        }
      } else if (mode == "lock file") {
        std::filesystem::path const admin =
          git_cmd(real, topic, {"rev-parse", "--absolute-git-dir"});
        write_file(admin / "index.lock", "");
      } else if (mode == "merge with a stash") {
        (void)merge_with_stash(real, topic, "squashed.txt", later);
      } else if (mode.starts_with("hidden edit")) {
        (void)git_cmd(real, topic, {"update-index", "--skip-worktree", "squashed.txt"});
        if (mode == "hidden edit") {
          write_file(topic / "squashed.txt", "only copy");
        }
      }
      auto const kept_before = snapshot(kept_plan.parent_path().parent_path());
      bool const kept_folder = std::filesystem::exists(kept_plan.parent_path().parent_path());
      if (mode == "dirty base") {
        write_file(local / "squashed.txt", "keep me\n");
      } else if (mode == "base ahead") {
        commit_file(real, local, "local-only.txt");
      } else if (off_base) {
        if (mode == "off base ahead") {
          commit_file(real, local, "local-only.txt");
        }
        (void)git_cmd(
          real, local,
          {"switch", "-q", "-c", "in-progress", mode == "off base missing merge" ? head : base});
        if (mode != "off base ahead") {
          (void)git_cmd(real, local, {"update-ref", "refs/heads/main", base, later});
        }
        if (mode == "off base") {
          // No configured mapping for main. Landing must refresh its tracking ref too.
          (void)git_cmd(
            real, local,
            {"config", "remote.origin.fetch", "+refs/heads/source:refs/remotes/origin/source"});
          (void)git_cmd(real, local, {"update-ref", "refs/remotes/origin/main", base, later});
        } else if (mode == "off base dirty") {
          write_file(local / "squashed.txt", "staged\n");
          (void)git_cmd(real, local, {"add", "squashed.txt"});
          write_file(local / "squashed.txt", "unstaged\n");
          write_file(local / ".shipkit.toml", "[hooks]\nland_post = \"touch wrong-hook\"\n");
          write_file(local / plan, "# existing plan\n");
        } else if (mode == "off base occupied") {
          (void)git_cmd(real, local, {"worktree", "add", "-q", other.string(), "main"});
        }
      }
      auto const old_base = git_cmd(real, local, {"rev-parse", "refs/heads/main"});
      std::string expected_tip = head;
      auto advance = [&] {
        (void)git_cmd(real, topic, {"commit", "-q", "--allow-empty", "-m", "new work"});
        expected_tip = git_cmd(real, topic, {"rev-parse", "HEAD"});
      };
      if (mode == "advanced") {
        advance();
      } else if (mode == "dirty") {
        write_file(topic / "untracked", "keep me\n");
      } else if (mode == "locked") {
        (void)git_cmd(real, local, {"worktree", "lock", topic.string()});
      } else if (mode == "occupied") {
        (void)git_cmd(real, local, {"worktree", "add", "-q", "--force", other.string(), "wt/feat"});
      } else if (mode == "rebase" || mode == "bisect" || mode == "update-refs") {
        (void)git_cmd(real, local, {"worktree", "add", "-q", "--detach", other.string(), head});
        std::filesystem::path const admin =
          git_cmd(real, other, {"rev-parse", "--absolute-git-dir"});
        if (mode == "bisect") {
          write_file(admin / "BISECT_START", "wt/feat\n");
        } else if (mode == "update-refs") {
          write_file(admin / "rebase-merge/update-refs",
                     "refs/heads/wt/feat\n" + head + "\n" + later + "\n");
        } else {
          write_file(admin / "rebase-merge/head-name", "refs/heads/wt/feat\n");
        }
      }

      MockRunner runner;
      bool removed = false;
      auto recreate = [&] {
        (void)git_cmd(real, local, {"update-ref", ref, later, ""});
        (void)git_cmd(real, local, {"config", "branch.wt/feat.description", "new owner"});
        expected_tip = later;
      };
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto const &args = spec.argv;
        if (args[0] == "ps" && mode == "moved during scan" && expected_tip == head) {
          advance();
        }
        if (args[0] == "git" && args.size() >= 5 && args[1] == "-C") {
          // The pull carries a per-command Git configuration override.
          bool const pulling = std::find(args.begin(), args.end(), "pull") != args.end();
          // Somebody works on the plan between the copy and the removal.
          if ((mode.starts_with("edit") || mode.starts_with("new plan")) && !removed
              && std::filesystem::exists(kept_plan)) {
            write_file(topic
                         / (mode.starts_with("edit") ? ".planning/plan-feat/late.md"
                                                     : ".planning/plan-late/late.md"),
                       "late");
          }
          if (mode == "hidden edit after the copy" && std::filesystem::exists(kept_plan)) {
            write_file(topic / "squashed.txt", "only copy");
          }
          if (pulling && mode == "moved during pull") {
            advance();
          } else if (pulling && mode == "switched") {
            (void)git_cmd(real, topic, {"switch", "-q", "-c", "wt/replacement"});
          } else if (args.back() == ".planning" && mode == "unknown tracked files") {
            return {1, "", "unavailable", false};
          } else if (args[3] == "worktree" && args[4] == "remove"
                     && mode == "git refuses after the copy") {
            return {128, "", "fatal: not today", false};
          } else if (args[3] == "worktree" && args[4] == "remove") {
            auto result = real.run(spec);
            removed = result.exit_code == 0;
            if (removed && mode == "new checkout") {
              (void)git_cmd(real, local, {"worktree", "add", "-q", other.string(), "wt/feat"});
            }
            return result;
          } else if (removed && args[3] == "worktree" && args[4] == "list"
                     && mode == "failed rescan") {
            return {1, "", "unavailable", false};
          } else if (args[3] == "update-ref" && mode == "moved at delete") {
            (void)git_cmd(real, local, {"update-ref", ref, later, head});
            expected_tip = later;
          } else if (args[3] == "update-ref"
                     && std::find(args.begin(), args.end(), "-d") != args.end()) {
            if (concurrent_checkout) {
              (void)git_cmd(real, local, {"worktree", "add", "-q", other.string(), "wt/feat"});
            } else if (mode == "recreated") {
              auto result = real.run(spec);
              expect(result.exit_code == 0);
              recreate();
              return result;
            }
          } else if (args[3] == "update-ref" && mode == "restore collision") {
            recreate();
          }
        }
        return merged_pr_response(real, spec, head,
                                  mode.ends_with("missing merge") ? head : merged);
      };
      shipkit::PrLandOptions opts;
      opts.cwd = topic;
      opts.no_herdr_tidy = true;
      opts.no_audit_warn = true;
      std::ostringstream out, errors;
      auto landed = shipkit::run_pr_land(runner, opts, out, errors);
      bool const late = mode == "moved at delete" || mode == "new checkout"
                        || mode == "failed rescan" || concurrent_checkout || new_owner;
      expect(removed == (success || late)) << mode;
      expect(std::filesystem::exists(topic) == !removed) << mode;
      std::string saved;
      auto const archive = off_base ? local / ".git" : local;
      std::getline(std::ifstream(mode == "planning is a file" || mode.ends_with(" planning")
                                   ? topic / "scratch/plan-feat/task_plan.md"
                                   : (removed ? archive : topic) / plan),
                   saved);
      expect(saved == "# squash plan") << mode;
      // A landing that refuses leaves no saved plan behind, unless the plan changed after the copy.
      if (!removed && !mode.ends_with("after the copy")) {
        expect(snapshot(kept_plan.parent_path().parent_path()) == kept_before) << mode;
        expect(std::filesystem::exists(kept_plan.parent_path().parent_path()) == kept_folder)
          << mode;
      }
      if (off_base) {
        expect(git_cmd(real, local, {"branch", "--show-current"}) == "in-progress") << mode;
        expect(git_cmd(real, local, {"rev-parse", "HEAD"})
               == (mode == "off base missing merge" ? head : base))
          << mode;
        if (mode == "off base ahead" || mode == "off base occupied") {
          expect(git_cmd(real, local, {"rev-parse", "refs/heads/main"}) == old_base) << mode;
        }
        if (mode == "off base dirty") {
          expect(errors.str().contains("skipping land:post"));
          expect(git_cmd(real, local, {"show", ":squashed.txt"}) == "staged");
          std::getline(std::ifstream(local / "squashed.txt"), saved);
          expect(saved == "unstaged");
          std::getline(std::ifstream(local / plan), saved);
          expect(saved == "# existing plan");
          expect(!std::filesystem::exists(local / "wrong-hook"));
        } else {
          expect(!std::filesystem::exists(local / ".planning"));
        }
      }
      auto review = shipkit::has_review_for_land(shipkit::reviews_ledger_path(), "plan-feat",
                                                 "feat", "1970-01-01T00:00:00Z");
      expect(review && *review) << mode;
      auto const tip = git_cmd(real, local, {"for-each-ref", "--format=%(objectname)", ref});
      if (success) {
        expect(landed && landed->merge_commit == merged) << (landed ? "" : landed.error().message);
        expect(git_cmd(real, local, {"rev-parse", "refs/heads/main"}) == later);
        expect(tip.empty());
        if (mode.ends_with("second plan")) {
          expect(snapshot(archive / ".planning")["plan-second/notes.md"].contains("second"))
            << mode;
          expect(out.str().contains("plan-second")) << mode;
        }
        expect(!std::filesystem::exists(archive / ".planning/.active_plan")) << mode;
        shipkit::GitClient git(real, local);
        expect(!git.ok({"config", "--get", "branch.wt/feat.description"}));
      } else {
        expect(!landed && landed.error().code == shipkit::ExitCode::refused) << mode;
        if (mode.starts_with("moved") || mode == "advanced") {
          expect(expected_tip != head) << mode;
        }
        if (mode.ends_with("missing merge")) {
          expect(!landed && landed.error().message.contains("merge commit")
                 && landed.error().message.contains("is not on main"))
            << mode;
        } else if (mode == "off base ahead" || mode == "off base occupied") {
          expect(!landed && landed.error().message.contains("could not fast-forward")) << mode;
        } else if (mode.starts_with("link to")) {
          expect(!landed && landed.error().message.contains("outside its plan folder")) << mode;
          expect(std::filesystem::is_regular_file(topic / linked)) << mode;
          expect(!std::filesystem::exists(local / ".planning")) << mode;
        } else if (mode == "other plan in main" || mode == "off base other plan") {
          expect(!landed && landed.error().message.contains(".planning/plan-feat with ")) << mode;
        } else if (mode == "dirty base") {
          expect(!landed && landed.error().message.contains("uncommitted tracked changes")) << mode;
        } else if (mode == "base ahead") {
          expect(!landed
                 && landed.error().message.contains("Local commits absent from origin/main"));
          expect(git_cmd(real, local, {"rev-parse", "HEAD"}) == old_base);
        } else if (mode == "advanced") {
          expect(!landed && landed.error().message.contains("extra commits")) << mode;
        } else if (mode == "switched" || mode == "moved during pull"
                   || mode == "moved during scan") {
          expect(!landed && landed.error().message.contains("no longer on wt/feat")) << mode;
        } else if (mode == "rebase" || mode == "bisect" || mode == "update-refs") {
          expect(!landed && landed.error().message.contains("is in use by")) << mode;
        }
        // The refusals about plans name the entry and the way on, because the merge is done.
        auto const named = mode == "loose file"              ? ".planning/notes.md"
                           : mode.ends_with(" planning")     ? "topic/.planning: is a link"
                           : mode == "unknown tracked files" ? "which files in .planning Git tracks"
                           : mode == "loose link"            ? ".planning/current.md"
                           : mode == "planning is a file"    ? "topic/.planning"
                           : mode == "second plan differs"   ? ".planning/plan-second/notes.md"
                           : mode == "lock file"             ? "index.lock"
                           : mode == "merge with a stash"    ? "(MERGE_HEAD)"
                           : mode.starts_with("hidden edit") ? " marked: squashed.txt. "
                           : mode == "edit after the copy"   ? ".planning/plan-feat/late.md"
                           : mode == "new plan after the copy" ? ".planning/plan-late"
                           : mode.ends_with("other plan")      ? ".planning/plan-feat"
                           : mode.starts_with("link to")       ? ".planning/plan-feat/data.md"
                                                               : "";
        if (std::string_view(named) != "") {
          expect(!landed && landed.error().message.contains(named)
                 && landed.error().message.contains("#7 is merged, but")
                 && landed.error().message.contains("run shipkit pr land again"))
            << mode << (landed ? "" : landed.error().message);
        }
        if (mode.ends_with("after the copy")) {
          // The copy stays, and the message says where it is.
          expect(std::filesystem::exists(kept_plan)) << mode;
          expect(
            !landed
            && landed.error().message.contains(
              "Already saved: " + shipkit::util::normalize_path(kept_plan.parent_path()).string()))
            << mode << (landed ? "" : landed.error().message);
        } else {
          expect(!landed && !landed.error().message.contains("Already saved")) << mode;
        }
        if (mode.starts_with("hidden edit")) {
          expect(snapshot(topic)["squashed.txt"].contains("only copy")) << mode;
        } else if (mode == "edit after the copy") {
          expect(std::filesystem::exists(topic / ".planning/plan-feat/late.md"));
        } else if (mode == "new plan after the copy") {
          expect(std::filesystem::exists(topic / ".planning/plan-late/late.md"));
        } else if (mode.starts_with("loose")) {
          expect(std::filesystem::exists(planning / std::filesystem::path(named).filename()));
        }
        expect(tip == expected_tip) << mode;
        expect(git_cmd(real, local, {"config", "--get", "branch.wt/feat.description"})
               == (new_owner ? "new owner" : "land me"))
          << mode;
        if (late) {
          auto const detail = mode == "restore collision"    ? "could not restore branch wt/feat"
                              : mode == "checkout at delete" ? "restored branch wt/feat"
                              : mode == "recreated"          ? "wt/feat was recreated"
                                                             : "did not delete branch wt/feat";
          expect(!landed && landed.error().message.contains("removed worktree")
                 && landed.error().message.contains(detail))
            << mode;
        }
        if (mode == "occupied" || mode == "new checkout" || concurrent_checkout) {
          expect(git_cmd(real, other, {"rev-parse", "HEAD"}) == expected_tip) << mode;
        }
      }
    }
  };

  "installation token 403 on gh api user falls back to a noreply git email"_test = [] {
    ScopedEnv pin_host("GH_HOST", "github.com");
    MockRunner runner;
    shipkit::ProcessResult user_res{0, R"({"id":12345,"login":"octo-cat"})", "", false};
    shipkit::ProcessResult email_res{0, "", "", false};
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      auto joined = shipkit::util::join(spec.argv, " ");
      if (joined.find("api user") != std::string::npos) {
        return user_res;
      }
      expect(joined.find("config --get user.email") != std::string::npos) << joined;
      return email_res;
    };
    auto const cwd = std::filesystem::temp_directory_path();
    shipkit::GitHubClient gh(runner, cwd);
    shipkit::GitClient git(runner, cwd);

    auto user = gh.detect_noreply_email(git);
    expect(user.has_value() && *user == "12345+octo-cat@users.noreply.github.com");

    user_res = {1, "", "gh: Resource not accessible by integration (HTTP 403)\n", false};
    for (std::string const noreply :
         {"41898282+app-bot@users.noreply.github.com", "app-bot@users.noreply.github.com",
          "123456+my-app[bot]@users.noreply.github.com"}) {
      email_res = {0, noreply + "\n", "", false};
      auto fallback = gh.detect_noreply_email(git);
      expect(fallback.has_value() && *fallback == noreply)
        << (fallback.has_value() ? *fallback : fallback.error().message);
    }

    for (auto const &configured :
         std::vector<shipkit::ProcessResult>{{0, "dev@example.com\n", "", false},
                                             {0, "x1+bot@users.noreply.github.com\n", "", false},
                                             {0, "bot@users.noreply.github.com.evil\n", "", false},
                                             {0, "1+[bot]@users.noreply.github.com\n", "", false},
                                             {1, "", "", false}}) {
      email_res = configured;
      auto refused = gh.detect_noreply_email(git);
      expect(!refused.has_value());
      if (!refused.has_value()) {
        expect(refused.error().code == shipkit::ExitCode::refused);
        expect(refused.error().message.find("--author-email") != std::string::npos);
        expect(refused.error().message.find(".shipkit.toml") != std::string::npos);
        auto const address = shipkit::util::trim(configured.stdout_str);
        expect(address.empty() || !refused.error().message.contains(address));
      }
    }

    // Any other answer keeps its own error and never consults git config.
    for (auto const &[answer, expected] :
         std::vector<std::pair<shipkit::ProcessResult, std::string>>{
           {{1, "", "gh: Bad credentials (HTTP 401)\n", false}, "HTTP 401"},
           {{1, "", "gh: Resource protected by organization SAML (HTTP 403)\n", false}, "SAML"},
           {{1, "", "gh: Resource not accessible by integration (HTTP 404)\n", false}, "HTTP 404"},
           {{0, R"({"login":"octo-cat"})", "", false}, "no valid account id and login"}}) {
      runner.recorded.clear();
      user_res = answer;
      auto other = gh.detect_noreply_email(git);
      expect(!other.has_value() && other.error().message.contains(expected)) << expected;
      for (auto const &argv : runner.recorded) {
        expect(argv.front() == "gh") << shipkit::util::join(argv, " ");
      }
    }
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

  "self-land verifies the handoff with either Betterleaks CLI"_test = [] {
    TempDir tmp("shipkit-scan");
    ScopedEnv path("PATH", tmp.path.string());
    ScopedEnv home("HOME", tmp.path.string());
    shipkit::SystemProcessRunner runner(true);
    shipkit::ProcessSpec request;
    request.argv = {"hc", "run", "fixture-command"};
    auto const scanner = tmp.path / "betterleaks";
    write_script(tmp.path / "hc", "echo dispatched\n");
    auto refused = [&] {
      auto res = runner.run(request);
      expect(res.exit_code != 0);
      expect(res.stdout_str.empty());
      expect(res.stderr_str == "refused unverified Herdr handoff arguments or environment");
    };
    auto exercise = [&](std::string const &version, std::string const &flag) {
      write_script(scanner,
                   "if [ \"$1\" = version ]; then echo " + version
                     + "; exit 0; fi\n"
                       "test \"$*\" = 'stdin --no-banner --redact "
                     + flag
                     + "' || exit 126\n"
                       "while IFS= read -r line || [ -n \"$line\" ]; do\n"
                       "  case \"$line\" in\n"
                       "    fixture-command) command_seen=yes ;;\n"
                       "    PLAN_ID=deny) echo 'private scanner diagnostic' >&2; exit 1 ;;\n"
                       "  esac\n"
                       "done\n"
                       "test \"$command_seen\" = yes\n");
      ScopedEnv allowed("PLAN_ID", "safe");
      auto res = runner.run(request);
      expect(res.exit_code == 0);
      expect(res.stdout_str == "dispatched\n");
      ScopedEnv denied("PLAN_ID", "deny");
      refused();
    };
    exercise("1.10.1", "--ignore-gitleaks-allow");
    exercise("2.0.3", "--no-allow-signatures");
    // A successful scan cannot compensate for an unreadable or unsupported version.
    write_script(scanner, "if [ \"$1\" = version ]; then echo unknown; fi\nexit 0\n");
    refused();
    write_script(scanner, "if [ \"$1\" = version ]; then echo 2.0.3; exit 7; fi\nexit 0\n");
    refused();
  };

  "process stderr line callback cancels the child cleanly"_test = [] {
    shipkit::SystemProcessRunner runner;
    shipkit::ProcessSpec spec;
    spec.argv = {"sh", "-c", "echo noise >&2; echo Listening for events. >&2; sleep 30"};
    spec.timeout = std::chrono::seconds{20};
    std::vector<std::string> lines;
    spec.on_stderr_line = [&](std::string_view line) {
      lines.emplace_back(line);
      return line.find("Listening for events") == std::string_view::npos;
    };
    auto start = std::chrono::steady_clock::now();
    auto res = runner.run(spec);
    auto elapsed = std::chrono::steady_clock::now() - start;
    expect(res.cancelled);
    expect(!res.timed_out);
    expect(res.exit_code != 0);
    expect(elapsed < std::chrono::seconds{10});
    expect(lines.size() == std::size_t{2});
    expect(lines.size() == 2 && lines[0] == "noise");
    expect(shipkit::registered_child_count() == std::size_t{0});
  };

  "process stderr line callback flushes a final unterminated line at EOF"_test = [] {
    shipkit::SystemProcessRunner runner;
    shipkit::ProcessSpec spec;
    spec.argv = {"sh", "-c", "printf 'first\\nsecond' >&2"};
    std::vector<std::string> lines;
    spec.on_stderr_line = [&](std::string_view line) {
      lines.emplace_back(line);
      return true;
    };
    auto res = runner.run(spec);
    expect(res.exit_code == 0);
    expect(!res.cancelled);
    expect(lines == std::vector<std::string>{"first", "second"});
    expect(res.stderr_str == "first\nsecond");
  };

  "signal forwarding kills child process groups and exits 128+N"_test = [] {
    for (int const sig : {SIGINT, SIGTERM, SIGHUP}) {
      TempDir tmp("shipkit-sig");
      auto pidfile = tmp.path / "sleeper.pid";
      pid_t pid = ::fork();
      expect(pid >= 0);
      if (pid < 0) {
        return;
      }
      if (pid == 0) {
        shipkit::install_signal_forwarding();
        shipkit::SystemProcessRunner runner;
        shipkit::ProcessSpec spec;
        spec.argv = {"sh", "-c", "echo $$ > '" + pidfile.string() + "'; exec sleep 60"};
        (void)runner.run(spec);
        ::_exit(99);
      }
      std::optional<pid_t> sleeper;
      for (int i = 0; i < 200 && !sleeper.has_value(); ++i) {
        std::ifstream ifs(pidfile);
        long v = 0;
        if (ifs >> v && v > 0) {
          sleeper = static_cast<pid_t>(v);
          break;
        }
        ::usleep(50'000);
      }
      expect(sleeper.has_value());
      ::kill(pid, sig);
      int status = 0;
      expect(::waitpid(pid, &status, 0) == pid);
      expect(WIFEXITED(status) && WEXITSTATUS(status) == 128 + sig);
      bool gone = false;
      for (int i = 0; i < 100 && sleeper.has_value(); ++i) {
        if (::kill(*sleeper, 0) != 0 && errno == ESRCH) {
          gone = true;
          break;
        }
        // Orphans may linger as zombies when the adopter (e.g. a container init) never reaps.
        std::ifstream stat_file("/proc/" + std::to_string(*sleeper) + "/stat");
        std::string stat_line;
        if (std::getline(stat_file, stat_line)) {
          auto close_paren = stat_line.rfind(')');
          if (close_paren != std::string::npos && close_paren + 2 < stat_line.size()
              && stat_line[close_paren + 2] == 'Z') {
            gone = true;
            break;
          }
        }
        ::usleep(50'000);
      }
      expect(gone);
    }
  };

  "pr merged says merged only when GitHub confirms it"_test = [] {
    std::string const sha(40, 'a');
    std::string const other(40, 'b');
    std::string const queue_commit(40, 'c');
    // One answer of GitHub, from the fields that matter in a case.
    auto state = [&](std::string const &name, std::string const &fields = "",
                     std::string const &events = "") {
      std::string head = sha;
      std::string base = "main";
      if (fields == "other head") {
        head = other;
      } else if (fields == "other base") {
        base = "wt/parent";
      }
      return R"({"data":{"repository":{"pullRequest":{"url":"https://github.com/o/r/pull/9","state":")"
             + name + R"(","headRefOid":")" + head + R"(","baseRefName":")" + base + "\""
             + (fields.starts_with(",") ? fields : "") + R"(,"timelineItems":{"nodes":[)" + events
             + "]}}}}}";
    };
    auto removed = [&](std::string const &reason, bool commit = true) {
      return R"({"__typename":"RemovedFromMergeQueueEvent","reason":)" + reason
             + R"(,"beforeCommit":)" + (commit ? R"({"oid":")" + queue_commit + "\"}" : "null")
             + "}";
    };
    std::string const added = R"({"__typename":"AddedToMergeQueueEvent"})";
    std::string const commit = R"(,"mergeCommit":{"oid":")" + other + "\"}";
    auto entry = [](std::string const &name) {
      return R"(,"mergeQueueEntry":{"state":")" + name + "\"}";
    };
    std::string const merged = state("MERGED", commit);
    std::string const queued = state("OPEN", entry("AWAITING_CHECKS"), added);
    std::string const left = state("OPEN", "", removed("\"failed_checks\""));
    std::string const as_merged = state("OPEN", "", removed("\"merged\""));
    auto check = [](int id, int run, std::string const &conclusion, std::string const &name) {
      return R"({"id":)" + std::to_string(id) + R"(,"name":")" + name
             + R"(","status":"completed","conclusion":")" + conclusion
             + R"(","app":{"slug":"github-actions"},"html_url":"https://github.com/o/r/actions/runs/)"
             + std::to_string(run) + "/job/" + std::to_string(id) + "\"}";
    };
    std::string const failed_runs = R"([{"check_runs":[)" + check(6, 72, "success", "Verify") + ","
                                    + check(5, 71, "failure", "Gate") + ","
                                    + check(4, 71, "failure", "Lint") + ","
                                    + check(3, 71, "success", "Build") + "]}]";
    std::string const cancelled_runs = R"([{"check_runs":[)" + check(6, 72, "success", "Verify")
                                       + "," + check(5, 71, "cancelled", "Gate") + "]}]";
    std::string const run71 = "https://github.com/o/r/actions/runs/71";
    std::string const broken = "HTTP 502";

    struct Case {
      std::string name;
      std::vector<std::string> answers; // The last one repeats.
      std::string wait;
      std::string result;
      int exit;
      std::string merge_commit;
      std::string run;
      std::string reason; // A part of it.
      std::size_t reads;
      std::string runs = "";
    };
    std::vector<Case> const cases{
      {"merged", {merged}, "0s", "merged", 0, other, "", "", 1},
      {"queued, then merged", {queued, merged}, "1h", "merged", 0, other, "", "", 2},
      {"merged at another head",
       {state("MERGED", "other head")},
       "0s",
       "refused",
       1,
       "",
       "",
       "merged, but the head is " + other,
       2},
      {"merged into another base",
       {state("MERGED", "other base")},
       "0s",
       "refused",
       1,
       "",
       "",
       "the base is wt/parent, not main",
       2},
      {"no merge commit", {state("MERGED")}, "0s", "unknown", 12, "", "", "no merge commit", 2},
      {"empty merge commit",
       {state("MERGED", R"(,"mergeCommit":{"oid":""})")},
       "0s",
       "unknown",
       12,
       "",
       "",
       "no merge commit",
       2},
      {"merge commit read late", {state("MERGED"), merged}, "0s", "merged", 0, other, "", "", 2},
      {"closed", {state("CLOSED")}, "1h", "refused", 1, "", "", "closed without a merge", 2},
      {"open at another head",
       {state("OPEN", "other head")},
       "1h",
       "refused",
       1,
       "",
       "",
       "not merged, and the head is",
       2},
      {"unknown state", {state("DRAFTED")}, "0s", "unknown", 12, "", "", "DRAFTED", 2},
      {"no state", {state("")}, "0s", "unknown", 12, "", "", "unknown state", 2},
      {"failed run",
       {queued, left},
       "1h",
       "left-queue",
       1,
       "",
       run71,
       "failed_checks; failed job: Lint",
       3,
       failed_runs},
      {"left, but merged a moment later",
       {left, merged},
       "0s",
       "merged",
       0,
       other,
       "",
       "",
       2,
       failed_runs},
      {"left, but queued again",
       {left, queued},
       "0s",
       "queued",
       11,
       "",
       "",
       "AWAITING_CHECKS",
       2,
       failed_runs},
      {"removal older than the last entry",
       {state("OPEN", "", added)},
       "0s",
       "queued",
       11,
       "",
       "",
       "entered the merge queue",
       1},
      {"removed by hand",
       {state("OPEN", "", removed("\"manual\""))},
       "0s",
       "left-queue",
       1,
       "",
       "",
       "manual; no failed run",
       2,
       cancelled_runs},
      {"left with auto-merge on",
       {state("OPEN", R"(,"autoMergeRequest":{"enabledAt":"x"})", removed("\"failed_checks\""))},
       "0s",
       "left-queue",
       1,
       "",
       run71,
       "failed_checks; failed job: Lint",
       2,
       failed_runs},
      {"no queue commit",
       {state("OPEN", "", removed("\"merge_conflict\"", false))},
       "0s",
       "left-queue",
       1,
       "",
       "",
       "merge_conflict; GitHub names no queue commit",
       2},
      {"no removal reason",
       {state("OPEN", "", removed("null"))},
       "0s",
       "left-queue",
       1,
       "",
       run71,
       "GitHub gives no reason; failed job: Lint",
       2,
       failed_runs},
      {"runs not readable", {left}, "0s", "left-queue", 1, "", "", "could not be read", 2},
      {"removed as merged, still open",
       {state("OPEN", "", removed("\"merged\""))},
       "1h",
       "unknown",
       12,
       "",
       "",
       "left the queue as merged",
       3},
      {"still queued", {queued}, "5m", "queued", 11, "", "", "AWAITING_CHECKS", 4},
      {"unknown queue state",
       {state("OPEN", entry("PAUSED"), added)},
       "0s",
       "unknown",
       12,
       "",
       "",
       "PAUSED",
       2},
      {"unknown queue event",
       {state("OPEN", "", R"({"__typename":"Other"})")},
       "0s",
       "unknown",
       12,
       "",
       "",
       "unknown queue event",
       2},
      {"auto-merge",
       {state("OPEN", R"(,"autoMergeRequest":{"enabledAt":"x"})")},
       "0s",
       "queued",
       11,
       "",
       "",
       "auto-merge is on",
       1},
      {"never queued", {state("OPEN")}, "1h", "refused", 1, "", "", "not in the merge queue", 3},
      {"entered late", {state("OPEN"), state("OPEN"), merged}, "1h", "merged", 0, other, "", "", 3},
      {"one failed read", {queued, broken, queued, merged}, "1h", "merged", 0, other, "", "", 4},
      {"repeated failed reads", {queued, broken}, "1h", "unknown", 12, "", "", "HTTP 502", 3},
      {"partial answer",
       {R"({"data":{"repository":{"pullRequest":null}}})"},
       "0s",
       "unknown",
       12,
       "",
       "",
       "could not be read",
       2},
      {"no events",
       {R"({"data":{"repository":{"pullRequest":{"url":"u","state":"OPEN","headRefOid":")" + sha
        + R"(","baseRefName":"main"}}}})"},
       "0s",
       "unknown",
       12,
       "",
       "",
       "incomplete",
       2},
      {"new commit after an old removal",
       {state("OPEN", "", R"({"__typename":"PullRequestCommit"})")},
       "0s",
       "refused",
       1,
       "",
       "",
       "not in the merge queue",
       2,
       failed_runs},
      {"new commit after an old removal, auto-merge on",
       {state("OPEN", R"(,"autoMergeRequest":{"enabledAt":"x"})",
              R"({"__typename":"HeadRefForcePushedEvent"})")},
       "0s",
       "queued",
       11,
       "",
       "",
       "auto-merge is on",
       1,
       failed_runs},
      {"auto-merge on again after a removal",
       {state("OPEN", R"(,"autoMergeRequest":{"enabledAt":"x"})",
              R"({"__typename":"AutoMergeEnabledEvent"})")},
       "0s",
       "queued",
       11,
       "",
       "",
       "auto-merge is on",
       1,
       failed_runs},
      {"squash asked again after a removal",
       {state("OPEN", R"(,"autoMergeRequest":{"enabledAt":"x"})",
              R"({"__typename":"AutoSquashEnabledEvent"})")},
       "0s",
       "queued",
       11,
       "",
       "",
       "auto-merge is on",
       1,
       failed_runs},
      {"rebase asked again after a removal",
       {state("OPEN", R"(,"autoMergeRequest":{"enabledAt":"x"})",
              R"({"__typename":"AutoRebaseEnabledEvent"})")},
       "0s",
       "queued",
       11,
       "",
       "",
       "auto-merge is on",
       1,
       failed_runs},
      {"failed run that was run again",
       {left},
       "0s",
       "left-queue",
       1,
       "",
       run71,
       "failed_checks; failed job: Lint",
       2,
       R"([{"check_runs":[)" + check(8, 71, "success", "Lint") + ","
         + check(4, 71, "failure", "Lint") + "]}]"},
      {"new entry shown late",
       {left, left, queued, merged},
       "1h",
       "merged",
       0,
       other,
       "",
       "",
       4,
       failed_runs},
      {"left before the first read",
       {left},
       "1h",
       "left-queue",
       1,
       "",
       run71,
       "failed_checks",
       3,
       failed_runs},
      {"merge shown late after a long time in the queue",
       {queued, queued, as_merged, as_merged, merged},
       "1h",
       "merged",
       0,
       other,
       "",
       "",
       5},
      {"a failed read after another unknown",
       {as_merged, broken, merged},
       "1h",
       "merged",
       0,
       other,
       "",
       "",
       3},
      {"answers keep changing",
       {state("CLOSED"), broken, state("CLOSED"), broken, state("CLOSED"), broken,
        state("CLOSED"), broken, state("CLOSED"), broken, state("CLOSED"), broken,
        state("CLOSED"), broken, state("CLOSED"), broken, state("CLOSED"), broken,
        state("CLOSED"), broken, state("CLOSED"), broken, state("CLOSED"), broken,
        state("CLOSED"), broken, state("CLOSED"), broken},
       "0s",
       "unknown",
       12,
       "",
       "",
       "keep changing",
       26},
    };
    for (auto const &c : cases) {
      TempDir tmp("shipkit-merged");
      MockRunner runner;
      runner.fake_now = std::chrono::steady_clock::now();
      auto const start = *runner.fake_now;
      std::size_t reads = 0;
      std::string given; // The last answer.
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto const line = shipkit::util::join(spec.argv, " ");
        expect(line.find("pr merge") == std::string::npos
               && line.find("mutation") == std::string::npos);
        if (spec.argv[0] == "git") {
          return {0, tmp.path.string() + "\n", "", false};
        }
        if (line.starts_with("gh repo view")) {
          return {0, R"({"nameWithOwner":"o/r","defaultBranchRef":{"name":"main"}})", "", false};
        }
        if (line == "gh api repos/o/r") {
          return {0, "{}", "", false};
        }
        if (line.starts_with("gh api graphql")) {
          expect(line.ends_with("-f owner=o -f name=r -F number=9"));
          // Without these events GitHub would give an old removal as the newest one.
          expect(line.contains("last:1,itemTypes:[ADDED_TO_MERGE_QUEUE_EVENT,"
                               "REMOVED_FROM_MERGE_QUEUE_EVENT,PULL_REQUEST_COMMIT,"
                               "HEAD_REF_FORCE_PUSHED_EVENT,AUTO_MERGE_ENABLED_EVENT,"
                               "AUTO_SQUASH_ENABLED_EVENT,AUTO_REBASE_ENABLED_EVENT]"));
          auto const &answer = c.answers[std::min(reads++, c.answers.size() - 1)];
          given = answer;
          return answer == broken ? shipkit::ProcessResult{1, "", broken, false}
                                  : shipkit::ProcessResult{0, answer, "", false};
        }
        if (line.starts_with("gh event listen")) {
          auto const limit = shipkit::parse_duration_seconds(spec.argv.back());
          expect(limit.has_value() && *limit > std::chrono::seconds{0}
                 && *limit <= std::chrono::seconds{120});
          *runner.fake_now += *limit;
          return {8, "", "", false};
        }
        if (line.contains("/commits/" + queue_commit + "/check-runs") && !c.runs.empty()) {
          // Replaced attempts count only where a failed check was the reason.
          expect(line.contains("filter=all") == given.contains("failed_checks")) << c.name << line;
          return {0, c.runs, "", false};
        }
        return {1, "", "HTTP 404: Not Found", false};
      };
      shipkit::PrMergedOptions opts;
      opts.pr_number = 9;
      opts.head_sha = sha;
      opts.wait = c.wait;
      opts.cwd = tmp.path;
      std::ostringstream log;
      std::vector<shipkit::PrMergedReport> seen;
      auto const got = shipkit::run_pr_merged(
        runner, opts, log, [&](shipkit::PrMergedReport const &r) { seen.push_back(r); });
      auto const line = shipkit::to_json_line(got);
      expect(got.result == c.result) << c.name << line;
      expect(got.exit == c.exit) << c.name << line;
      expect(got.merge_commit == c.merge_commit) << c.name << line;
      expect(got.run == c.run) << c.name << line;
      expect(got.reason.contains(c.reason)) << c.name << line;
      expect(reads == c.reads) << c.name << reads;
      expect(got.pr == 9 && got.repo == "o/r" && got.sha == sha) << c.name;
      expect(seen.front().result == "unknown" && shipkit::to_json_line(seen.back()) == line)
        << c.name;
      // A signal prints the last one, so an answer that is not final yet must not be among them.
      seen.pop_back();
      expect(std::ranges::all_of(
        seen, [](auto const &r) { return r.result == "unknown" || r.result == "queued"; }))
        << c.name;
      expect(*runner.fake_now - start <= std::chrono::hours{1} + std::chrono::minutes{3}) << c.name;
    }
  };

  "pr merged reads at most every 10 seconds when the listener returns at once"_test = [] {
    std::string const sha(40, 'a');
    MockRunner runner;
    runner.fake_now = std::chrono::steady_clock::now();
    int reads = 0;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      auto const line = shipkit::util::join(spec.argv, " ");
      if (line.starts_with("gh repo view")) {
        return {0, R"({"nameWithOwner":"o/r","defaultBranchRef":{"name":"main"}})", "", false};
      }
      if (!line.starts_with("gh api graphql")) {
        return {0, "{}", "", false};
      }
      // Without the limit the time would stand still.
      *runner.fake_now += std::chrono::milliseconds{100};
      ++reads;
      return {
        0,
        R"({"data":{"repository":{"pullRequest":{"url":"u","state":"OPEN","headRefOid":")" + sha
          + R"(","baseRefName":"main","mergeQueueEntry":{"state":"QUEUED"},"timelineItems":{"nodes":[]}}}}})",
        "", false};
    };
    shipkit::PrMergedOptions opts;
    opts.pr_number = 9;
    opts.head_sha = sha;
    opts.base_branch = "main";
    opts.wait = "1m";
    std::ostringstream log;
    auto const got =
      shipkit::run_pr_merged(runner, opts, log, [](shipkit::PrMergedReport const &) {});
    expect(got.result == "queued" && reads <= 8) << got.result << reads;
  };

  "pr merged refuses to guess from wrong input"_test = [] {
    std::string const sha(40, 'a');
    struct Case {
      int pr;
      std::string sha;
      std::string wait;
      std::string reason;
    };
    for (auto const &c :
         {Case{0, sha, "0s", "--pr"}, Case{9, "abc1234", "0s", "--sha"},
          Case{9, std::string(40, 'A'), "0s", "--sha"}, Case{9, sha, "soon", "--wait"},
          Case{9, sha, "8d", "--wait"}, Case{9, sha, "0s", "gh repo"}}) {
      MockRunner runner;
      runner.handler = [](shipkit::ProcessSpec const &) -> shipkit::ProcessResult {
        return {1, "", "HTTP 404: Not Found", false};
      };
      shipkit::PrMergedOptions opts;
      opts.pr_number = c.pr;
      opts.head_sha = c.sha;
      opts.wait = c.wait;
      std::ostringstream log;
      auto const got =
        shipkit::run_pr_merged(runner, opts, log, [](shipkit::PrMergedReport const &) {});
      expect(got.result == "unknown" && got.exit == 12) << c.reason;
      expect(got.reason.contains(c.reason)) << got.reason;
    }
    // Without the repository root a configured base branch would be missed.
    MockRunner runner;
    runner.handler = [](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv[0] == "git") {
        return {128, "", "dubious ownership", false};
      }
      expect(!shipkit::util::join(spec.argv, " ").contains("graphql"));
      return {0, R"({"nameWithOwner":"o/r","defaultBranchRef":{"name":"main"}})", "", false};
    };
    std::ostringstream log;
    auto const got = shipkit::run_pr_merged(runner, {.pr_number = 9, .head_sha = sha}, log,
                                            [](shipkit::PrMergedReport const &) {});
    expect(got.result == "unknown" && got.exit == 12 && !got.reason.empty()) << got.reason;
    shipkit::PrMergedReport report;
    report.reason = "two\nlines \x01 \"quoted\"";
    expect(shipkit::to_json_line(report)
           == R"({"pr":0,"repo":"","sha":"","result":"unknown","merge_commit":"","run":"",)"
              R"("reason":"two\nlines \u0001 \"quoted\"","exit":12})")
      << shipkit::to_json_line(report);
  };

  "a signal writes the last result line once and whole"_test = [] {
    // Runs `body` in a child, sends it a signal after its first byte on `ready`, and gives back
    // what it wrote to standard output and its exit code.
    auto run = [](std::optional<int> sig, std::function<void(int)> const &body) {
      int out[2];
      int ready[2];
      expect(::pipe(out) == 0 && ::pipe(ready) == 0);
      pid_t const pid = ::fork();
      if (pid == 0) {
        ::dup2(out[1], STDOUT_FILENO);
        ::close(out[0]);
        ::close(out[1]);
        ::close(ready[0]);
        shipkit::install_signal_forwarding();
        body(ready[1]);
        ::_exit(99);
      }
      ::close(out[1]);
      ::close(ready[1]);
      char byte = 0;
      expect(::read(ready[0], &byte, 1) == 1);
      if (sig) {
        ::kill(pid, *sig);
      }
      std::string text;
      char buffer[4096];
      for (ssize_t n = 0; (n = ::read(out[0], buffer, sizeof buffer)) > 0;) {
        text.append(buffer, static_cast<std::size_t>(n));
      }
      int status = 0;
      expect(::waitpid(pid, &status, 0) == pid);
      ::close(out[0]);
      ::close(ready[0]);
      return std::pair{text, WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status)};
    };

    // Another command sets no line and ends as before.
    auto const plain = run(SIGTERM, [](int ready) {
      (void)!::write(ready, "x", 1);
      ::sleep(60);
    });
    expect(plain.first.empty() && plain.second == 128 + SIGTERM) << plain.first << plain.second;

    // The line changes all the time while the signal arrives.
    std::string const first = std::string(3000, 'a') + "\n";
    std::string const second = std::string(2000, 'b') + "\n";
    for (int i = 0; i < 20; ++i) {
      auto const [text, code] = run(i % 2 == 0 ? SIGTERM : SIGINT, [&](int ready) {
        for (int n = 0; n < 2'000'000; ++n) {
          shipkit::set_result_line(n % 2 == 0 ? first : second, n % 2 == 0 ? 11 : 12);
          if (n == 10) {
            (void)!::write(ready, "x", 1);
          }
          ::usleep(10);
        }
      });
      expect((text == first && code == 11) || (text == second && code == 12))
        << text.size() << code;
    }

    // A signal after the normal end adds no second line.
    auto const ended = run(std::nullopt, [&](int ready) {
      shipkit::set_result_line(first, 11);
      int const code = shipkit::finish_with_result_line();
      ::kill(::getpid(), SIGTERM);
      (void)!::write(ready, "x", 1);
      ::_exit(code);
    });
    expect(ended.first == first && ended.second == 11) << ended.first.size() << ended.second;

    // Nobody reads the output any more: the exit code still counts, at the end and after a signal.
    for (bool const by_signal : {false, true}) {
      auto const unread = run(std::nullopt, [&](int ready) {
        ::signal(SIGPIPE, SIG_DFL);
        int closed[2];
        (void)!::pipe(closed);
        ::dup2(closed[1], STDOUT_FILENO);
        ::close(closed[0]);
        (void)!::write(ready, "x", 1);
        shipkit::set_result_line(first, 12);
        if (by_signal) {
          ::raise(SIGTERM);
        }
        ::_exit(shipkit::finish_with_result_line());
      });
      expect(unread.first.empty() && unread.second == 12) << by_signal << unread.second;
    }

    // During the wait: the last confirmed state, although a later read failed.
    std::string const sha(40, 'a');
    auto const waiting = run(SIGTERM, [&](int ready) {
      MockRunner runner;
      runner.fake_now = std::chrono::steady_clock::now();
      int reads = 0;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto const line = shipkit::util::join(spec.argv, " ");
        if (line.starts_with("gh repo view")) {
          return {0, R"({"nameWithOwner":"o/r","defaultBranchRef":{"name":"main"}})", "", false};
        }
        if (line == "gh api repos/o/r") {
          return {0, "{}", "", false};
        }
        if (line.starts_with("gh event listen")) {
          return {0, "{}", "", false};
        }
        if (++reads == 1) {
          return {
            0,
            R"({"data":{"repository":{"pullRequest":{"url":"u","state":"OPEN","headRefOid":")" + sha
              + R"(","baseRefName":"main","mergeQueueEntry":{"state":"QUEUED"},"timelineItems":{"nodes":[]}}}}})",
            "", false};
        }
        if (reads == 3) {
          (void)!::write(ready, "x", 1);
          ::sleep(60);
        }
        return {1, "", "HTTP 502", false};
      };
      shipkit::PrMergedOptions opts;
      opts.pr_number = 9;
      opts.head_sha = sha;
      opts.base_branch = "main";
      opts.wait = "1h";
      std::ostringstream log;
      (void)shipkit::run_pr_merged(runner, opts, log, [](shipkit::PrMergedReport const &r) {
        shipkit::set_result_line(shipkit::to_json_line(r) + "\n", r.exit);
      });
    });
    expect(waiting.first
           == R"({"pr":9,"repo":"o/r","sha":")" + sha
                + R"(","result":"queued","merge_commit":"","run":"","reason":"QUEUED","exit":11})"
                + "\n")
      << waiting.first;
    expect(waiting.second == 11) << waiting.second;
  };

  "git ls_remote_ref matches the exact ref only"_test = [] {
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    MockRunner runner;
    std::string out =
      "aaaa\trefs/heads/wt/feat-2\nbbbb\trefs/heads/wt/feat\ncccc\trefs/heads/x/wt/feat\n";
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      auto const n = spec.argv.size();
      expect(n >= std::size_t{4} && spec.argv[n - 3] == "ls-remote" && spec.argv[n - 2] == "origin"
             && spec.argv[n - 1] == "refs/heads/wt/feat");
      return {0, out, "", false};
    };
    shipkit::GitClient git(runner, std::filesystem::temp_directory_path());
    auto hit = git.ls_remote_ref("origin", "refs/heads/wt/feat");
    expect(hit.has_value() && hit->has_value() && **hit == "bbbb");
    out = "aaaa\trefs/heads/wt/feat-2\n";
    auto miss = git.ls_remote_ref("origin", "refs/heads/wt/feat");
    expect(miss.has_value() && !miss->has_value());
    out = "";
    auto empty = git.ls_remote_ref("origin", "refs/heads/wt/feat");
    expect(empty.has_value() && !empty->has_value());
    runner.handler = [](shipkit::ProcessSpec const &) -> shipkit::ProcessResult {
      return {128, "", "fatal: unable to access", false};
    };
    auto failed = git.ls_remote_ref("origin", "refs/heads/wt/feat");
    expect(!failed.has_value());
  };

  "a failed push says who stopped it and keeps everything git printed"_test = [] {
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv no_trace("GIT_TRACE2_EVENT", std::nullopt);
    TempDir tmp("shipkit-push");
    ScopedEnv state("XDG_STATE_HOME", (tmp.path / "state").string());
    shipkit::SystemProcessRunner runner;
    auto const origin = tmp.path / "origin.git";
    auto const repo = tmp.path / "repo";
    (void)git_cmd(runner, tmp.path, {"init", "-q", "--bare", "-b", "main", origin.string()});
    (void)git_cmd(runner, tmp.path, {"init", "-q", "-b", "main", repo.string()});
    (void)git_cmd(runner, repo, {"remote", "add", "origin", origin.string()});
    commit_file(runner, repo, "README");
    shipkit::GitClient git(runner, repo);
    auto const local_hook = repo / ".git" / "hooks" / "pre-push";
    write_script(local_hook, "echo first-hook-line >&2\necho last-hook-line >&2\nexit 7\n");
    auto by_hook = git.push_head("origin", "wt/x");
    expect(!by_hook.has_value());
    if (!by_hook.has_value()) {
      auto const &m = by_hook.error().message;
      expect(m.find("local pre-push hook failed (exit 7)") != std::string::npos) << m;
      expect(m.find("first-hook-line") != std::string::npos) << m;
      expect(m.find("last-hook-line") != std::string::npos) << m;
    }
    // A long hook output: only its end is shown, redacted; the whole goes to a private file.
    std::string const token = std::string("gh") + "p_" + "1234567890abcdefghijklmnop";
    write_script(local_hook,
                 "i=1\nwhile [ $i -le 30 ]; do echo \"hook-line-$i.\" >&2; i=$((i+1)); done\n"
                 "echo 'found "
                   + token + "' >&2\nexit 3\n");
    auto noisy = git.push_head("origin", "wt/x");
    expect(!noisy.has_value());
    if (!noisy.has_value()) {
      auto const &m = noisy.error().message;
      expect(m.find("hook-line-30.") != std::string::npos) << m;
      expect(m.find("hook-line-5.") == std::string::npos) << m;
      expect(m.find(token) == std::string::npos) << m;
      std::string const marker = "full output (only you can read it): ";
      auto const at = m.find(marker);
      expect(at != std::string::npos) << m;
      if (at != std::string::npos) {
        std::filesystem::path const saved = m.substr(at + marker.size());
        std::ifstream in(saved);
        std::string const whole{std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>()};
        expect(whole.find("hook-line-1.") != std::string::npos) << whole;
        expect(whole.find(token) == std::string::npos);
        expect(std::filesystem::status(saved).permissions()
               == (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
      }
    }
    // A long line of two-byte characters is cut between characters.
    std::string wide = "x";
    for (int i = 0; i < 300; ++i) {
      wide += "\xC3\xA9";
    }
    write_script(local_hook, "echo '" + wide + "' >&2\nexit 3\n");
    auto cut = git.push_head("origin", "wt/x");
    expect(!cut.has_value());
    if (!cut.has_value()) {
      auto const &m = cut.error().message;
      expect(m.find("\n" + wide.substr(0, 499) + "\n") != std::string::npos) << m;
    }
    std::filesystem::remove(local_hook);
    auto const server_hook = origin / "hooks" / "pre-receive";
    write_script(server_hook, "echo branch-is-protected >&2\nexit 1\n");
    auto by_remote = git.push_head("origin", "wt/x");
    expect(!by_remote.has_value());
    if (!by_remote.has_value()) {
      auto const &m = by_remote.error().message;
      expect(m.find("the remote refused the update") != std::string::npos) << m;
      expect(m.find("branch-is-protected") != std::string::npos) << m;
      expect(m.find("full output") == std::string::npos) << m;
    }
    std::filesystem::remove(server_hook);
    expect(git.push_head("origin", "wt/x").has_value());
  };

  "the head wait switches to the accepted events when the check event is refused"_test = [] {
    ScopedEnv no_sleep("SHIPKIT_NO_SLEEP", "1");
    std::string const head = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    MockRunner runner;
    std::vector<std::string> types;
    int views = 0;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv[1] == "event") {
        types.push_back(spec.argv[6]);
        if (spec.argv[6] == std::string(shipkit::kPrEventTypes)) {
          return {1, "", "HTTP 422: Unsupported event types: check_suite", false};
        }
        return {0, "", "", false};
      }
      ++views;
      return {
        0,
        R"({"state":"OPEN","url":"u","headRefName":"wt/x","baseRefName":"main","headRefOid":")"
          + head + R"(","mergeCommit":null,"commits":[],"autoMergeRequest":null})",
        "", false};
    };
    shipkit::GitHubClient gh(runner, std::filesystem::temp_directory_path());
    std::ostringstream log;
    auto res = gh.wait_for_pr_head("ray-manaloto/demo", 7, "u", head, std::string(40, 'a'),
                                   std::chrono::seconds{60}, log);
    expect(res.has_value()) << log.str();
    expect(types.size() == std::size_t{2}
           && types[1] == std::string(shipkit::kPrNoCheckEventTypes));
    expect(gh.check_events_refused() && views == 1);
  };

  "a refused check event still waits on the accepted events, 60s at most"_test = [] {
    MockRunner runner;
    std::vector<std::vector<std::string>> listens;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      listens.push_back(spec.argv);
      if (spec.argv[6] == std::string(shipkit::kPrEventTypes)) {
        return {1, "", "HTTP 422: Unsupported event types: check_suite", false};
      }
      return {8, "", "Listening for events.", false};
    };
    shipkit::GitHubClient gh(runner, std::filesystem::temp_directory_path());
    std::ostringstream log;
    auto const url = "https://github.com/ray-manaloto/demo/pull/7";
    expect(gh.listen_pr_events(url, "10m", &log) == 8);
    expect(gh.listen_pr_events(url, "30s", &log) == 8);
    expect(gh.check_events_refused());
    expect(listens.size() == std::size_t{3});
    if (listens.size() == 3) {
      expect(listens[1][6] == std::string(shipkit::kPrNoCheckEventTypes));
      expect(listens[1][8] == "60s");
      expect(listens[2][6] == std::string(shipkit::kPrNoCheckEventTypes));
      expect(listens[2][8] == "30s");
    }
    auto const said = log.str();
    expect(said.find("Unsupported event types") != std::string::npos) << said;
    expect(said.find("Unsupported event types") == said.rfind("Unsupported event types")) << said;
  };

  "gh pr create stdout url supplies the PR number without re-listing"_test = [] {
    ScopedEnv pin_host("GH_HOST", "github.com");
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      auto joined = shipkit::util::join(spec.argv, " ");
      if (joined.find("pr create") != std::string::npos) {
        return {0, "\nhttps://github.com/ray-manaloto/demo/pull/42\n", "", false};
      }
      return {0, "[]", "", false};
    };
    shipkit::GitHubClient gh(runner, std::filesystem::temp_directory_path());
    auto pr = gh.create_pr("ray-manaloto/demo", "main", "wt/x", "t", "/tmp/body");
    expect(pr.has_value() && *pr == 42);
    for (auto const &argv : runner.recorded) {
      expect(shipkit::util::join(argv, " ").find("pr list") == std::string::npos);
    }

    // Unparsable stdout falls back to the open-PR lookup.
    runner.recorded.clear();
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      auto joined = shipkit::util::join(spec.argv, " ");
      if (joined.find("pr create") != std::string::npos) {
        return {0, "created", "", false};
      }
      return {0, R"([{"number":9}])", "", false};
    };
    auto fallback = gh.create_pr("ray-manaloto/demo", "main", "wt/x", "t", "/tmp/body");
    expect(fallback.has_value() && *fallback == 9);

    // A URL for a different repository is not trusted.
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      auto joined = shipkit::util::join(spec.argv, " ");
      if (joined.find("pr create") != std::string::npos) {
        return {0, "https://github.com/other/repo/pull/5\n", "", false};
      }
      return {0, R"([{"number":9}])", "", false};
    };
    auto other = gh.create_pr("ray-manaloto/demo", "main", "wt/x", "t", "/tmp/body");
    expect(other.has_value() && *other == 9);

    // Foreign host, odd scheme, trailing segment and other-case owner are handled strictly.
    auto run_create = [&](std::string const &stdout_text) {
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto joined = shipkit::util::join(spec.argv, " ");
        if (joined.find("pr create") != std::string::npos) {
          return {0, stdout_text, "", false};
        }
        return {0, R"([{"number":9}])", "", false};
      };
      return gh.create_pr("ray-manaloto/demo", "main", "wt/x", "t", "/tmp/body");
    };
    {
      ScopedEnv host("GH_HOST", "github.com");
      auto foreign = run_create("https://evil.example/ray-manaloto/demo/pull/5\n");
      expect(foreign.has_value() && *foreign == 9);
      auto scheme = run_create("httpx://github.com/ray-manaloto/demo/pull/5\n");
      expect(scheme.has_value() && *scheme == 9);
      auto trailing = run_create("https://github.com/ray-manaloto/demo/pull/5/files\n");
      expect(trailing.has_value() && *trailing == 9);
      auto prefixed = run_create("https://github.com/x/ray-manaloto/demo/pull/5\n");
      expect(prefixed.has_value() && *prefixed == 9);
      auto cased = run_create("https://GitHub.com/Ray-Manaloto/Demo/pull/5\n");
      expect(cased.has_value() && *cased == 5);
    }
    {
      ScopedEnv host("GH_HOST", "ghe.example");
      auto enterprise = run_create("https://ghe.example/ray-manaloto/demo/pull/6\n");
      expect(enterprise.has_value() && *enterprise == 6);
      auto dotcom = run_create("https://github.com/ray-manaloto/demo/pull/6\n");
      expect(dotcom.has_value() && *dotcom == 9);
    }
  };

  "bot sweep reads review comments and issue comments from bots"_test = [] {
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      auto joined = shipkit::util::join(spec.argv, " ");
      if (joined.find("/pulls/7/comments") != std::string::npos) {
        return {
          0,
          R"([[{"user":{"login":"coderabbitai[bot]","type":"Bot"},"commit_id":"abc1234def","path":"a.cpp","line":3,"html_url":"https://x/r1"},{"user":{"login":"human","type":"User"},"html_url":"https://x/h"}]])",
          "", false};
      }
      if (joined.find("/issues/7/comments") != std::string::npos) {
        return {
          0,
          R"([[{"user":{"login":"github-actions[bot]","type":"Bot"},"html_url":"https://x/i1","body":"Advisory OpenAI review"},{"user":{"login":"human","type":"User"},"html_url":"https://x/h2"}]])",
          "", false};
      }
      return {1, "", "unexpected", false};
    };
    shipkit::GitHubClient gh(runner, std::filesystem::temp_directory_path());
    auto bots = gh.fetch_bot_comments("ray-manaloto/demo", 7);
    expect(bots.has_value()) << (bots.has_value() ? "" : bots.error().message);
    if (!bots.has_value()) {
      return;
    }
    expect(bots->size() == std::size_t{2});
    if (bots->size() == 2) {
      expect((*bots)[0].login == "coderabbitai[bot]" && !(*bots)[0].issue_comment);
      expect((*bots)[1].login == "github-actions[bot]" && (*bots)[1].issue_comment);
      expect((*bots)[1].html_url == "https://x/i1");
    }
  };

  "wait_for_pr_head converges through gh event listen"_test = [] {
    ScopedEnv no_sleep("SHIPKIT_NO_SLEEP", "1");
    std::string const expected = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    std::string const stale = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    auto view_json = [&](std::string const &state, std::string const &head, bool auto_merge) {
      return std::string(R"({"state":")") + state
             + R"(","url":"https://github.com/ray-manaloto/demo/pull/7","headRefName":"wt/x","baseRefName":"main","headRefOid":")"
             + head + R"(","mergeCommit":null,"commits":[],"autoMergeRequest":)"
             + (auto_merge ? R"({"enabledBy":"x"})" : "null") + "}";
    };

    struct Script {
      std::vector<std::string> views; // returned in order; last repeats
      std::size_t view_calls = 0;
      int listen_calls = 0;
      int listen_exit = 0;
      bool attach = true;
      int listen_delay_ms = 0;
      std::vector<std::string> listen_args;
    };

    auto run_case = [&](Script &sc, std::chrono::seconds budget) {
      MockRunner runner;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto joined = shipkit::util::join(spec.argv, " ");
        if (joined.find("event listen") != std::string::npos) {
          ++sc.listen_calls;
          sc.listen_args = spec.argv;
          if (sc.listen_delay_ms > 0) {
            ::usleep(static_cast<useconds_t>(sc.listen_delay_ms) * 1000);
          }
          if (sc.attach && spec.on_stderr_line) {
            if (!spec.on_stderr_line("Listening for events.")) {
              return {143, "", "", false, true};
            }
          }
          return {sc.listen_exit, "", "", false};
        }
        if (joined.find("pr view") != std::string::npos) {
          auto idx = std::min(sc.view_calls, sc.views.size() - 1);
          ++sc.view_calls;
          return {0, sc.views[idx], "", false};
        }
        return {1, "", "unexpected", false};
      };
      shipkit::GitHubClient gh(runner, std::filesystem::temp_directory_path());
      std::ostringstream log;
      return gh.wait_for_pr_head("ray-manaloto/demo", 7,
                                 "https://github.com/ray-manaloto/demo/pull/7", expected, stale,
                                 budget, log);
    };

    {
      // Update landed before the listener attached: the post-attach re-read catches it.
      Script sc;
      sc.views = {view_json("OPEN", expected, false)};
      auto res = run_case(sc, std::chrono::seconds{60});
      expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
      expect(sc.listen_calls == 1);
      expect(sc.view_calls == std::size_t{1});
      expect(sc.listen_args.size() >= std::size_t{8});
      if (sc.listen_args.size() >= 8) {
        expect(sc.listen_args[0] == "gh" && sc.listen_args[1] == "event"
               && sc.listen_args[2] == "listen");
        expect(sc.listen_args[3] == "--resource"
               && sc.listen_args[4] == "https://github.com/ray-manaloto/demo/pull/7");
        expect(sc.listen_args[5] == "--event"
               && sc.listen_args[6] == std::string(shipkit::kPrEventTypes));
        expect(sc.listen_args[7] == "--timeout");
      }
    }
    {
      // Event wakes the listener (exit 0) and the re-read then matches.
      Script sc;
      sc.views = {view_json("OPEN", stale, false), view_json("OPEN", expected, false)};
      auto res = run_case(sc, std::chrono::seconds{60});
      expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
      expect(res.has_value() && res->head_ref_oid == expected);
      expect(sc.listen_calls == 1);
    }
    {
      // Slice timeout (exit 8) keeps listening and does not fall back.
      Script sc;
      sc.listen_exit = 8;
      sc.views = {view_json("OPEN", stale, false), view_json("OPEN", stale, false),
                  view_json("OPEN", expected, false)};
      auto res = run_case(sc, std::chrono::seconds{60});
      expect(res.has_value());
      expect(sc.listen_calls == 2);
    }
    {
      // Event streams unavailable: backoff fallback, no further listen attempts.
      Script sc;
      sc.listen_exit = 1;
      sc.attach = false;
      sc.views = {view_json("OPEN", stale, false), view_json("OPEN", stale, false),
                  view_json("OPEN", expected, false)};
      auto res = run_case(sc, std::chrono::seconds{60});
      expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
      expect(sc.listen_calls == 1);
      expect(sc.view_calls == std::size_t{3});
    }
    {
      // Never converges: fails closed within the budget.
      Script sc;
      sc.listen_exit = 8;
      sc.listen_delay_ms = 30;
      sc.views = {view_json("OPEN", stale, false)};
      auto start = std::chrono::steady_clock::now();
      auto res = run_case(sc, std::chrono::seconds{1});
      expect(!res.has_value() && res.error().code == shipkit::ExitCode::refused);
      expect(!res.has_value() && res.error().message.find("head is aaaaaaa") != std::string::npos);
      expect(std::chrono::steady_clock::now() - start < std::chrono::seconds{10});
    }
    {
      // Fallback with a dead stream also terminates (iteration and deadline caps).
      Script sc;
      sc.listen_exit = 1;
      sc.attach = false;
      sc.views = {view_json("OPEN", stale, false)};
      auto res = run_case(sc, std::chrono::seconds{1});
      expect(!res.has_value() && res.error().code == shipkit::ExitCode::refused);
      expect(sc.listen_calls == 1);
    }
    {
      Script sc;
      sc.views = {view_json("OPEN", "cccccccccccccccccccccccccccccccccccccccc", false)};
      auto res = run_case(sc, std::chrono::seconds{60});
      expect(!res.has_value() && res.error().code == shipkit::ExitCode::refused);
      expect(sc.listen_calls == 1);
      expect(sc.view_calls == std::size_t{1});
    }
    {
      Script sc;
      sc.views = {view_json("CLOSED", stale, false)};
      auto res = run_case(sc, std::chrono::seconds{60});
      expect(!res.has_value() && res.error().message.find("CLOSED") != std::string::npos);
    }
    {
      Script sc;
      sc.views = {view_json("OPEN", stale, true)};
      auto res = run_case(sc, std::chrono::seconds{60});
      expect(!res.has_value() && res.error().message.find("auto-merge") != std::string::npos);
    }
    {
      // Zero budget still reads the PR once and does not listen.
      Script sc;
      sc.views = {view_json("OPEN", expected, false)};
      auto res = run_case(sc, std::chrono::seconds{0});
      expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
      expect(sc.view_calls == std::size_t{1});
    }
    {
      // PR closes while waiting (first read stale, second closed).
      Script sc;
      sc.listen_exit = 8;
      sc.views = {view_json("OPEN", stale, false), view_json("CLOSED", stale, false)};
      auto res = run_case(sc, std::chrono::seconds{60});
      expect(!res.has_value() && res.error().message.find("CLOSED") != std::string::npos);
    }
    {
      // Auto-merge appears while waiting.
      Script sc;
      sc.listen_exit = 8;
      sc.views = {view_json("OPEN", stale, false), view_json("OPEN", stale, true)};
      auto res = run_case(sc, std::chrono::seconds{60});
      expect(!res.has_value() && res.error().message.find("auto-merge") != std::string::npos);
    }
    {
      // A third sha shows up while waiting, in the backoff fallback path.
      Script sc;
      sc.listen_exit = 1;
      sc.attach = false;
      sc.views = {view_json("OPEN", stale, false),
                  view_json("OPEN", "cccccccccccccccccccccccccccccccccccccccc", false)};
      auto res = run_case(sc, std::chrono::seconds{60});
      expect(!res.has_value() && res.error().message.find("moved to ccccccc") != std::string::npos);
      expect(sc.listen_calls == 1);
    }
  };

  "pr ship recovers a lagging PR head via ls-remote and event listen"_test = [] {
    TempDir tmp("shipkit-head");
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
    std::string const stale = "1111111111111111111111111111111111111111";
    auto body_file = tmp.path / "pr-body.md";
    write_file(body_file, "Test PR body\n");

    struct State {
      int stale_views = 1;
      int views = 0;
      int listens = 0;
      int ls_remote_calls = 0;
      bool allow_auto_merge = false;
      bool pr_auto_merge = false;
      std::string ls_remote_override;
      std::string issue_comments = "[]";
    } st;

    auto make_runner = [&](MockRunner &runner) {
      runner.tools_on_path = {"git", "gh", "sh"};
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (spec.argv[0] == "git") {
          if (std::find(spec.argv.begin(), spec.argv.end(), "ls-remote") != spec.argv.end()) {
            ++st.ls_remote_calls;
            if (!st.ls_remote_override.empty()) {
              return {0, st.ls_remote_override + "\trefs/heads/wt/feat\n", "", false};
            }
          }
          return real_runner.run(spec);
        }
        if (spec.argv[0] != "gh") {
          return real_runner.run(spec);
        }
        auto joined = shipkit::util::join(spec.argv, " ");
        if (joined.find("repo view") != std::string::npos) {
          return {0, R"({"nameWithOwner":"ray-manaloto/demo","defaultBranchRef":{"name":"main"}})",
                  "", false};
        }
        if (spec.argv.size() == 3 && spec.argv[1] == "api"
            && spec.argv[2] == "repos/ray-manaloto/demo") {
          return {0,
                  std::string(R"({"allow_auto_merge":)") + (st.allow_auto_merge ? "true" : "false")
                    + "}",
                  "", false};
        }
        if (joined.find("gh api user") != std::string::npos) {
          return {0, R"({"id":1428022,"login":"sortakool"})", "", false};
        }
        if (joined.find("pr list") != std::string::npos) {
          return {0, "[]", "", false};
        }
        if (joined.find("pr create") != std::string::npos) {
          return {0, "https://github.com/ray-manaloto/demo/pull/7\n", "", false};
        }
        if (joined.find("event listen") != std::string::npos) {
          ++st.listens;
          if (spec.on_stderr_line && !spec.on_stderr_line("Listening for events.")) {
            return {143, "", "", false, true};
          }
          return {0, "", "", false};
        }
        if (joined.find("pr view") != std::string::npos) {
          bool lag = st.views++ < st.stale_views;
          return {
            0,
            R"({"state":"OPEN","url":"https://github.com/ray-manaloto/demo/pull/7","headRefName":"wt/feat","baseRefName":"main","headRefOid":")"
              + (lag ? stale : head)
              + R"(","mergeCommit":null,"commits":[{"committedDate":"1970-01-01T00:00:00Z"}],"autoMergeRequest":)"
              + (st.pr_auto_merge ? R"({"enabledBy":"x"})" : "null") + "}",
            "", false};
        }
        if (joined.find("/rules/branches/") != std::string::npos) {
          return {1, "", "HTTP 403 Forbidden", false};
        }
        if (joined.find("/check-runs") != std::string::npos) {
          return {0,
                  R"({"check_runs":[{"name":"ci","status":"completed","conclusion":"success"}]})",
                  "", false};
        }
        if (joined.find("/issues/7/comments") != std::string::npos) {
          return {0, st.issue_comments, "", false};
        }
        if (joined.find("/comments") != std::string::npos) {
          return {0, "[]", "", false};
        }
        return {0, "", "", false};
      };
    };

    auto ship = [&](MockRunner &runner, std::ostringstream &out, std::ostringstream &err_out) {
      shipkit::PrShipOptions opts;
      opts.title = "Add feature";
      opts.body_file = body_file;
      opts.cwd = feature;
      opts.head_wait = std::chrono::seconds{5};
      return shipkit::run_pr_ship(runner, opts, out, err_out);
    };

    {
      // Lagging head, remote branch is ours: converge via listen, no create-time re-list.
      MockRunner runner;
      make_runner(runner);
      st.issue_comments =
        R"([{"user":{"login":"github-actions[bot]","type":"Bot"},"html_url":"https://x/openai","body":"Advisory OpenAI review"}])";
      std::ostringstream out;
      std::ostringstream err_out;
      auto res = ship(runner, out, err_out);
      expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
      expect(res.has_value() && res->verdict == "GREEN");
      expect(st.ls_remote_calls == 1);
      expect(st.listens >= 1);
      expect(res.has_value() && res->pr_number == 7);
      expect(res.has_value() && res->bot_comments.size() == std::size_t{1});
      expect(out.str().find("https://x/openai") != std::string::npos);
      // No pr:land task here, so the hint names the shipkit command.
      expect(out.str().find("shipkit pr land --pr 7") != std::string::npos) << out.str();
      expect(out.str().find("mise run pr:land") == std::string::npos);
    }
    {
      // A refused check event shortens the waits without shortening the total: CI that needs more
      // than max_waits re-reads still ends GREEN.
      MockRunner runner;
      make_runner(runner);
      st = State{};
      st.stale_views = 0;
      int reads = 0;
      auto const gh_and_git = runner.handler;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto const joined = shipkit::util::join(spec.argv, " ");
        if (joined.find("event listen") != std::string::npos) {
          if (spec.argv[6] == std::string(shipkit::kPrEventTypes)) {
            return {1, "", "HTTP 422: Unsupported event types: check_suite", false};
          }
          return {8, "", "", false};
        }
        if (joined.find("/check-runs") != std::string::npos && ++reads <= 20) {
          return {0, R"({"check_runs":[{"name":"ci","status":"in_progress","conclusion":null}]})",
                  "", false};
        }
        return gh_and_git(spec);
      };
      std::ostringstream out;
      std::ostringstream err_out;
      auto res = ship(runner, out, err_out);
      expect(res.has_value() && res->verdict == "GREEN")
        << (res.has_value() ? res->verdict : res.error().message);
      expect(reads > 13);
    }
    // A listener that returns at once: reads stay 10s apart, on both wait paths.
    for (bool const refused : {false, true}) {
      MockRunner runner;
      make_runner(runner);
      st = State{};
      st.stale_views = 0;
      runner.fake_now = std::chrono::steady_clock::time_point{};
      int reads = 0;
      auto const gh_and_git = runner.handler;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        auto const joined = shipkit::util::join(spec.argv, " ");
        if (joined.find("event listen") != std::string::npos) {
          if (refused && spec.argv[6] == std::string(shipkit::kPrEventTypes)) {
            return {1, "", "HTTP 422: Unsupported event types: check_suite", false};
          }
          return {0, "", "", false};
        }
        if (joined.find("/check-runs") != std::string::npos) {
          ++reads;
          return {0, R"({"check_runs":[{"name":"ci","status":"in_progress","conclusion":null}]})",
                  "", false};
        }
        return gh_and_git(spec);
      };
      shipkit::PrShipOptions opts;
      opts.title = "Add feature";
      opts.body_file = body_file;
      opts.cwd = feature;
      opts.wait_timeout = "60s";
      opts.max_waits = 6;
      std::ostringstream out;
      std::ostringstream err_out;
      auto res = shipkit::run_pr_ship(runner, opts, out, err_out);
      expect(!res.has_value() && res.error().code == shipkit::ExitCode::timeout);
      auto const elapsed =
        std::chrono::duration_cast<std::chrono::seconds>(runner.fake_now->time_since_epoch())
          .count();
      // Not refused: 6 waits, so 7 reads, 60s. Refused: the 360s total, one read per 10s.
      expect(elapsed == (refused ? 360 : 60)) << elapsed;
      expect(reads == (refused ? 37 : 7)) << reads;
    }
    {
      // A repository with its own pr:land task is told to run it.
      MockRunner runner;
      make_runner(runner);
      st = State{};
      st.stale_views = 0;
      runner.tools_on_path.emplace_back("mise");
      auto const gh_and_git = runner.handler;
      runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
        if (spec.argv[0] == "mise") {
          return {0,
                  R"([{"name":"pr:land","source":")" + (feature / "mise.toml").string() + R"("}])",
                  "", false};
        }
        return gh_and_git(spec);
      };
      std::ostringstream out;
      std::ostringstream err_out;
      auto res = ship(runner, out, err_out);
      expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
      expect(out.str().find("mise run pr:land") != std::string::npos) << out.str();
    }
    {
      // Someone else moved the branch: fail closed with no listen at all.
      MockRunner runner;
      make_runner(runner);
      st = State{};
      st.ls_remote_override = "2222222222222222222222222222222222222222";
      std::ostringstream out;
      std::ostringstream err_out;
      auto res = ship(runner, out, err_out);
      expect(!res.has_value() && res.error().code == shipkit::ExitCode::refused);
      expect(!res.has_value() && res.error().message.find("moved") != std::string::npos);
      expect(st.ls_remote_calls == 1);
      expect(st.listens == 0);
    }
    {
      // Already in sync: neither ls-remote nor listen runs.
      MockRunner runner;
      make_runner(runner);
      st = State{};
      st.stale_views = 0;
      std::ostringstream out;
      std::ostringstream err_out;
      auto res = ship(runner, out, err_out);
      expect(res.has_value());
      expect(st.ls_remote_calls == 0 && st.listens == 0);
    }
    {
      // Repo-level allow_auto_merge is only a capability: warn and proceed when the PR
      // itself has no auto-merge request.
      MockRunner runner;
      make_runner(runner);
      st = State{};
      st.stale_views = 0;
      st.allow_auto_merge = true;
      std::ostringstream out;
      std::ostringstream err_out;
      auto res = ship(runner, out, err_out);
      expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
      expect(res.has_value() && res->verdict == "GREEN");
      expect(err_out.str().find("allow_auto_merge is on") != std::string::npos);
    }
    {
      // An actual auto-merge request on the PR still refuses, because shipkit merges directly.
      MockRunner runner;
      make_runner(runner);
      st = State{};
      st.stale_views = 0;
      st.allow_auto_merge = true;
      st.pr_auto_merge = true;
      std::ostringstream out;
      std::ostringstream err_out;
      auto res = ship(runner, out, err_out);
      expect(!res.has_value() && res.error().code == shipkit::ExitCode::refused);
      expect(!res.has_value()
             && res.error().message.find("auto-merge is set on #7") != std::string::npos);
    }
  };

#ifdef __linux__
  // Opening /proc/self/mem works, its size is 0 and its first read fails.
  "a failed read is never the end of a file"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("short-read");
    auto const empty = tmp.path / "empty";
    write_file(empty, "");
    fs::path const broken = "/proc/self/mem";
    for (auto const &[a, b] : {std::pair(broken, empty), std::pair(empty, broken)}) {
      auto const same = shipkit::util::detail::same_file_bytes(a, b);
      expect(!same && same.error().contains(broken.string() + ": cannot read")) << a.string();
    }
    // Both hold the same bytes, but more than their size says.
    fs::path const grows = "/proc/version";
    auto const same = shipkit::util::detail::same_file_bytes(grows, grows);
    expect(!same && same.error().contains("changed while it was read"));

    auto const config = tmp.path / ".shipkit.toml";
    fs::create_symlink(broken, config);
    auto const loaded = shipkit::load_repo_config(tmp.path);
    expect(!loaded && loaded.error().message.contains("cannot read " + config.string()));
  };
#endif

  "files of every length are read and compared whole"_test = [] {
    using shipkit::util::read_file;
    using shipkit::util::detail::same_file_bytes;
    TempDir tmp("whole-read");
    auto const a = tmp.path / "a";
    auto const b = tmp.path / "b";
    for (std::size_t const size : {0, 1, 16383, 16384, 16385, 32768}) {
      std::string const text(size, 'x');
      write_file(a, text);
      write_file(b, text);
      expect(read_file(a) == text) << size;
      expect(same_file_bytes(a, b) == true) << size;
      write_file(b, text + "x");
      expect(same_file_bytes(a, b) == false && same_file_bytes(b, a) == false) << size;
      if (size > 0) {
        write_file(b, text.substr(1) + "y");
        expect(same_file_bytes(a, b) == false) << size;
      }
    }
    expect(!read_file(tmp.path / "gone") && !read_file(tmp.path));
  };

#ifdef __GLIBC__
  "a read that fails after a full part is an error"_test = [] {
    std::size_t left = 16384;
    ::cookie_io_functions_t io{};
    io.read = [](void *cookie, char *out, std::size_t size) -> ::ssize_t {
      auto &rest = *static_cast<std::size_t *>(cookie);
      if (rest == 0) {
        errno = EIO;
        return -1;
      }
      auto const count = std::min(rest, size);
      std::fill_n(out, count, 'x');
      rest -= count;
      return static_cast<::ssize_t>(count);
    };
    shipkit::util::detail::OpenFile const file(::fopencookie(&left, "rb", io));
    std::array<char, 16384> part{};
    expect(shipkit::util::detail::read_part(file, part) == part.size());
    expect(!shipkit::util::detail::read_part(file, part));
  };
#endif

  "copy_plan_tree saves a new plan, skips the same one and never overwrites"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("plan-copy");
    auto const src = tmp.path / "wt" / "plan";
    auto const main = tmp.path / "main";
    auto const dst = main / "plan";
    auto const outside = tmp.path / "outside";
    write_file(outside / "victim.md", "untouched");
    write_file(src / "task_plan.md", "# plan v2\n");
    write_file(src / "nested" / "deep" / "notes.md", "notes\n");
    write_file(src / std::string(255, 'n'), "longest name");
    write_file(src / "big.bin", std::string(16384 * 2, 'b'));
    fs::create_directories(src / "empty");
    fs::create_symlink(outside, src / "folder-link");
    fs::create_symlink("task_plan.md", src / "alias.md");
    fs::create_symlink("gone.md", src / "dangling.md");
    auto const wanted = snapshot(src);

    // A new plan. Links stay links and are not followed, and a private folder stays private.
    fs::permissions(src / "nested", fs::perms::owner_all);
    expect(shipkit::util::copy_plan_tree(src, dst).has_value());
    expect(snapshot(dst) == wanted);
    expect(fs::status(dst / "nested").permissions() == fs::perms::owner_all);
    expect(std::distance(fs::directory_iterator(main), fs::directory_iterator()) == 1);

    // The same plan again: nothing is written, and times and permissions do not count.
    auto const old_time = fs::file_time_type::clock::now() - std::chrono::hours{48};
    fs::last_write_time(dst / "task_plan.md", old_time);
    auto const kept_time = fs::last_write_time(dst / "task_plan.md");
    fs::permissions(dst / "task_plan.md", fs::perms::owner_read);
    expect(shipkit::util::copy_plan_tree(src, dst).has_value());
    expect(snapshot(dst) == wanted);
    expect(fs::last_write_time(dst / "task_plan.md") == kept_time);

    // Everything else is refused, names the entry and changes nothing on either side.
    struct Case {
      std::string entry;
      std::function<void()> change;
    };
    auto const task = dst / "task_plan.md";
    auto const notes = dst / "nested" / "deep" / "notes.md";
    for (auto const &row : std::vector<Case>{
           {"task_plan.md", [&] { write_file(task, "# plan v1\n"); }},
           {"task_plan.md", [&] { write_file(task, "# plan v2\nand more\n"); }},
           {"big.bin", [&] { write_file(dst / "big.bin", std::string(16384 * 2 - 1, 'b') + "c"); }},
           {"only-in-main.md", [&] { write_file(dst / "nested" / "only-in-main.md", "old"); }},
           {"empty/folder", [&] { fs::create_directories(dst / "empty" / "folder"); }},
           {"notes.md", [&] { fs::remove(notes); }},
           {"empty", [&] { fs::remove(dst / "empty"); }},
           {"task_plan.md",
            [&] {
              fs::remove(task);
              write_file(task / "old.md", "only copy");
            }},
           {"nested",
            [&] {
              fs::remove_all(dst / "nested");
              write_file(dst / "nested", "a file");
            }},
           {"task_plan.md",
            [&] {
              fs::remove(task);
              fs::create_symlink(outside / "victim.md", task);
            }},
           {"task_plan.md",
            [&] {
              fs::remove(task);
              fs::create_symlink("gone.md", task);
            }},
           {"nested",
            [&] {
              fs::remove_all(dst / "nested");
              fs::create_symlink(src / "nested", dst / "nested");
            }},
           {"alias.md",
            [&] {
              fs::remove(dst / "alias.md");
              write_file(dst / "alias.md", "# plan v2\n");
            }},
           {"alias.md",
            [&] {
              fs::remove(dst / "alias.md");
              fs::create_symlink("./task_plan.md", dst / "alias.md");
            }},
           {"task_plan.md",
            [&] {
              fs::remove(task);
              expect(::mkfifo(task.c_str(), 0600) == 0);
            }},
           // The whole folder: empty, a file, a link to a folder, to the source and to nothing.
           {"plan", [&] { fs::create_directories(dst); }},
           {"plan", [&] { write_file(dst, "a file"); }},
           {"plan", [&] { fs::create_symlink(outside, dst); }},
           {"plan", [&] { fs::create_symlink(src, dst); }},
           {"plan", [&] { fs::create_symlink("gone", dst); }},
         }) {
      fs::remove_all(main);
      if (row.entry != "plan") {
        expect(shipkit::util::copy_plan_tree(src, dst).has_value());
      } else {
        fs::create_directories(main);
      }
      row.change();
      auto const before = snapshot(main);
      auto const res = shipkit::util::copy_plan_tree(src, dst);
      expect(!res.has_value()) << row.entry;
      expect(!res.has_value() && res.error().contains(row.entry)) << row.entry;
      expect(!res.has_value() && res.error().contains("Compare " + src.string())) << row.entry;
      expect(snapshot(main) == before) << row.entry;
      expect(snapshot(src) == wanted) << row.entry;
      expect(snapshot(outside).size() == 1u) << row.entry;
    }

    // The source folder itself, reached by another way, and a source that is a link.
    fs::remove_all(main);
    fs::create_symlink(tmp.path / "wt", tmp.path / "alias");
    expect(!shipkit::util::copy_plan_tree(src, tmp.path / "alias" / "plan").has_value());
    fs::create_symlink(src, tmp.path / "rootlink");
    expect(!shipkit::util::copy_plan_tree(tmp.path / "rootlink", dst).has_value());
    expect(snapshot(src) == wanted);
    expect(!fs::exists(main));

    // A copy that breaks off leaves nothing, and what others left there stays and does not disturb.
    auto const odd = src / "zz-last";
    expect(::mkfifo(odd.c_str(), 0600) == 0);
    expect(!shipkit::util::copy_plan_tree(src, dst).has_value());
    expect(!fs::exists(main));
    write_file(main / ".shipkit-save-killed" / "plan" / "task_plan.md", "half");
    write_file(main / "other" / "notes.md", "other plan");
    auto const others = snapshot(main);
    expect(!shipkit::util::copy_plan_tree(src, dst).has_value());
    expect(snapshot(main) == others);
    fs::remove(odd);
    expect(shipkit::util::copy_plan_tree(src, dst).has_value());
    expect(snapshot(dst) == wanted);
    expect(snapshot(main).size() == others.size() + wanted.size() + 1);
  };

  "check_plan_save refuses what cannot be saved before anything is copied"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("plan-check");
    auto const worktree = tmp.path / "wt";
    auto const plan = worktree / ".planning" / "plan";
    auto const main = tmp.path / "main";
    auto const dst = main / ".planning" / "plan";
    write_file(plan / "task_plan.md", "plan");
    fs::create_directories(main);
    auto check = [&] { return shipkit::util::check_plan_save(plan, dst, worktree); };

    expect(check().has_value());
    expect(!fs::exists(main / ".planning"));
    // The copy would be deleted with the worktree, also when it is there already.
    write_file(worktree / "kept" / "notes.md", "in the worktree");
    fs::create_directory_symlink(worktree / "kept", main / ".planning");
    expect(!check().has_value());
    write_file(worktree / "kept" / "plan" / "task_plan.md", "plan");
    expect(!check().has_value());
    fs::remove(main / ".planning");
    // Entries that cannot be copied.
    expect(::mkfifo((plan / "pipe").c_str(), 0600) == 0);
    expect(!check().has_value());
    fs::remove(plan / "pipe");
    if (::geteuid() != 0) {
      fs::permissions(plan / "task_plan.md", fs::perms::none);
      expect(!check().has_value());
      fs::permissions(plan / "task_plan.md", fs::perms::owner_all);
    }
    // The same plan is there, then another one.
    write_file(dst / "task_plan.md", "plan");
    expect(check().has_value());
    write_file(dst / "task_plan.md", "older");
    expect(!check().has_value());
  };

  "check_plan_entries accepts only links that stay inside their own plan"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("plan-links");
    auto const planning = tmp.path / "wt" / ".planning";
    auto const plan = planning / "plan";
    write_file(plan / "task_plan.md", "plan");
    write_file(planning / "other" / "notes.md", "other");
    write_file(tmp.path / "outside.md", "outside");
    fs::create_directories(plan / "sub");
    fs::create_directories(plan / "a" / "b");
    fs::create_symlink("task_plan.md", plan / "inner.md");
    fs::create_symlink("a/b", plan / "down");
    fs::create_symlink("../..", plan / "a" / "b" / "up"); // The plan folder itself.
    auto const link = plan / "sub" / "link";

    struct Case {
      fs::path target;
      bool safe;
    };
    for (auto const &row : std::vector<Case>{
           {"../task_plan.md", true},
           {"../inner.md", true},
           {"../a/b/up/task_plan.md", true},
           {"../missing.md", true},
           {"link", true},
           {"../../other/notes.md", false},
           {"../../../../outside.md", false},
           {"../../missing.md", false},
           {"missing/../../../missing.md", false},
           // Out of the plan and back in: the saved link would depend on the place.
           {"../../plan/task_plan.md", false},
           {plan / "task_plan.md", false},
           {tmp.path / "outside.md", false},
           {tmp.path / "missing.md", false},
           // Read as text this climbs out, although the link in it leads down.
           {"../down/../../task_plan.md", false},
           // Read as text these stay inside, but the link in them leads up.
           {"../a/b/up/../other/notes.md", false},
           {"../a/b/up/../missing.md", false},
           {"../a/b/up/../plan/task_plan.md", false},
         }) {
      fs::create_symlink(row.target, link);
      auto const res = shipkit::util::check_plan_entries(plan);
      expect(res.has_value() == row.safe) << row.target.string();
      expect(res.has_value() || res.error().contains(link.string() + ": links to "))
        << row.target.string();
      fs::remove(link);
    }
    // A plan folder that is itself a link.
    fs::create_directory_symlink("plan", planning / "linked");
    expect(!shipkit::util::check_plan_entries(planning / "linked").has_value());
    if (::geteuid() != 0) {
      // What cannot be inspected may lead anywhere.
      fs::permissions(plan / "a", fs::perms::none);
      auto const unknown = shipkit::util::check_plan_entries(plan);
      fs::permissions(plan / "a", fs::perms::owner_all);
      expect(!unknown.has_value());
    }
  };

  "worktree root resolution: precedence, expansion and validation"_test = [] {
    namespace fs = std::filesystem;
    fs::path const main_root = "/srv/src/repo";
    auto resolve = [&](shipkit::WorktreeRootInput in) {
      if (!in.home.has_value()) {
        in.home = "/srv/tester-home";
      }
      return shipkit::resolve_worktree_root(in, main_root);
    };

    {
      // Root unset: no root, no warning.
      auto r = resolve({});
      expect(r.has_value() && !r->root.has_value() && r->warnings.empty());
    }
    {
      // Root from env.
      auto r = resolve({.env = "/wt"});
      expect(r.has_value() && r->root == fs::path("/wt"));
      expect(r.has_value() && r->source == "SHIPKIT_WORKTREE_ROOT");
    }
    {
      // Root from config.
      auto r = resolve({.config = "/cfg/wt"});
      expect(r.has_value() && r->root == fs::path("/cfg/wt"));
      expect(r.has_value() && r->source.find(".shipkit.toml") != std::string::npos);
    }
    {
      // Flag beats env beats config.
      auto all = resolve({.flag = "/from-flag", .env = "/from-env", .config = "/from-config"});
      expect(all.has_value() && all->root == fs::path("/from-flag"));
      auto env_cfg = resolve({.env = "/from-env", .config = "/from-config"});
      expect(env_cfg.has_value() && env_cfg->root == fs::path("/from-env"));
    }
    {
      // A leading ~/ expands to $HOME; so does a bare ~.
      auto r = resolve({.env = "~/dev/worktrees"});
      expect(r.has_value() && r->root == fs::path("/srv/tester-home/dev/worktrees"));
      auto bare = resolve({.flag = "~"});
      expect(bare.has_value() && bare->root == fs::path("/srv/tester-home"));
      // ~/ without a usable $HOME is refused rather than guessed.
      auto no_home = shipkit::resolve_worktree_root({.env = "~/wt"}, main_root);
      expect(!no_home.has_value());
    }
    {
      // Trailing slashes and dot segments normalize away.
      auto r = resolve({.env = "/wt/./a/../b/"});
      expect(r.has_value() && r->root == fs::path("/wt/b"));
    }
    {
      // Relative roots are rejected, from any layer.
      expect(!resolve({.flag = "relative/wt"}).has_value());
      expect(!resolve({.env = "wt"}).has_value());
      expect(!resolve({.config = "./wt"}).has_value());
      expect(!resolve({.env = "~other/wt"}).has_value());
    }
    {
      // The repository itself and anything inside it are rejected; a sibling
      // directory with a shared name prefix is fine; the parent is refused (see below).
      expect(!resolve({.env = "/srv/src/repo"}).has_value());
      expect(!resolve({.env = "/srv/src/repo/"}).has_value());
      expect(!resolve({.env = "/srv/src/repo/.worktrees"}).has_value());
      expect(!resolve({.flag = "/srv/src/repo/a/b"}).has_value());
      expect(!resolve({.env = "/srv/src"}).has_value());
      expect(resolve({.env = "/srv/src/repo-worktrees"}).has_value());
    }
    {
      // The filesystem root is never a worktree root.
      expect(!resolve({.env = "/"}).has_value());
    }
    {
      // An empty env value is unset (with a warning) and falls through to config.
      auto r = resolve({.env = ""});
      expect(r.has_value() && !r->root.has_value());
      expect(r.has_value() && r->warnings.size() == 1u);
      auto cfg = resolve({.env = "", .config = "/cfg/wt"});
      expect(cfg.has_value() && cfg->root == fs::path("/cfg/wt"));
      expect(cfg.has_value() && cfg->warnings.size() == 1u);
      // An empty flag or config value is an error, never a path at /.
      expect(!resolve({.flag = ""}).has_value());
      expect(!resolve({.config = ""}).has_value());
    }
  };

  "worktree path helper: sibling by default, <root>/<repo>/<slug> with a root"_test = [] {
    namespace fs = std::filesystem;
    fs::path const main_root = "/srv/src/repo";
    expect(shipkit::worktree_dir_for(main_root, "topic", std::nullopt)
           == fs::path("/srv/src/repo-topic"));
    expect(shipkit::worktree_dir_for(main_root, "topic", fs::path("/wt"))
           == fs::path("/wt/repo/topic"));

    auto unset = shipkit::worktree_known_paths(main_root, "topic", std::nullopt);
    expect(unset == std::vector<fs::path>{"/srv/src/repo-topic"});

    auto set = shipkit::worktree_known_paths(main_root, "topic", fs::path("/wt"));
    expect(set.size() == 3u);
    expect(set.front() == fs::path("/wt/repo/topic"));
    expect(set[1] == fs::path("/srv/src/repo-topic"));
    expect(set[2] == fs::path("/srv/src/repo.worktrees/topic"));
  };

  "worktree root from .shipkit.toml, env and flag via current_worktree_root"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("shipkit-root-cfg");
    auto const repo = tmp.path / "repo";
    fs::create_directories(repo);
    auto const base = shipkit::util::normalize_path(tmp.path);
    auto const cfg_root = base / "cfg-root";
    auto const env_root = base / "env-root";
    auto const flag_root = base / "flag-root";
    ScopedEnv home("HOME", base.string());

    {
      // No config, no env: unset.
      ScopedEnv env("SHIPKIT_WORKTREE_ROOT", std::nullopt);
      auto r = shipkit::current_worktree_root(repo);
      expect(r.has_value() && !r->root.has_value());
    }

    write_file(repo / ".shipkit.toml", "[worktree]\nroot = \"~/cfg-root\" # declared once\n");
    auto cfg = shipkit::load_repo_config(repo);
    expect(cfg.has_value() && cfg->worktree_root == std::optional<std::string>("~/cfg-root"));

    {
      ScopedEnv env("SHIPKIT_WORKTREE_ROOT", std::nullopt);
      auto r = shipkit::current_worktree_root(repo);
      expect(r.has_value() && r->root == cfg_root) << (r.has_value() ? "" : r.error().message);
    }
    {
      ScopedEnv env("SHIPKIT_WORKTREE_ROOT", env_root.string());
      auto r = shipkit::current_worktree_root(repo);
      expect(r.has_value() && r->root == env_root);
      auto flagged = shipkit::current_worktree_root(repo, flag_root.string());
      expect(flagged.has_value() && flagged->root == flag_root);
    }
    {
      // Empty env: unset plus a warning, so the config root still applies.
      ScopedEnv env("SHIPKIT_WORKTREE_ROOT", "");
      auto r = shipkit::current_worktree_root(repo);
      expect(r.has_value() && r->root == cfg_root && r->warnings.size() == 1u);
    }
    {
      // A root inside the repository is refused even when it comes from the environment.
      ScopedEnv env("SHIPKIT_WORKTREE_ROOT", (repo / "wt").string());
      expect(!shipkit::current_worktree_root(repo).has_value());
    }

    write_file(repo / ".shipkit.toml", "[worktree]\nbogus = \"x\"\n");
    expect(!shipkit::load_repo_config(repo).has_value());
  };

  "prune saves a plan only if its links stay inside its own folder"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("shipkit-prune-links");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
    ScopedEnv home("HOME", tmp.path.string());
    ScopedEnv root("SHIPKIT_WORKTREE_ROOT", (tmp.path / "work").string());
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.front() == "hc") {
        return {0, "[]", "", false};
      }
      if (spec.argv.front() == "ps") {
        return {0, "1 0 S init\n", "", false};
      }
      return runner.real.run(spec);
    };
    auto read = [](fs::path const &file) -> std::string {
      if (std::error_code ec; !fs::is_regular_file(file, ec)) {
        return "not a file";
      }
      std::ifstream in(file);
      return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };

    auto const origin = tmp.path / "origin.git";
    auto const main_repo = tmp.path / "repo";
    (void)git_cmd(runner, tmp.path, {"init", "-q", "--bare", "-b", "main", origin.string()});
    (void)git_cmd(runner, tmp.path, {"init", "-q", "-b", "main", main_repo.string()});
    (void)git_cmd(runner, main_repo, {"remote", "add", "origin", origin.string()});
    write_file(main_repo / ".gitignore", ".planning\nmise.local.toml\nscratch\n");
    commit_file(runner, main_repo, "README");
    (void)git_cmd(runner, main_repo, {"add", ".gitignore"});
    (void)git_cmd(runner, main_repo, {"commit", "-q", "-m", "ignore plans"});
    (void)git_cmd(runner, main_repo, {"push", "-q", "-u", "origin", "main"});
    (void)git_cmd(runner, main_repo, {"remote", "set-head", "origin", "main"});

    std::string reviews;
    auto add_merged = [&](std::string const &slug) {
      auto const where = tmp.path / "work" / "repo" / slug;
      fs::create_directories(where.parent_path());
      (void)git_cmd(runner, main_repo,
                    {"worktree", "add", "-q", "-b", "wt/" + slug, where.string()});
      commit_file(runner, where, slug + ".txt");
      write_file(where / "mise.local.toml", "[env]\nPLAN_ID = \"plan-" + slug + "\"\n");
      reviews += "{\"plan_id\":\"plan-" + slug
                 + "\",\"outcome\":\"applied\",\"timestamp_unix_ns\":1800000000000000000}\n";
      (void)git_cmd(runner, main_repo,
                    {"merge", "-q", "--no-ff", "-m", "merge " + slug, "wt/" + slug});
      return where;
    };
    auto const plans = main_repo / ".planning";
    auto const outside = tmp.path / "outside";
    write_file(outside / "private.md", "private");

    // Links that stay inside the plan, one of them leading nowhere.
    auto const inner = add_merged("inner");
    write_file(inner / ".planning" / "plan-inner" / "sub" / "notes.md", "notes");
    fs::create_symlink("sub/notes.md", inner / ".planning" / "plan-inner" / "file.md");
    fs::create_symlink("sub", inner / ".planning" / "plan-inner" / "folder");
    fs::create_symlink("../gone.md", inner / ".planning" / "plan-inner" / "sub" / "gone.md");
    // Every link below leads out of its plan: refused, and the worktree stays.
    auto add_link = [&](std::string const &slug, fs::path const &target) {
      auto const where = add_merged(slug);
      auto const plan = where / ".planning" / ("plan-" + slug);
      write_file(plan / "task_plan.md", "# plan\n");
      fs::create_symlink(target, plan / "link.md");
      return where;
    };
    // The saved link would lead to another place, because the worktree is not beside the checkout.
    write_file(tmp.path / "work" / "repo" / "notes.md", "outside");
    auto const relative = add_link("relative", "../../../notes.md");
    auto const absolute = add_link("absolute", outside / "private.md");
    // The worktree's own plan-b would replace the only copy.
    write_file(plans / "plan-b" / "notes.md", "only copy");
    auto const replaced = add_link("replaced", plans / "plan-b" / "notes.md");
    write_file(replaced / ".planning" / "plan-b" / "notes.md", "new");
    auto const sibling = add_link("sibling", "../plan-other/notes.md");
    write_file(sibling / ".planning" / "plan-other" / "notes.md", "other");
    auto const scratch = add_link("scratch", "../../scratch/data.md");
    write_file(scratch / "scratch" / "data.md", "only copy");
    // A file where the main checkout has a folder, and the reverse. The first plan is new.
    auto const types = add_merged("types");
    write_file(types / ".planning" / "plan-new" / "notes.md", "new");
    write_file(types / ".planning" / "plan-types" / "was_folder", "file now");
    write_file(types / ".planning" / "plan-types" / "was_file" / "notes.md", "folder now");
    write_file(plans / "plan-types" / "was_folder" / "old.md", "old");
    write_file(plans / "plan-types" / "was_file", "old");
    // The same plan is saved already, and a dangling link has the plan's name.
    auto const same = add_merged("same");
    write_file(same / ".planning" / "plan-same" / "notes.md", "same");
    write_file(plans / "plan-same" / "notes.md", "same");
    auto const taken = add_merged("taken");
    write_file(taken / ".planning" / "plan-taken" / "notes.md", "notes");
    fs::create_symlink("gone", plans / "plan-taken");
    // Entries that are no plan folder, the pointer of the planning tool, and a Git lock.
    auto const loose = add_merged("loose");
    write_file(loose / ".planning" / "plan-loose" / "task_plan.md", "# plan\n");
    write_file(loose / ".planning" / "notes.md", "only copy");
    auto const pointer = add_merged("pointer");
    write_file(pointer / ".planning" / ".active_plan", "plan-pointer\n");
    auto const looselink = add_merged("looselink");
    write_file(looselink / ".planning" / "plan-looselink" / "task_plan.md", "# plan\n");
    fs::create_symlink("plan-looselink/task_plan.md", looselink / ".planning" / "current.md");
    auto const gitlock = add_merged("gitlock");
    write_file(gitlock / ".planning" / "plan-gitlock" / "task_plan.md", "# plan\n");
    write_file(
      fs::path(git_cmd(runner, gitlock, {"rev-parse", "--absolute-git-dir"})) / "index.lock", "");
    // The plan folder itself is a link: refused, and the worktree stays.
    auto const linked = add_merged("linked");
    fs::create_directories(linked / ".planning");
    fs::create_directory_symlink(outside, linked / ".planning" / "plan-linked");
    (void)git_cmd(runner, main_repo, {"push", "-q", "origin", "main"});
    write_file(tmp.path / "state" / "agy-learn" / "reviews.jsonl", reviews);

    auto const plans_before = snapshot(plans);
    std::ostringstream out;
    std::ostringstream err_out;
    auto const res = shipkit::run_worktree_audit(
      runner, {main_repo, std::nullopt, true, false, 3.0}, out, err_out);
    expect(!res.has_value() && res.error().code == shipkit::ExitCode::check_failed);
    auto failed = [&](std::string const &branch) {
      std::istringstream lines(out.str());
      for (std::string line; std::getline(lines, line);) {
        if (line.starts_with("failed: ") && line.contains(branch + ":")) {
          auto const loose_name = branch == "wt/loose"       ? ".planning/notes.md"
                                  : branch == "wt/looselink" ? ".planning/current.md"
                                  : branch == "wt/gitlock"   ? "index.lock"
                                  : branch == "wt/edited"    ? " marked: edited.txt. "
                                                             : "cannot preserve";
          expect(line.contains(loose_name)) << line;
          return true;
        }
      }
      return false;
    };

    expect(!fs::exists(inner) && !failed("wt/inner"));
    expect(fs::is_symlink(plans / "plan-inner" / "file.md"));
    expect(read(plans / "plan-inner" / "file.md") == "notes");
    expect(read(plans / "plan-inner" / "folder" / "notes.md") == "notes");
    expect(fs::is_symlink(plans / "plan-inner" / "sub" / "gone.md"));

    expect(!fs::exists(same) && !failed("wt/same"));
    expect(!fs::exists(pointer) && !failed("wt/pointer"));
    expect(read(loose / ".planning" / "notes.md") == "only copy");
    for (auto const &where : {types, taken, loose, looselink, gitlock}) {
      auto const slug = where.filename().string();
      expect(fs::exists(where) && failed("wt/" + slug)) << slug;
    }
    expect(!res.has_value() && !res.error().message.contains("stashes"));
    // The next run fails at the same worktrees. Unreadable stashes are named beside that.
    write_file(main_repo / ".git" / "refs" / "stash", "garbage\n");
    auto const both = shipkit::run_worktree_audit(
      runner, {main_repo, std::nullopt, true, false, 3.0}, out, err_out);
    fs::remove(main_repo / ".git" / "refs" / "stash");
    expect(!both.has_value() && both.error().code == shipkit::ExitCode::check_failed
           && both.error().message.contains("one or more removals failed")
           && both.error().message.contains("cannot read the stashes"));
    // Only the new plan came in. Nothing of a refused worktree did, and nothing was changed.
    auto plans_after = snapshot(plans);
    std::erase_if(plans_after,
                  [](auto const &item) { return item.first.starts_with("plan-inner"); });
    expect(plans_after == plans_before);

    expect(fs::exists(linked) && failed("wt/linked"));
    expect(!fs::exists(plans / "plan-linked"));

    for (auto const &where : {relative, absolute, replaced, sibling, scratch}) {
      auto const slug = where.filename().string();
      expect(fs::exists(where) && failed("wt/" + slug)) << slug;
      expect(!fs::exists(plans / ("plan-" + slug))) << slug;
    }
    // Nothing of a refused worktree is copied, whichever plan is read first.
    expect(read(plans / "plan-b" / "notes.md") == "only copy");
    expect(!fs::exists(plans / "plan-other"));
    expect(read(scratch / "scratch" / "data.md") == "only copy");
    expect(read(outside / "private.md") == "private");

    // The second copy breaks off at a file size limit. The next run saves the rest.
    auto const half = add_merged("half");
    write_file(half / ".planning" / "plan-half-a" / "notes.md", "first");
    write_file(half / ".planning" / "plan-half-b" / "big.bin", std::string(3 << 20, 'b'));
    auto const half_wanted = snapshot(half / ".planning");
    (void)git_cmd(runner, main_repo, {"push", "-q", "origin", "main"});
    write_file(tmp.path / "state" / "agy-learn" / "reviews.jsonl", reviews);
    auto prune = [&] {
      out.str("");
      (void)shipkit::run_worktree_audit(runner, {main_repo, std::nullopt, true, false, 3.0}, out,
                                        err_out);
    };
    auto const before_half = snapshot(plans);
    struct rlimit old_limit{};
    expect(::getrlimit(RLIMIT_FSIZE, &old_limit) == 0);
    auto limit = old_limit;
    limit.rlim_cur = 1 << 20;
    auto *const old_handler = ::signal(SIGXFSZ, SIG_IGN);
    expect(::setrlimit(RLIMIT_FSIZE, &limit) == 0);
    prune();
    expect(::setrlimit(RLIMIT_FSIZE, &old_limit) == 0);
    (void)::signal(SIGXFSZ, old_handler);
    expect(fs::exists(half) && failed("wt/half")) << out.str();
    expect(out.str().contains("Already saved: "
                              + shipkit::util::normalize_path(plans / "plan-half-a").string()));
    expect(snapshot(half / ".planning") == half_wanted);
    auto after_half = snapshot(plans);
    expect(after_half.contains("plan-half-a/notes.md"));
    std::erase_if(after_half,
                  [](auto const &item) { return item.first.starts_with("plan-half-a"); });
    expect(after_half == before_half);
    prune();
    expect(!fs::exists(half) && !failed("wt/half")) << out.str();
    after_half = snapshot(plans);
    for (auto const &[name, text] : half_wanted) {
      expect(after_half[name] == text) << name;
    }

    // A worktree that shares the main checkout's plans: refused, and no plan entry is lost.
    // A file instead of the dangling link, which would stop the shared folder's listing earlier.
    fs::remove(plans / "plan-taken");
    write_file(plans / "plan-taken", "a file");
    auto const shared = add_merged("shared");
    fs::create_directory_symlink(plans, shared / ".planning");
    (void)git_cmd(runner, main_repo, {"push", "-q", "origin", "main"});
    write_file(tmp.path / "state" / "agy-learn" / "reviews.jsonl", reviews);
    auto const shared_before = snapshot(plans);
    out.str("");
    auto const again = shipkit::run_worktree_audit(
      runner, {main_repo, std::nullopt, true, false, 3.0}, out, err_out);
    expect(!again.has_value() && fs::exists(shared) && failed("wt/shared"));
    expect(out.str().contains("shared/.planning: is a link"));
    expect(snapshot(plans) == shared_before);

    // A file directly in `.planning` that Git tracks is in the merged commit, so it may go.
    auto const tracked = add_merged("tracked");
    write_file(tracked / ".planning" / "plan-tracked" / "notes.md", "notes");
    write_file(tracked / ".planning" / "README.md", "tracked");
    (void)git_cmd(runner, tracked, {"add", "-f", ".planning/README.md"});
    (void)git_cmd(runner, tracked, {"commit", "-q", "-m", "track a file"});
    (void)git_cmd(runner, main_repo, {"merge", "-q", "--no-ff", "-m", "again", "wt/tracked"});
    // The same with an untracked file beside it, and with an edit that Git was told to ignore.
    auto const mixed = add_merged("mixed");
    write_file(mixed / ".planning" / "notes.md", "only copy");
    auto const hidden = add_merged("hidden");
    (void)git_cmd(runner, hidden, {"update-index", "--assume-unchanged", ".planning/README.md"});
    write_file(hidden / ".planning" / "README.md", "only copy");
    // An edit outside `.planning` that Git was told to ignore, and a marked file without one.
    auto const marked = add_merged("marked");
    (void)git_cmd(runner, marked, {"update-index", "--skip-worktree", "marked.txt"});
    auto const edited = add_merged("edited");
    (void)git_cmd(runner, edited, {"update-index", "--skip-worktree", "edited.txt"});
    write_file(edited / "edited.txt", "only copy");
    (void)git_cmd(runner, main_repo, {"push", "-q", "origin", "main"});
    write_file(tmp.path / "state" / "agy-learn" / "reviews.jsonl", reviews);
    prune();
    expect(!fs::exists(tracked) && !failed("wt/tracked")) << out.str();
    expect(read(plans / "plan-tracked" / "notes.md") == "notes");
    expect(read(mixed / ".planning" / "notes.md") == "only copy");
    expect(out.str().contains("mixed/.planning/notes.md: is not a plan folder")) << out.str();
    expect(read(hidden / ".planning" / "README.md") == "only copy");
    expect(out.str().contains("hidden/.planning/README.md: is not a plan folder")) << out.str();
    expect(!fs::exists(marked) && !failed("wt/marked")) << out.str();
    expect(read(edited / "edited.txt") == "only copy" && failed("wt/edited")) << out.str();
    expect(out.str().contains(" marked: edited.txt. ")) << out.str();
  };

  "worktree rm and prune recognise legacy layouts with a root set"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("shipkit-wt-root");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv xdg("XDG_STATE_HOME", (tmp.path / "state").string());
    ScopedEnv home("HOME", tmp.path.string());
    auto const root = tmp.path / "wt-root";
    ScopedEnv env_root("SHIPKIT_WORKTREE_ROOT", root.string());
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.front() == "hc") {
        return {0, "[]", "", false};
      }
      if (spec.argv.front() == "ps") {
        return {0, "1 0 S init\n", "", false};
      }
      return runner.real.run(spec);
    };

    auto origin = tmp.path / "origin.git";
    auto main_repo = tmp.path / "src" / "repo";
    (void)git_cmd(runner, tmp.path, {"init", "-q", "--bare", "-b", "main", origin.string()});
    (void)git_cmd(runner, tmp.path, {"init", "-q", "-b", "main", main_repo.string()});
    (void)git_cmd(runner, main_repo, {"remote", "add", "origin", origin.string()});
    write_file(main_repo / ".gitignore", ".planning/\nmise.local.toml\n");
    commit_file(runner, main_repo, "README");
    (void)git_cmd(runner, main_repo, {"add", ".gitignore"});
    (void)git_cmd(runner, main_repo, {"commit", "-q", "-m", "ignore plans"});
    (void)git_cmd(runner, main_repo, {"push", "-q", "-u", "origin", "main"});
    (void)git_cmd(runner, main_repo, {"remote", "set-head", "origin", "main"});

    // Four merged wt/* worktrees: legacy sibling, legacy .worktrees, the new root, and one
    // somewhere shipkit never put a worktree.
    auto const sibling = main_repo.parent_path() / "repo-sib";
    auto const dotwt = main_repo.parent_path() / "repo.worktrees" / "dot";
    auto const rooted = root / "repo" / "new";
    auto const stray = tmp.path / "elsewhere" / "stray";
    std::string reviews;
    auto add_merged = [&](std::string const &slug, fs::path const &where) {
      fs::create_directories(where.parent_path());
      (void)git_cmd(runner, main_repo,
                    {"worktree", "add", "-q", "-b", "wt/" + slug, where.string()});
      commit_file(runner, where, slug + ".txt");
      write_file(where / "mise.local.toml", "[env]\nPLAN_ID = \"plan-" + slug + "\"\n");
      reviews += "{\"plan_id\":\"plan-" + slug
                 + "\",\"outcome\":\"applied\",\"timestamp_unix_ns\":1800000000000000000}\n";
    };
    add_merged("sib", sibling);
    add_merged("dot", dotwt);
    add_merged("new", rooted);
    add_merged("stray", stray);
    write_file(tmp.path / "state" / "agy-learn" / "reviews.jsonl", reviews);
    for (auto const *slug : {"sib", "dot", "new", "stray"}) {
      (void)git_cmd(
        runner, main_repo,
        {"merge", "-q", "--no-ff", "-m", std::string("merge ") + slug, std::string("wt/") + slug});
    }
    (void)git_cmd(runner, main_repo, {"push", "-q", "origin", "main"});

    // Prune keeps only the stray one: location alone must not strand the two legacy layouts.
    std::ostringstream out;
    std::ostringstream err_out;
    auto prune = shipkit::run_worktree_audit(runner, {main_repo, std::nullopt, true, false, 3.0},
                                             out, err_out);
    expect(prune.has_value()) << (prune.has_value() ? ""
                                                    : prune.error().message + "\n" + out.str());
    expect(!fs::exists(sibling));
    expect(!fs::exists(dotwt));
    expect(!fs::exists(rooted));
    expect(fs::exists(stray));
    bool stray_kept = false;
    if (prune.has_value() && prune->prune.has_value()) {
      for (auto const &line : prune->prune->kept) {
        stray_kept = stray_kept
                     || (line.find("wt/stray") != std::string::npos
                         && line.find("needs owner approval") != std::string::npos);
      }
    }
    expect(stray_kept);

    // rm finds each worktree through git, whichever layout it uses and whether or not the
    // environment still names the root it was created under.
    {
      auto res = shipkit::run_worktree_rm(runner, {"stray", true, false, main_repo}, out);
      expect(res.has_value()) << (res.has_value() ? "" : res.error().message);
      expect(res.has_value()
             && (res.has_value()
                 && shipkit::util::normalize_path(res->worktree_dir)
                      == shipkit::util::normalize_path(stray))
             && res->removed_worktree);
      expect(!fs::exists(stray));
    }
    {
      auto sib2 = main_repo.parent_path() / "repo-sib2";
      auto new2 = root / "repo" / "new2";
      (void)git_cmd(runner, main_repo, {"worktree", "add", "-q", "-b", "wt/sib2", sib2.string()});
      (void)git_cmd(runner, main_repo, {"worktree", "add", "-q", "-b", "wt/new2", new2.string()});
      auto r1 = shipkit::run_worktree_rm(runner, {"sib2", false, false, main_repo}, out);
      expect(r1.has_value()
             && shipkit::util::normalize_path(r1->worktree_dir)
                  == shipkit::util::normalize_path(sib2)
             && r1->removed_worktree && r1->deleted_branch);
      ScopedEnv unset_root("SHIPKIT_WORKTREE_ROOT", std::nullopt);
      auto r2 = shipkit::run_worktree_rm(runner, {"new2", false, false, main_repo}, out);
      expect(r2.has_value()
             && shipkit::util::normalize_path(r2->worktree_dir)
                  == shipkit::util::normalize_path(new2)
             && r2->removed_worktree && r2->deleted_branch);
      expect(!fs::exists(sib2) && !fs::exists(new2));
    }
  };

  "worktree rm saves the plans, also with --force"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("shipkit-rm-plans");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv home("HOME", tmp.path.string());
    ScopedEnv root("SHIPKIT_WORKTREE_ROOT", (tmp.path / "work").string());
    auto const main_repo = tmp.path / "repo";
    auto const plans = main_repo / ".planning";
    bool unlisted = false; // Git cannot list the commits of the branch.
    fs::path moving; // A worktree that commits as soon as its plan is saved.
    fs::path moving_after;
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.front() == "hc") {
        return {0, "[]", "", false};
      }
      if (spec.argv.front() == "ps") {
        return {0, "1 0 S init\n", "", false};
      }
      if (unlisted && std::ranges::contains(spec.argv, std::string("--branches"))) {
        return {128, "", "fatal: bad object", false};
      }
      if (!moving.empty() && fs::exists(moving_after)) {
        commit_file(runner.real, std::exchange(moving, {}), "moved.txt");
      }
      return runner.real.run(spec);
    };
    auto git = [&](fs::path const &where, std::vector<std::string> args) {
      return git_cmd(runner, where, std::move(args));
    };
    (void)git(tmp.path, {"init", "-q", "-b", "main", main_repo.string()});
    write_file(main_repo / ".gitignore", ".planning\n");
    // Git does not see a line with "only" in this file.
    write_file(main_repo / ".gitattributes", ".planning/README.md filter=drop\n");
    (void)git(main_repo, {"config", "filter.drop.clean", "sed /only/d"});
    (void)git(main_repo, {"add", ".gitignore", ".gitattributes"});
    (void)git(main_repo, {"commit", "-q", "-m", "base"});
    auto const base = git(main_repo, {"rev-parse", "HEAD"});
    write_file(plans / "README.md", "tracked\n");
    (void)git(main_repo, {"add", "-f", ".planning/README.md"});
    (void)git(main_repo, {"commit", "-q", "-m", "a loose file"});

    struct Case {
      std::string_view mode;
      std::string_view refusal; // Empty: the worktree is removed.
    };
    for (bool const force : {false, true}) {
      for (auto const &[mode, refusal] : std::initializer_list<Case>{
             {"new", ""},
             {"same", ""},
             {"none", ""},
             {"other", "/.planning/plan-other"},
             {"loose",
              "loose/.planning/other.txt: are not plan folders and would be deleted with the "
              "worktree. Move them into a plan folder or out of the worktree."},
             {"dirty", force ? "" : "dirty has modified or untracked files"},
             // Loose files that Git tracks refuse too, whatever Git says about them.
             {"tracked", "tracked/.planning/README.md: is not a plan folder"},
             {"filtered", "filtered/.planning/README.md: is not a plan folder"},
             {"unborn", force ? "unborn/.planning/notes.md: is not a plan folder"
                              : "unborn has modified or untracked files"},
             {"followed", ""},
             {"unmerged", ""},
             {"unlisted", force ? "cannot list the commits that would go with wt/unlisted" : ""},
             {"moving", force ? "wt/moving changed after its commits were listed" : ""},
             {"locked", "locked is locked. When nobody needs it, run git worktree unlock "},
             {"broken", "broken has no valid .git file"},
           }) {
        auto const label = std::string(mode) + (force ? " with --force" : "");
        std::string const slug(mode);
        auto const where = tmp.path / "work" / (force ? "forced" : "plain") / slug;
        std::vector<std::string> add{"worktree", "add", "-q", "-b", "wt/" + slug, where.string()};
        if (mode == "unborn") {
          add.insert(add.begin() + 2, "--orphan");
        } else {
          add.push_back(mode == "tracked" || mode == "filtered" ? "main" : base);
        }
        (void)git(main_repo, add);
        auto remove = [&](std::ostream &out) {
          return shipkit::run_worktree_rm(runner, {slug, force, false, main_repo}, out);
        };
        auto const name = "plan-" + slug;
        auto const saved = plans / name;
        fs::remove_all(saved);
        if (mode != "none") {
          write_file(where / ".planning" / name / "notes.md", "notes");
        }
        std::int64_t lost = 0;
        if (mode == "same" || mode == "other") {
          write_file(saved / "notes.md", mode == "same" ? "notes" : "another plan");
        } else if (mode == "loose") {
          write_file(where / ".planning" / "notes.md", "only copy");
          write_file(where / ".planning" / "other.txt", "only copy");
        } else if (mode == "dirty") {
          write_file(where / "draft.txt", "given up with --force");
        } else if (mode == "filtered") {
          write_file(where / ".planning" / "README.md", "tracked\nonly copy\n");
          (void)git(where, {"add", "-f", ".planning/README.md"});
          expect(git(where, {"status", "--porcelain"}).empty());
        } else if (mode == "unborn") {
          write_file(where / ".planning" / "notes.md", "only copy");
          (void)git(where, {"add", "-f", ".planning/notes.md"});
        } else if (mode == "followed") {
          // Do what the message says, to the letter. The other commit stays without --force.
          commit_file(runner, where, "work.txt");
          write_file(where / ".planning" / "notes.md", "only copy");
          (void)git(where, {"add", "-f", ".planning/notes.md"});
          (void)git(where, {"commit", "-q", "-m", "notes"});
          std::ostringstream out;
          auto const first = remove(out);
          std::string const message = first ? "" : first.error().message;
          expect(message.contains("followed/.planning/notes.md: is not a plan folder and would be "
                                  "deleted with the worktree. Move it into a plan folder or out of "
                                  "the worktree. Commit that if Git tracks it, and run this again")
                 && !message.contains("--force") && out.str().empty())
            << label << message;
          fs::rename(where / ".planning" / "notes.md", where / ".planning" / name / "kept.md");
          (void)git(where, {"commit", "-q", "-a", "-m", "move"});
          lost = 3;
        } else if (mode == "unmerged") {
          for (int i = 0; i < (force ? 12 : 1); ++i) {
            commit_file(runner, where, "work" + std::to_string(i) + ".txt");
            if (force && i == 0) {
              (void)git(where, {"branch", "keeps-the-first"});
            }
          }
          lost = 11;
        } else if (mode == "unlisted") {
          commit_file(runner, where, "work.txt");
          unlisted = true;
        } else if (mode == "moving") {
          moving = where;
          moving_after = saved;
        } else if (mode == "locked") {
          (void)git(main_repo, {"worktree", "lock", where.string()});
        } else if (mode == "broken") {
          fs::remove(where / ".git");
        }
        auto const tip =
          git(main_repo, {"for-each-ref", "--format=%(objectname)", "refs/heads/wt/" + slug});
        auto const before = snapshot(plans);
        auto const kept = snapshot(where / ".planning");

        std::ostringstream out;
        auto const result = remove(out);
        std::string const message = result ? "" : result.error().message;
        auto const target = shipkit::util::normalize_path(saved);
        bool const stays = !force && (lost > 0 || mode == "unlisted" || mode == "moving");
        if (!refusal.empty()) {
          expect(!result && message.contains(refusal) && !message.contains("--force"))
            << label << message;
          expect(mode != "loose" || message.contains("loose/.planning/notes.md, ")) << message;
          expect(fs::exists(where) && out.str().empty()) << label << out.str();
          if (mode == "moving") {
            expect(message.contains("Already saved: " + target.string())) << label << message;
          } else {
            expect(snapshot(plans) == before && snapshot(where / ".planning") == kept) << label;
          }
        } else {
          expect(!fs::exists(where)) << label << message;
          expect(mode == "none" ? snapshot(plans) == before : snapshot(saved).contains("notes.md"))
            << label;
          expect(mode != "followed" || snapshot(saved)["kept.md"] == "file only copy") << label;
          if (stays) {
            // Git keeps a branch that is not merged. The message says where the plan went.
            expect(!result && message.contains("The worktree is removed")
                   && message.contains(target.string()) && !message.contains("--force"))
              << label << message;
            expect(!git(main_repo, {"for-each-ref", "refs/heads/wt/" + slug}).empty()) << label;
          } else {
            expect(result && result->removed_worktree && result->deleted_branch)
              << label << message;
            auto const want = mode == "none" ? std::vector<fs::path>{} : std::vector{target};
            expect(result && result->saved_plans == want) << label;
          }
          if (force) {
            // What goes with the branch is printed and in the report.
            auto const line =
              "deleting wt/" + slug + ", last commit " + tip
              + ". Commits that no other branch or remote has: " + std::to_string(lost) + "\n";
            expect(out.str().contains(line)) << label << out.str();
            expect(out.str().contains("  and 1 more\n") == (mode == "unmerged")) << out.str();
            expect(result && result->last_commit == tip && result->lost_commit_count == lost
                   && std::ssize(result->lost_commits) == std::min<std::int64_t>(lost, 10))
              << label;
            expect(result && (lost == 0 || result->lost_commits.front().starts_with(tip + " ")))
              << label;
          } else {
            expect(out.str().empty()) << label << out.str();
          }
        }
        unlisted = false;
        moving.clear();
        if (mode == "locked") {
          (void)git(main_repo, {"worktree", "unlock", where.string()});
        }
        if (mode == "broken") {
          fs::remove_all(where);
          (void)git(main_repo, {"worktree", "prune"});
        } else if (fs::exists(where)) {
          (void)git(main_repo, {"worktree", "remove", "--force", where.string()});
        }
        if (!git(main_repo, {"for-each-ref", "refs/heads/wt/" + slug}).empty()) {
          (void)git(main_repo, {"branch", "-D", "wt/" + slug});
        }
      }
    }
  };

  "worktree rm keeps edits that git status was told to leave out"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("shipkit-hidden");
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv home("HOME", tmp.path.string());
    ScopedEnv root("SHIPKIT_WORKTREE_ROOT", (tmp.path / "work").string());
    auto const main_repo = tmp.path / "repo";
    std::string failing; // A Git command that fails.
    int failure = 128; // Its exit code.
    fs::path vanishing; // A file that goes before Git compares it.
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.front() == "hc") {
        return {0, "[]", "", false};
      }
      if (spec.argv.front() == "ps") {
        return {0, "1 0 S init\n", "", false};
      }
      if (!failing.empty() && std::ranges::contains(spec.argv, failing)) {
        return {failure, "", "fatal: not today", false};
      }
      if (!vanishing.empty() && std::ranges::contains(spec.argv, std::string("--index-info"))) {
        fs::remove(std::exchange(vanishing, {}));
      }
      return runner.real.run(spec);
    };
    auto git = [&](fs::path const &where, std::vector<std::string> args) {
      return git_cmd(runner, where, std::move(args));
    };
    (void)git(tmp.path, {"init", "-q", "-b", "main", main_repo.string()});
    std::vector<std::string> const names{"a.txt", "-b", " ", "new\nline", "\xC3\xA4", "sub/c.txt"};
    for (auto const &name : names) {
      write_file(main_repo / name, "committed\n");
    }
    fs::create_symlink("a.txt", main_repo / "link");
    write_file(main_repo / ".planning" / "plan-topic" / "notes.md", "committed\n");
    (void)git(main_repo, {"add", "-A"});
    (void)git(main_repo, {"commit", "-q", "-m", "base"});

    struct Case {
      std::string_view mode;
      std::string_view refusal; // Empty: the worktree is removed.
    };
    for (std::string const mark : {"--assume-unchanged", "--skip-worktree"}) {
      for (auto const &[mode, refusal] : std::initializer_list<Case>{
             {"edited", " marked: a.txt. To see them there"},
             {"forced", ""},
             {"unedited", ""},
             {"missing", ""},
             {"touched", ""},
             {"same size", " marked: a.txt. "},
             {"executable", " marked: a.txt. "},
             {"link", " marked: link. "},
             {"space", " marked:  . "},
             {"many", R"( marked:  , -b, a.txt and 3 more. )"},
             {"newline", R"( marked: "new\nline". )"},
             {"vanishing", " marked: a.txt. "},
             {"ignore stat", " marked: a.txt. "},
             {"split index", " marked: a.txt. "},
             {"no list", "git ls-files"},
             {"hook", " marked: a.txt. "},
             {"no index", "topic: fatal: not today"},
             {"no refresh", "topic: fatal: not today"},
             {"no answer", "topic: fatal: not today"},
             // diff-files prints an error for a file and succeeds.
             {"not looked at", "topic: fatal: not today"},
             {"plans", ".planning/plan-topic with "},
           }) {
        auto const label = std::string(mode) + " " + mark;
        auto const where = tmp.path / "work" / "repo" / "topic";
        (void)git(main_repo, {"worktree", "add", "-q", "-b", "wt/topic", where.string()});
        if (mode == "ignore stat") {
          (void)git(main_repo, {"config", "core.ignoreStat", "true"});
        } else if (mode == "split index") {
          (void)git(main_repo, {"config", "core.splitIndex", "true"});
        }
        auto marked = names;
        marked.insert(marked.end(), {"link", ".planning/plan-topic/notes.md"});
        std::vector<std::string> args{"update-index", mark, "--"};
        args.insert(args.end(), marked.begin(), marked.end());
        (void)git(where, args);

        auto const file = where / "a.txt";
        if (mode == "missing") {
          fs::remove(file);
        } else if (mode == "touched") {
          write_file(file, "committed\n");
          fs::last_write_time(file, fs::file_time_type::clock::now() - std::chrono::hours(1));
        } else if (mode == "same size") {
          auto const time = fs::last_write_time(file);
          write_file(file, "COMMITTED\n");
          fs::last_write_time(file, time);
        } else if (mode == "executable") {
          fs::permissions(file, fs::perms::owner_exec, fs::perm_options::add);
        } else if (mode == "link") {
          fs::remove(where / "link");
          fs::create_symlink("sub/c.txt", where / "link");
        } else if (mode == "space") {
          write_file(where / " ", "only copy");
        } else if (mode == "newline") {
          write_file(where / "new\nline", "only copy");
        } else if (mode == "many") {
          for (auto const &name : names) {
            write_file(where / name, "only copy");
          }
        } else if (mode == "plans") {
          write_file(where / ".planning" / "plan-topic" / "notes.md", "only copy");
        } else if (mode != "unedited") {
          write_file(file, "only copy");
        }
        if (mode == "vanishing") {
          vanishing = file;
        }
        expect(git(where, {"status", "--porcelain", "--untracked-files=all"}).empty()) << label;
        fs::path const admin = git(where, {"rev-parse", "--absolute-git-dir"});
        auto const before = snapshot(where);
        auto const git_before = snapshot(admin);

        failing = mode == "no list"                                ? "ls-files"
                  : mode == "no index"                             ? "--index-info"
                  : mode == "no refresh"                           ? "--refresh"
                  : mode == "no answer" || mode == "not looked at" ? "diff-files"
                                                                   : "";
        failure = mode == "not looked at" ? 0 : 128;
        // Git runs this hook whenever it writes an index.
        auto const hook = main_repo / ".git" / "hooks" / "post-index-change";
        if (mode == "hook") {
          write_script(hook, "touch '" + (tmp.path / "hook-ran").string() + "'\n");
        }
        bool const forced = mode == "forced";
        std::ostringstream out;
        auto const result =
          shipkit::run_worktree_rm(runner, {"topic", forced, false, main_repo}, out);
        failing.clear();
        fs::remove(hook);
        expect(!fs::exists(tmp.path / "hook-ran")) << label;
        std::string const message = result ? "" : result.error().message;
        if (refusal.empty()) {
          expect(result && result->removed_worktree && !fs::exists(where)) << label << message;
        } else {
          expect(!result && message.contains(refusal)) << label << message;
          if (mode != "vanishing") {
            expect(snapshot(where) == before) << label;
          }
          expect(snapshot(admin) == git_before) << label;
          (void)git(main_repo, {"worktree", "remove", "--force", where.string()});
          (void)git(main_repo, {"branch", "-D", "wt/topic"});
        }
        if (mode == "ignore stat") {
          (void)git(main_repo, {"config", "--unset", "core.ignoreStat"});
        } else if (mode == "split index") {
          (void)git(main_repo, {"config", "--unset", "core.splitIndex"});
        }
      }
    }

    // The files that a sparse checkout leaves out do not matter, an edit of a marked one does.
    for (bool const edit : {false, true}) {
      auto const where = tmp.path / "work" / "repo" / "sparse";
      (void)git(main_repo, {"worktree", "add", "-q", "-b", "wt/sparse", where.string()});
      (void)git(where, {"sparse-checkout", "set", "--cone", "--sparse-index", ".planning"});
      expect(!fs::exists(where / "sub" / "c.txt"));
      if (edit) {
        (void)git(where, {"update-index", "--assume-unchanged", "a.txt"});
        write_file(where / "a.txt", "only copy");
      }
      std::ostringstream out;
      auto const result =
        shipkit::run_worktree_rm(runner, {"sparse", false, false, main_repo}, out);
      expect(result.has_value() == !edit && fs::exists(where) == edit)
        << (result ? "" : result.error().message);
      expect(!edit || (!result && result.error().message.contains(" marked: a.txt. ")));
    }
  };

  "worktree rm keeps a branch without a worktree and names every commit that goes"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("shipkit-rm-branch");
    auto const base = fs::canonical(tmp.path); // The temp folder of macOS is behind a link.
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv home("HOME", base.string());
    ScopedEnv root("SHIPKIT_WORKTREE_ROOT", (base / "work").string());
    auto const repo = base / "repo";
    std::string failing; // Git fails when one of its arguments is this one.
    std::function<void()> before_delete;
    std::function<void()> before_log;
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.front() == "hc") {
        return {0, "[]", "", false};
      }
      if (spec.argv.front() == "ps") {
        return {0, "1 0 S init\n", "", false};
      }
      if (!failing.empty() && std::ranges::contains(spec.argv, failing)) {
        return {128, "", "fatal: made to fail", false};
      }
      if (failing == "after remove" && std::ranges::contains(spec.argv, std::string("remove"))) {
        (void)runner.real.run(spec);
        return {255, "", "error: failed to delete", false};
      }
      if (before_log && std::ranges::contains(spec.argv, std::string("--max-count=10"))) {
        std::exchange(before_log, {})();
      }
      // A command that writes the branch back has read it before the other process moves it.
      bool const writes_back = std::ranges::contains(spec.argv, std::string("-f"));
      if (before_delete
          && (writes_back || std::ranges::contains(spec.argv, std::string("update-ref")))) {
        auto command = spec;
        if (writes_back) {
          command.argv.back() = git_cmd(runner.real, repo, {"rev-parse", spec.argv.back()});
        }
        std::exchange(before_delete, {})();
        return runner.real.run(command);
      }
      return runner.real.run(spec);
    };
    auto git = [&](fs::path const &where, std::vector<std::string> args) {
      return git_cmd(runner.real, where, std::move(args));
    };
    auto folder = [&](std::string const &slug) { return base / "work" / "repo" / slug; };
    auto add = [&](std::string const &slug, std::optional<fs::path> const &where = {}) {
      auto const dir = where.value_or(folder(slug));
      (void)git(repo, {"worktree", "add", "-q", "-b", "wt/" + slug, dir.string(), "main"});
      commit_file(runner.real, dir, slug + ".txt");
      return dir;
    };
    auto detach = [&](fs::path const &where, std::string const &file) {
      (void)git(where, {"switch", "-q", "--detach"});
      commit_file(runner.real, where, file);
      return git(where, {"rev-parse", "HEAD"});
    };
    auto has_branch = [&](std::string const &slug) {
      return !git(repo, {"for-each-ref", "refs/heads/wt/" + slug}).empty();
    };
    std::ostringstream out;
    auto remove = [&](std::string const &slug, bool force) {
      out.str("");
      return shipkit::run_worktree_rm(runner, {slug, force, false, repo}, out);
    };
    // Refused with all of `parts` in the message, and never a way that gives something up.
    auto refuses = [&](std::string const &slug, bool force, std::vector<std::string> const &parts) {
      auto const res = remove(slug, force);
      std::string const message = res ? "removed" : res.error().message;
      for (auto const &part : parts) {
        expect(message.contains(part)) << slug << force << "lacks" << part << ":" << message;
      }
      expect(!res && !message.contains("--force") && !message.contains("-D") && out.str().empty())
        << slug << force << message << out.str();
    };
    (void)git(base, {"init", "-q", "-b", "main", repo.string()});
    commit_file(runner.real, repo, ".gitignore", ".planning\n");

    // A detached HEAD with a commit of its own.
    auto const detached = add("detached");
    auto const only = detach(detached, "only.txt");
    refuses("detached", false,
            {detached.string() + " has 1 commit(s)", "git branch <new name> " + only});
    expect(fs::exists(detached) && has_branch("detached"));
    (void)git(repo, {"config", "branch.wt/detached.remote", "origin"});
    (void)git(repo, {"tag", "wt/detached", "main"});
    (void)git(repo, {"symbolic-ref", "refs/heads/alias", "refs/heads/wt/detached"});
    (void)git(repo, {"symbolic-ref", "refs/remotes/origin/alias", "refs/heads/wt/detached"});
    {
      // Its commit and the one of the branch go, each of them counts once. The alias holds nothing.
      auto const res = remove("detached", true);
      expect(res && res->deleted_branch && res->lost_commit_count == 2
             && res->lost_commits.size() == 2)
        << (res ? "" : res.error().message);
      expect(out.str().contains(only) && out.str().contains("deleting wt/detached, last commit "))
        << out.str();
      expect(!fs::exists(detached) && !has_branch("detached"));
      expect(!git(repo, {"config", "--list"}).contains("branch.wt/detached"));
      (void)git(repo, {"symbolic-ref", "--delete", "refs/heads/alias"});
      (void)git(repo, {"symbolic-ref", "--delete", "refs/remotes/origin/alias"});
    }
    (void)git(repo, {"config", "color.ui", "always"}); // Git's hints then begin with a colour.
    // Do what the message says. The branch is not merged, so Git keeps it, and the next run says so.
    auto const followed = add("followed");
    (void)git(repo, {"branch", "keep", detach(followed, "only.txt")});
    refuses("followed", false, {"not fully merged", "The worktree is removed"});
    for (bool const force : {false, true}) {
      refuses("followed", force,
              {"no worktree of wt/followed found", "git log refs/heads/wt/followed",
               "When it is merged, delete it with git branch -d wt/followed"});
    }
    expect(!fs::exists(followed) && has_branch("followed"));
    (void)git(repo, {"config", "--unset", "color.ui"});
    // A remote called wt has a branch of the same name, so nothing is lost.
    (void)git(add("held"), {"update-ref", "refs/remotes/wt/held", "wt/held"});
    {
      auto const res = remove("held", true);
      expect(res && res->lost_commit_count == 0) << (res ? out.str() : res.error().message);
    }
    // A detached worktree whose branch is gone. A longer name is another branch.
    auto const bare_head = add("nobranch");
    auto const last = detach(bare_head, "only.txt");
    (void)git(repo, {"branch", "-D", "wt/nobranch"});
    (void)git(repo, {"branch", "wt/nobranch/more", "main"});
    {
      auto const res = remove("nobranch", true);
      expect(res && !res->deleted_branch && res->lost_commit_count == 2 && out.str().contains(last))
        << (res ? out.str() : res.error().message);
    }

    // Without a worktree of its own, a branch stays.
    auto const stray = add("stray", base / "elsewhere");
    (void)detach(stray, "only.txt");
    auto const moved = add("moved");
    write_file(moved / ".planning" / "plan-moved" / "notes.md", "notes");
    fs::rename(moved, base / "new place");
    auto const gone = add("gone");
    auto const gone_head = detach(gone, "only.txt");
    (void)git(repo, {"worktree", "lock", gone.string()});
    fs::rename(gone, base / "trash");
    auto const foreign = add("foreign");
    (void)git(foreign, {"switch", "-q", "-c", "other"});
    auto const twice = add("twice");
    (void)git(repo, {"worktree", "add", "-q", "-f", (base / "second").string(), "wt/twice"});
    auto const broken = add("broken");
    auto const ref_file = repo / ".git" / "refs" / "heads" / "wt" / "broken";
    auto const ref = git(repo, {"rev-parse", "wt/broken"});
    write_file(ref_file, "");
    for (bool const force : {false, true}) {
      refuses("stray", force,
              {"no worktree of wt/stray found", stray.string(), "git log refs/heads/wt/stray"});
      refuses("moved", force,
              {moved.string() + " is missing", "git worktree repair <new path>",
               "run git worktree prune", "git branch -d wt/moved"});
      refuses("gone", force,
              {"git branch <new name> " + gone_head + " to keep its commits, then git"
               + " worktree unlock " + gone.string() + ", then git worktree prune"});
      refuses("foreign", force, {"no worktree of wt/foreign found"});
      refuses("twice", force, {"wt/twice is also checked out in " + base.string()});
      refuses("broken", force, {"git cannot read wt/broken"});
      refuses("nothing", force,
              {"no worktree of wt/nothing found", "There is no branch wt/nothing"});
    }
    write_file(ref_file, ref + "\n");
    for (auto const *slug : {"stray", "moved", "foreign", "twice", "broken"}) {
      expect(has_branch(slug)) << slug;
    }
    expect(fs::exists(stray) && fs::exists(foreign) && fs::exists(twice) && fs::exists(broken));
    (void)git(repo, {"worktree", "repair", (base / "new place").string()});
    {
      auto const res = remove("moved", true);
      expect(res && res->deleted_branch) << (res ? "" : res.error().message);
      expect(fs::exists(repo / ".planning" / "plan-moved" / "notes.md"));
    }

    // The main checkout has the branch.
    (void)git(repo, {"switch", "-q", "-c", "wt/inmain"});
    for (bool const force : {false, true}) {
      refuses("inmain", force, {"wt/inmain is checked out in the main checkout " + repo.string()});
    }
    (void)git(repo, {"switch", "-q", "main"});
    expect(has_branch("inmain"));

    // When Git does not answer, nothing is removed.
    auto const asked = add("asked");
    (void)detach(asked, "only.txt");
    for (std::string const question : {"list", "for-each-ref", "rev-list", "log"}) {
      for (bool const force : {false, true}) {
        failing = question;
        auto const res = remove("asked", force);
        failing.clear();
        expect(!res && out.str().empty() && fs::exists(asked) && has_branch("asked"))
          << question << force << out.str();
      }
    }

    // A reference that appears between the count and the list.
    before_log = [&] { (void)git(asked, {"branch", "meanwhile"}); };
    refuses("asked", false, {"Run this again"});
    expect(fs::exists(asked));
    // Without the list, nothing goes. When Git fails halfway, the list is out.
    (void)git(repo, {"branch", "-D", "meanwhile"});
    {
      std::ostringstream closed;
      closed.setstate(std::ios::badbit);
      auto const res = shipkit::run_worktree_rm(runner, {"asked", true, false, repo}, closed);
      expect(!res && res.error().message.contains("cannot write the list"));
      expect(fs::exists(asked) && has_branch("asked"));
      auto const head = git(asked, {"rev-parse", "HEAD"});
      failing = "after remove";
      expect(!remove("asked", true) && !fs::exists(asked) && has_branch("asked"));
      failing.clear();
      expect(out.str().contains(head)) << out.str();
    }
    // Another worktree bisects the branch, so Git keeps it.
    auto const bisecting = add("bisected", base / "bisecting");
    commit_file(runner.real, bisecting, "more.txt");
    (void)git(bisecting, {"bisect", "start", "wt/bisected", "main"});
    (void)git(repo, {"worktree", "add", "-q", "--detach", folder("bisected").string(), "main"});
    {
      auto const res = remove("bisected", true);
      expect(!res
             && res.error().message.contains("worktrees/bisecting/BISECT_START. The worktree is"))
        << (res ? "removed" : res.error().message);
      expect(has_branch("bisected"));
    }

    // A commit that arrives directly before the deletion stays, and the list is out by then.
    struct Flushed : std::stringbuf {
      std::string seen;
      auto sync() -> int override {
        seen = str();
        return 0;
      }
    } buffer;
    std::ostream flushed(&buffer);
    (void)add("late");
    auto const late = git(repo, {"rev-parse", "keep"});
    std::string seen;
    before_delete = [&] {
      seen = buffer.seen;
      (void)git(repo, {"update-ref", "refs/heads/wt/late", late});
    };
    auto const res = shipkit::run_worktree_rm(runner, {"late", true, false, repo}, flushed);
    expect(!res && res.error().message.contains("The worktree is removed")
           && res.error().message.contains(late))
      << (res ? "removed" : res.error().message);
    expect(seen.contains("deleting wt/late") && seen.contains("late.txt")) << seen;
    expect(git(repo, {"rev-parse", "wt/late"}) == late);
  };

  "worktree rm keeps what only a Git operation in progress knows"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("shipkit-mid-operation");
    auto const base = fs::canonical(tmp.path); // The temp folder of macOS is behind a link.
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv home("HOME", base.string());
    ScopedEnv root("SHIPKIT_WORKTREE_ROOT", (base / "work").string());
    auto const repo = base / "repo";
    std::function<void()> during_scan; // Runs once, while tabs are looked for.
    std::optional<shipkit::ProcessResult> stash_ref; // What Git says, as with reftable.
    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.front() == "hc") {
        return {0, "[]", "", false};
      }
      if (spec.argv.front() == "ps") {
        if (auto const start_it = std::exchange(during_scan, nullptr)) {
          start_it();
        }
        return {0, "1 0 S init\n", "", false};
      }
      if (stash_ref && spec.argv.back() == "MERGE_AUTOSTASH") {
        return *stash_ref;
      }
      return runner.real.run(spec);
    };
    auto git = [&](fs::path const &where, std::vector<std::string> args) {
      return git_cmd(runner.real, where, std::move(args));
    };
    // Stops at a conflict, and the tree is clean after that.
    auto stops = [&](fs::path const &where, std::vector<std::string> args) {
      args.insert(args.begin(),
                  {"-c", "user.name=Fixture", "-c", "user.email=fixture@example.com"});
      expect(!shipkit::GitClient(runner.real, where).git(args)) << args.at(4);
      (void)git(where, {"checkout", "-q", "HEAD", "--", "both.txt"});
      expect(git(where, {"status", "--porcelain"}).empty()) << args.at(4);
    };
    std::ostringstream out;
    auto remove = [&](std::string const &slug, bool force) {
      out.str("");
      return shipkit::run_worktree_rm(runner, {slug, force, false, repo}, out);
    };

    (void)git(base, {"init", "-q", "-b", "main", repo.string()});
    commit_file(runner.real, repo, ".gitignore", ".planning\n");
    commit_file(runner.real, repo, "own.txt");
    auto const start = git(repo, {"rev-parse", "HEAD"});
    commit_file(runner.real, repo, "both.txt", "main\n");
    commit_file(runner.real, repo, "both.txt", "main again\n");

    struct State {
      std::string name;
      std::string file; // What the refusal names.
      std::string held; // What only the operation knows, below the Git folder of the worktree.
    };
    for (State const &state : std::vector<State>{
           {"merge", "MERGE_HEAD", "MERGE_AUTOSTASH"},
           {"rebase", "rebase-merge", "rebase-merge/autostash"},
           {"rebase-apply", "rebase-apply", "rebase-apply/autostash"},
           {"rebase-detached", "rebase-merge", "rebase-merge/orig-head"},
           {"rebase-apply-detached", "rebase-apply", "rebase-apply/orig-head"},
           {"bisect-detached", "BISECT_LOG", "BISECT_START"},
           {"bisect", "BISECT_LOG", ""},
           {"revert", "REVERT_HEAD", ""},
           {"cherry-picks", "CHERRY_PICK_HEAD", ""},
           {"cherry-picks-left", "sequencer", ""},
           {"squash", "MERGE_AUTOSTASH", "MERGE_AUTOSTASH"},
         }) {
      auto const &slug = state.name;
      auto const folder = base / "work" / "repo" / slug;
      (void)git(repo, {"worktree", "add", "-q", "-b", "wt/" + slug, folder.string(), start});
      write_file(folder / ".planning" / ("plan-" + slug) / "notes.md", "a plan");
      if (slug.ends_with("detached")) {
        (void)git(folder, {"switch", "-q", "--detach"});
      }
      if (slug == "merge") {
        (void)merge_with_stash(runner.real, folder, "own.txt", "main");
      } else if (slug == "squash") {
        commit_file(runner.real, folder, "both.txt", "mine\n");
        write_file(folder / "own.txt", "stashed\n");
        stops(folder, {"merge", "--squash", "--autostash", "main"});
      } else if (slug.starts_with("bisect")) {
        if (slug == "bisect") {
          (void)git(folder, {"merge", "-q", "--ff-only", "main"});
        } else {
          (void)git(folder, {"switch", "-q", "--detach", "main"});
          commit_file(runner.real, folder, "only.txt");
        }
        (void)git(folder, {"bisect", "start", "HEAD", start});
      } else if (slug.starts_with("rebase")) {
        commit_file(runner.real, folder, "both.txt", "mine\n");
        if (!slug.ends_with("detached")) {
          write_file(folder / "own.txt", "stashed\n");
        }
        stops(folder, {"rebase", "--autostash",
                       slug.starts_with("rebase-apply") ? "--apply" : "--merge", "main"});
      } else {
        (void)git(folder, {"merge", "-q", "--ff-only", "main"});
        stops(folder, slug == "revert" ? std::vector<std::string>{"revert", "--no-edit", "main~1"}
                                       : std::vector<std::string>{"cherry-pick", "main~1", "main"});
        if (slug == "cherry-picks-left") {
          commit_file(runner.real, folder, "both.txt", "resolved\n");
        }
      }

      // Nothing is saved, closed or removed.
      auto const kept = remove(slug, false);
      expect(!kept && fs::exists(folder) && !fs::exists(repo / ".planning")) << slug;
      std::string const message = kept ? "removed" : kept.error().message;
      expect(message.contains("(" + state.file + ")") && message.contains("git status")
             && !message.contains("--force"))
        << slug << message;

      std::string id;
      if (!state.held.empty()) {
        fs::path const file =
          fs::path(git(folder, {"rev-parse", "--absolute-git-dir"})) / state.held;
        std::getline(std::ifstream(file), id);
        expect(id.size() == 40) << slug << id;
        // An id that cannot be read is not left out.
        if (slug != "bisect-detached") { // There, it could be the name of a branch.
          write_file(file, "garbage\n");
          auto const unread = remove(slug, true);
          expect(!unread && unread.error().message.contains(file.string())) << slug;
          expect(fs::exists(folder) && !fs::exists(repo / ".planning")) << slug;
          write_file(file, id + "\n");
        }
      }
      auto const gone = remove(slug, true);
      expect(gone && !fs::exists(folder)) << slug << (gone ? "" : gone.error().message);
      expect(id.empty() ? !out.str().contains("Git operation")
                        : out.str().contains(state.held + " " + id + "\n"))
        << slug << out.str();
      expect(!out.str().contains("BISECT_START wt/")) << slug << out.str();
      fs::remove_all(repo / ".planning");
    }

    // A merge that starts after the first check.
    auto const late = base / "work" / "repo" / "late";
    (void)git(repo, {"worktree", "add", "-q", "-b", "wt/late", late.string(), start});
    during_scan = [&] { (void)merge_with_stash(runner.real, late, "own.txt", "main"); };
    auto const started = remove("late", false);
    expect(!started && !during_scan && fs::exists(late));
    expect(!started && started.error().message.contains("(MERGE_HEAD)"));
    (void)git(late, {"merge", "--abort"});
    (void)git(late, {"checkout", "-q", "HEAD", "--", "own.txt"});

    // With reftable, only Git knows the stash. When it cannot say, nothing is removed.
    std::string const stash(40, 'a');
    for (int const code : {0, 124, 128}) {
      stash_ref = shipkit::ProcessResult{code, code == 0 ? stash + "\n" : "", "", code == 124};
      auto const kept = remove("late", false);
      expect(!kept && kept.error().message.contains("MERGE_AUTOSTASH")) << code;
      auto const forced = code == 0 ? kept : remove("late", true);
      expect(!forced && fs::exists(late)) << code;
      expect(code == 0 || forced.error().message.contains("cannot read the commit in")) << code;
    }
    stash_ref = shipkit::ProcessResult{0, stash + "\n", "", false};
    expect(remove("late", true) && out.str().contains("MERGE_AUTOSTASH " + stash + "\n"))
      << out.str();
    stash_ref.reset();

    // After the abort, the stashed change is back and keeps the worktree.
    auto const back = base / "work" / "repo" / "back";
    (void)git(repo, {"worktree", "add", "-q", "-b", "wt/back", back.string(), start});
    (void)merge_with_stash(runner.real, back, "own.txt", "main");
    (void)git(back, {"merge", "--abort"});
    auto const dirty = remove("back", false);
    expect(!dirty && dirty.error().message.contains("has modified or untracked files"));
    expect(snapshot(back)["own.txt"].contains("stashed"));
  };

  "worktree new takes a plan name that is free where the plan is saved later"_test = [] {
    namespace fs = std::filesystem;
    TempDir tmp("shipkit-plan-name");
    auto const base = fs::canonical(tmp.path); // The temp folder of macOS is behind a link.
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv home("HOME", base.string());
    ScopedEnv root("SHIPKIT_WORKTREE_ROOT", (base / "work").string());
    // Like the planning tool: it counts up, but only past the folders of the worktree.
    auto const release = base / ".local" / "share" / "agy-pwf" / "current";
    auto const scripts = release / "p" / "scripts";
    write_file(release / ".agy-pwf-release.json", R"({"skill_pkg_rel":"p"})");
    write_file(scripts / "init-session.sh", R"(set -e
if [ -L .planning ]; then seen=$(ls .planning/); echo "refused, sees: $seen" >&2; exit 1; fi
id="day-$1"
n=2
while [ -d ".planning/$id" ]; do id="day-$1-$n"; n=$((n + 1)); done
mkdir ".planning/$id"
echo "plan" > ".planning/$id/task_plan.md"
echo "$id" > .planning/.active_plan
if [ "$1" = intruder ]; then touch .planning/day-main/file; echo "tool failed" >&2; exit 1; fi
)");
    write_file(scripts / "resolve-plan-dir.sh", "echo \"$PWD/.planning/$PLAN_ID\"\n");
    write_file(scripts / "attest-plan.sh", "exit 0\n");
    write_file(scripts / "plan-doctor.sh", "echo 'PASS  injection: emits plan context'\n");

    MockRunner runner;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      if (spec.argv.front() == "hc") {
        return {0, "[]", "", false};
      }
      if (spec.argv.front() == "ps") {
        return {0, "1 0 S init\n", "", false};
      }
      return runner.real.run(spec);
    };
    auto const repo = base / "repo";
    auto const saved = repo / ".planning";
    auto const common = repo / ".git" / ".planning";
    (void)git_cmd(runner, base, {"init", "-q", "-b", "main", repo.string()});
    commit_file(runner, repo, ".gitignore", ".planning\nmise.local.toml\nhook.txt\n");
    commit_file(runner, repo, ".shipkit.toml",
                "[hooks]\nworktree_post = \"echo $SHIPKIT_PLAN_ID > hook.txt\"\n");
    auto create = [&](std::string const &slug) {
      std::ostringstream out;
      std::ostringstream err_out;
      return shipkit::run_worktree_new(runner, {slug, "HEAD", std::nullopt, repo}, out, err_out);
    };
    auto read = [](fs::path const &file) {
      std::ifstream in(file, std::ios::binary);
      return std::string(std::istreambuf_iterator<char>(in), {});
    };
    auto expect_plan = [&](std::string const &slug, std::string const &id, int entries = 2) {
      auto const res = create(slug);
      expect(res.has_value()) << slug << (res ? "" : res.error().message);
      if (!res) {
        return;
      }
      auto const where = base / "work" / "repo" / slug;
      auto const planning = where / ".planning";
      expect(res->plan_id == id) << slug << res->plan_id;
      expect(res->worktree_dir == where && res->branch == "wt/" + slug) << slug;
      expect(read(planning / ".active_plan") == id + "\n") << slug;
      expect(read(where / "hook.txt") == id + "\n") << slug;
      expect(read(where / "mise.local.toml").contains("\"" + id + "\"")) << slug;
      expect(read(planning / id / "worktree-evidence.json").contains("\"" + id + "\"")) << slug;
      // Only the plan and the pointer, no folder that stood for a saved name.
      expect(std::distance(fs::directory_iterator(planning), {}) == entries) << slug;
    };

    expect_plan("free", "day-free");
    write_file(saved / "day-main" / "notes.md", "saved");
    expect_plan("main", "day-main-2");
    write_file(common / "day-common" / "notes.md", "saved");
    expect_plan("common", "day-common-2");
    write_file(saved / "day-both" / "notes.md", "saved");
    write_file(common / "day-both-2" / "notes.md", "saved");
    expect_plan("both", "day-both-3");
    write_file(saved / "day-file", "a file");
    expect_plan("file", "day-file-2");
    fs::create_symlink("nowhere", saved / "day-link");
    expect_plan("link", "day-link-2");

    // A folder that stands for a saved name goes also after a failure, unless something is in it.
    auto const failed = create("intruder");
    expect(!failed && failed.error().message.contains("tool failed; cannot remove ")
           && failed.error().message.contains("intruder/.planning/day-main: "))
      << (failed ? "created" : failed.error().message);
    expect(!fs::exists(base / "work" / "repo" / "intruder"));

    // A link that Git tracks leads .planning elsewhere: nothing is created there.
    auto const elsewhere = base / "elsewhere";
    fs::create_directory(elsewhere);
    (void)git_cmd(runner, repo,
                  {"worktree", "add", "-q", "-b", "wt/linked", (base / "l").string()});
    fs::create_directory_symlink(elsewhere, base / "l" / ".planning");
    (void)git_cmd(runner, base / "l", {"add", "-f", ".planning"});
    (void)git_cmd(runner, base / "l", {"commit", "-q", "-m", "a link"});
    (void)git_cmd(runner, repo, {"worktree", "remove", (base / "l").string()});
    auto const linked = create("linked");
    expect(!linked && linked.error().message.ends_with("refused, sees:"))
      << (linked ? "created" : linked.error().message);
    expect(fs::is_empty(elsewhere));

    // The same slug again on one day: both plans are saved.
    for (auto const *id : {"day-again", "day-again-2", "day-again-3"}) {
      expect_plan("again", id);
      std::ostringstream out;
      auto const gone = shipkit::run_worktree_rm(runner, {"again", false, false, repo}, out);
      expect(gone.has_value()) << id << (gone ? "" : gone.error().message);
      expect(read(saved / id / "worktree-evidence.json").contains(id)) << id;
    }

    // Whether a name is free cannot be seen here, so nothing is created.
    for (auto const &place : {saved, common}) {
      auto const aside = base / "aside";
      fs::rename(place, aside);
      for (std::string_view const kind : {"file", "broken link", "loop"}) {
        if (kind == "file") {
          write_file(place, "not a folder");
        } else {
          fs::create_symlink(kind == "loop" ? place.filename() : fs::path("nowhere"), place);
        }
        auto const res = create("blocked");
        expect(!res && res.error().message.starts_with(place.string() + ": "))
          << kind << (res ? "created" : res.error().message);
        expect(!fs::exists(base / "work" / "repo" / "blocked")) << kind;
        expect(git_cmd(runner, repo, {"branch", "--list", "wt/blocked"}).empty()) << kind;
        fs::remove(place);
      }
      fs::rename(aside, place);
    }

    // What the new worktree has from Git stays, also with a saved name.
    write_file(saved / "day-tracked" / "notes.md", "tracked");
    (void)git_cmd(runner, repo, {"add", "-f", ".planning/day-tracked/notes.md"});
    (void)git_cmd(runner, repo, {"commit", "-q", "-m", "a tracked plan"});
    expect_plan("tracked", "day-tracked-2", 3);
    auto const tracked = base / "work" / "repo" / "tracked";
    expect(git_cmd(runner, tracked, {"status", "--porcelain"}).empty());
  };

  "worktree new creates nothing when the worktrees cannot be listed"_test = [] {
    ScopedEnv git_no_sys("GIT_CONFIG_NOSYSTEM", "1");
    ScopedEnv git_no_glob("GIT_CONFIG_GLOBAL", "/dev/null");
    ScopedEnv no_root("SHIPKIT_WORKTREE_ROOT", std::nullopt);
    TempDir tmp("shipkit-nolist");
    ScopedEnv home("HOME", tmp.path.string());
    auto const release = tmp.path / ".local" / "share" / "agy-pwf" / "current";
    write_file(release / ".agy-pwf-release.json", R"({"skill_pkg_rel":"p"})");
    for (auto const *name : {"init-session", "resolve-plan-dir", "attest-plan", "plan-doctor"}) {
      write_file(release / "p" / "scripts" / (std::string(name) + ".sh"), "exit 0\n");
    }
    shipkit::SystemProcessRunner real_runner;
    auto const repo = tmp.path / "repo";
    (void)git_cmd(real_runner, tmp.path, {"init", "-q", "-b", "main", repo.string()});
    commit_file(real_runner, repo, "README");

    MockRunner runner;
    bool listed = false;
    runner.handler = [&](shipkit::ProcessSpec const &spec) -> shipkit::ProcessResult {
      auto const joined = shipkit::util::join(spec.argv, " ");
      if (joined.find("worktree list") != std::string::npos && listed) {
        return {128, "", "fatal: cannot list", false};
      }
      listed = listed || joined.find("worktree list") != std::string::npos;
      return real_runner.run(spec);
    };
    shipkit::WorktreeNewOptions opts{"feat", "HEAD", std::nullopt, repo};
    std::ostringstream out;
    std::ostringstream err_out;
    auto const res = shipkit::run_worktree_new(runner, opts, out, err_out);
    expect(!res.has_value() && res.error().message.find("cannot list") != std::string::npos)
      << (res.has_value() ? "created" : res.error().message);
    expect(!std::filesystem::exists(tmp.path / "repo-feat"));
  };

  "worktree root may not put worktrees inside the repository or another checkout"_test = [] {
    namespace fs = std::filesystem;
    fs::path const main_root = "/srv/src/repo";
    auto resolve = [&](std::string const &root) {
      return shipkit::resolve_worktree_root({.env = root, .home = "/srv/tester-home"}, main_root);
    };
    // The repository's parent would give <main_root>/<slug>, a nested worktree.
    auto parent = resolve("/srv/src");
    expect(!parent.has_value());
    expect(!parent.has_value()
           && parent.error().message.find("/srv/src/repo") != std::string::npos);
    expect(!resolve("/srv/src/").has_value());
    // A directory beside the repository, or elsewhere, is fine.
    expect(resolve("/srv/src-worktrees").has_value());
    expect(resolve("/srv/other").has_value());
    expect(resolve("/srv").has_value());

    // At the final path: inside the main checkout or another registered worktree is refused.
    std::vector<fs::path> const registered{main_root, "/wt/repo/a"};
    expect(shipkit::worktree_nesting_conflict("/srv/src/repo/slug", registered).has_value());
    expect(shipkit::worktree_nesting_conflict("/wt/repo/a/b", registered).has_value());
    expect(!shipkit::worktree_nesting_conflict("/wt/repo/a", registered).has_value());
    expect(!shipkit::worktree_nesting_conflict("/wt/repo/b", registered).has_value());
    expect(!shipkit::worktree_nesting_conflict("/srv/src/repo-b", registered).has_value());
  };

  "worktree root: blank env is unset, and WorktreeNewOptions keeps cwd in the fourth slot"_test =
    [] {
      namespace fs = std::filesystem;
      fs::path const main_root = "/srv/src/repo";
      auto blank = shipkit::resolve_worktree_root({.env = "   \t", .config = "/cfg/wt"}, main_root);
      expect(blank.has_value() && blank->root == fs::path("/cfg/wt"));
      expect(blank.has_value() && blank->warnings.size() == 1u);
      auto only = shipkit::resolve_worktree_root({.env = " "}, main_root);
      expect(only.has_value() && !only->root.has_value() && only->warnings.size() == 1u);

      // Positional initialization written before `root` existed still means slug, base, issue, cwd.
      shipkit::WorktreeNewOptions const opts{"slug", "HEAD", std::nullopt, fs::path("/x")};
      expect(opts.cwd == fs::path("/x") && !opts.root.has_value());
    };
};

auto main() -> int {}
