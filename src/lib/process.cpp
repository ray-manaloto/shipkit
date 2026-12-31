#include "shipkit/process.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iostream>
#include <iterator>
#include <limits>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "shipkit/util.hpp"

extern char **environ;

namespace shipkit {
namespace {

// Live child process groups, so a forwarded signal can reach them. Lock-free and
// fixed-size because it is read from a signal handler.
constexpr std::size_t kMaxTrackedChildren = 64;
std::atomic<pid_t> g_children[kMaxTrackedChildren];

auto register_child(pid_t pid) noexcept -> void {
  for (auto &slot : g_children) {
    pid_t expected = 0;
    if (slot.compare_exchange_strong(expected, pid)) {
      return;
    }
  }
}

auto unregister_child(pid_t pid) noexcept -> void {
  for (auto &slot : g_children) {
    pid_t expected = pid;
    if (slot.compare_exchange_strong(expected, 0)) {
      return;
    }
  }
}

auto kill_tracked_groups(int sig) noexcept -> void {
  for (auto &slot : g_children) {
    pid_t pid = slot.load();
    if (pid > 0) {
      (void)::kill(-pid, sig);
    }
  }
}

struct ResultLine {
  std::string text;
  int exit_code;
};
// Read from a signal handler. The line it points to is never changed or freed.
std::atomic<ResultLine const *> g_result_line{nullptr};
static_assert(std::atomic<ResultLine const *>::is_always_lock_free);

auto write_result_line(int fallback) noexcept -> int {
  auto const *line = g_result_line.load();
  if (line == nullptr) {
    return fallback;
  }
  for (std::string_view rest = line->text; !rest.empty();) {
    auto const written = ::write(STDOUT_FILENO, rest.data(), rest.size());
    if (written > 0) {
      rest.remove_prefix(static_cast<std::size_t>(written));
    } else if (written == 0 || errno != EINTR) {
      break;
    }
  }
  return line->exit_code;
}

void forward_signal_handler(int sig) {
  kill_tracked_groups(SIGTERM);
  struct timespec grace{0, 200'000'000};
  (void)::nanosleep(&grace, nullptr);
  kill_tracked_groups(SIGKILL);
  ::_exit(write_result_line(128 + sig));
}

auto block_forwarded_signals(sigset_t &old_mask) -> void {
  sigset_t block;
  sigemptyset(&block);
  sigaddset(&block, SIGINT);
  sigaddset(&block, SIGTERM);
  sigaddset(&block, SIGHUP);
  (void)::sigprocmask(SIG_BLOCK, &block, &old_mask);
}

auto ensure_sigpipe_ignored() -> void {
  static std::once_flag flag;
  std::call_once(flag, [] { (void)::signal(SIGPIPE, SIG_IGN); });
}

auto absolutize_exe(std::filesystem::path const &p, std::optional<std::filesystem::path> const &cwd)
  -> std::filesystem::path {
  std::error_code ec;
  if (p.is_absolute()) {
    return p;
  }
  if (cwd.has_value()) {
    auto abs = std::filesystem::absolute(*cwd / p, ec);
    return ec ? (*cwd / p).lexically_normal() : abs.lexically_normal();
  }
  auto abs = std::filesystem::absolute(p, ec);
  return ec ? p.lexically_normal() : abs.lexically_normal();
}

auto set_nonblock(int fd) -> void {
  int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

auto set_cloexec(int fd) -> void {
  int flags = ::fcntl(fd, F_GETFD, 0);
  if (flags >= 0) {
    (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
  }
}

auto close_if_open(int &fd) -> void {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}

auto is_executable_file(std::filesystem::path const &p) -> bool {
  struct stat st{};
  if (::stat(p.c_str(), &st) != 0) {
    return false;
  }
  if (!S_ISREG(st.st_mode)) {
    return false;
  }
  return ::access(p.c_str(), X_OK) == 0;
}

auto debug_logging_enabled() -> bool {
  auto level = util::getenv_opt("SHIPKIT_LOG");
  return level.has_value() && *level == "debug";
}

auto build_env(bool landing, std::vector<std::string> const &unset_env,
               std::vector<std::pair<std::string, std::string>> const &set_env)
  -> std::vector<std::string> {
  std::unordered_map<std::string, std::string> env_map;
  if (landing) {
    // A landing spans independent terminals. Each GitHub call obtains its own
    // scoped credentials. Local hooks and Herdr get only their runtime context.
    for (auto key : landing_env_names()) {
      if (auto value = util::getenv_opt(std::string(key).c_str())) {
        env_map.emplace(key, *value);
      }
    }
  } else if (environ != nullptr) {
    for (char **it = environ; *it != nullptr; ++it) {
      std::string_view entry{*it};
      auto eq = entry.find('=');
      if (eq != std::string_view::npos) {
        env_map.emplace(std::string(entry.substr(0, eq)), std::string(entry.substr(eq + 1)));
      }
    }
  }
  for (auto const &key : unset_env) {
    env_map.erase(key);
  }
  for (auto const &[key, val] : set_env) {
    env_map[key] = val;
  }
  std::vector<std::string> out;
  out.reserve(env_map.size());
  for (auto const &[key, val] : env_map) {
    out.push_back(key + "=" + val);
  }
  return out;
}

// `env NAME=value` arguments (the Herdr handoff) keep their name and hide their value.
auto hide_assigned_value(std::string const &arg) -> std::string {
  auto const name = std::string_view(arg).substr(0, arg.find('='));
  bool const assigns = name.size() < arg.size() && !name.empty()
                       && std::isdigit(static_cast<unsigned char>(name.front())) == 0
                       && std::ranges::all_of(
                         name, [](unsigned char ch) { return std::isalnum(ch) != 0 || ch == '_'; });
  return assigns ? std::string(name) + "=<hidden>" : arg;
}

auto scan_handoff(ProcessRunner &runner, std::string input) -> bool {
  // Some proxy passwords do not resemble tokens. Reject URL userinfo independently.
  for (auto pos = input.find("://"); pos != std::string::npos; pos = input.find("://", pos + 3)) {
    auto start = pos + 3;
    auto end = input.find_first_of("/?# \r\n\t", start);
    if (input.substr(start, end - start).contains('@')) {
      return false;
    }
  }

  // Betterleaks 2 renamed the option that prevents inline scan exemptions.
  // Select it before scanning so a finding can never trigger a fallback.
  ProcessSpec check;
  check.timeout = std::chrono::seconds{10};
  check.argv = {"betterleaks", "version"};
  auto const version = runner.run(check);
  if (version.exit_code != 0) {
    return false;
  }
  auto const text = util::trim(version.stdout_str);
  check.argv = {"betterleaks", "stdin", "--no-banner", "--redact"};
  if (text.starts_with("2.")) {
    check.argv.emplace_back("--no-allow-signatures");
  } else if (text.starts_with("1.")) {
    check.argv.emplace_back("--ignore-gitleaks-allow");
  } else {
    return false;
  }
  check.stdin_data = std::move(input);
  return runner.run(check).exit_code == 0;
}

} // namespace

auto mise_location_env_names() -> std::vector<std::string_view> const & {
  static std::vector<std::string_view> const kNames{"MISE_DATA_DIR", "MISE_CONFIG_DIR",
                                                    "MISE_CACHE_DIR", "MISE_STATE_DIR"};
  return kNames;
}

auto landing_env_names() -> std::vector<std::string_view> const & {
  static std::vector<std::string_view> const kNames = [] {
    std::vector<std::string_view> names{"MISE_ENV",
                                        "container",
                                        "HOME",
                                        "USER",
                                        "LOGNAME",
                                        "PATH",
                                        "TMPDIR",
                                        "LANG",
                                        "LC_ALL",
                                        "XDG_RUNTIME_DIR",
                                        "XDG_CONFIG_HOME",
                                        "XDG_STATE_HOME",
                                        "XDG_DATA_HOME",
                                        "HC_SESSION",
                                        "HC_SOCKET",
                                        "HC_TERMINAL_ID",
                                        "HERDR_TERMINAL",
                                        "SHIPKIT_LAND_PARENT",
                                        "SHIPKIT_LAND_WORKTREE",
                                        "SHIPKIT_LOG",
                                        "PLAN_ID",
                                        "GH_HOST",
                                        "GIT_CONFIG_GLOBAL",
                                        "GIT_CONFIG_NOSYSTEM",
                                        "GIT_SSH",
                                        "SSH_AUTH_SOCK",
                                        "SSL_CERT_FILE",
                                        "NODE_EXTRA_CA_CERTS"};
    auto const &mise = mise_location_env_names();
    names.insert(names.begin() + 1, mise.begin(), mise.end());
    return names;
  }();
  return kNames;
}

auto landing_debug_lines(std::vector<std::string> const &argv, std::vector<std::string> const &env)
  -> std::vector<std::string> {
  std::vector<std::string> names;
  names.reserve(env.size());
  for (auto const &entry : env) {
    names.push_back(entry.substr(0, entry.find('=')));
  }
  std::ranges::sort(names);
  std::vector<std::string> shown;
  shown.reserve(argv.size());
  std::ranges::transform(argv, std::back_inserter(shown), hide_assigned_value);
  if (shown.size() > 2 && shown[0] == "sh" && shown[1] == "-c") {
    // A hook command is free text. No pattern finds every secret in it.
    shown.resize(2);
    shown.emplace_back("<hidden>");
  }
  return {"shipkit: debug: landing argv: " + util::redact_secrets(util::join(shown, " ")),
          "shipkit: debug: landing env names: " + util::join(names, " ")};
}

auto SystemProcessRunner::find_in_path(std::string_view exe) const
  -> std::optional<std::filesystem::path> {
  if (exe.empty()) {
    return std::nullopt;
  }
  if (exe.find('/') != std::string_view::npos) {
    std::filesystem::path p{exe};
    if (is_executable_file(p)) {
      return p;
    }
    return std::nullopt;
  }
  char const *path_env = std::getenv("PATH");
  if (path_env == nullptr) {
    return std::nullopt;
  }
  std::string_view paths{path_env};
  std::size_t start = 0;
  while (start <= paths.size()) {
    auto sep = paths.find(':', start);
    auto dir =
      (sep == std::string_view::npos) ? paths.substr(start) : paths.substr(start, sep - start);
    std::filesystem::path cand =
      (dir.empty() ? std::filesystem::path(".") : std::filesystem::path(dir)) / exe;
    if (is_executable_file(cand)) {
      return cand;
    }
    if (sep == std::string_view::npos) {
      break;
    }
    start = sep + 1;
  }
  return std::nullopt;
}

auto SystemProcessRunner::run(ProcessSpec const &spec) -> ProcessResult {
  ProcessResult res;
  if (spec.argv.empty()) {
    res.stderr_str = "empty argv";
    return res;
  }

  ensure_sigpipe_ignored();

  std::optional<std::filesystem::path> resolved_exe;
  if (spec.argv[0].find('/') != std::string::npos) {
    std::filesystem::path raw_exe{spec.argv[0]};
    auto cand = absolutize_exe(raw_exe, spec.cwd);
    if (is_executable_file(cand)) {
      resolved_exe = std::move(cand);
    }
  } else {
    resolved_exe = find_in_path(spec.argv[0]);
    if (resolved_exe.has_value() && resolved_exe->is_relative()) {
      resolved_exe = absolutize_exe(*resolved_exe, std::nullopt);
    }
  }
  if (!resolved_exe.has_value()) {
    res.exit_code = 127;
    res.stderr_str = "command not found: " + spec.argv[0];
    return res;
  }

  auto env_storage = build_env(landing_, spec.unset_env, spec.set_env);
  if (landing_ && debug_logging_enabled()) {
    for (auto const &line : landing_debug_lines(spec.argv, env_storage)) {
      std::cerr << line << '\n';
    }
  }
  if (landing_ && spec.argv.size() > 1 && spec.argv[0] == "hc" && spec.argv[1] == "run") {
    if (!scan_handoff(*this, util::join(spec.argv, "\n") + "\n" + util::join(env_storage, "\n"))) {
      res.stderr_str = "refused unverified Herdr handoff arguments or environment";
      return res;
    }
  }
  int in_pipe[2]{-1, -1};
  int out_pipe[2]{-1, -1};
  int err_pipe[2]{-1, -1};

  if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0
      || (!spec.merge_stderr_to_stdout && ::pipe(err_pipe) != 0)) {
    close_if_open(in_pipe[0]);
    close_if_open(in_pipe[1]);
    close_if_open(out_pipe[0]);
    close_if_open(out_pipe[1]);
    close_if_open(err_pipe[0]);
    close_if_open(err_pipe[1]);
    res.stderr_str = std::string("pipe failed: ") + std::strerror(errno);
    return res;
  }

  for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1]}) {
    if (fd >= 0) {
      set_cloexec(fd);
    }
  }

  std::vector<char *> envp;
  envp.reserve(env_storage.size() + 1);
  for (auto &s : env_storage) {
    envp.push_back(s.data());
  }
  envp.push_back(nullptr);

  std::vector<std::string> argv_storage = spec.argv;
  std::vector<char *> argvp;
  argvp.reserve(argv_storage.size() + 1);
  for (auto &s : argv_storage) {
    argvp.push_back(s.data());
  }
  argvp.push_back(nullptr);

  std::string exe_path = resolved_exe->string();
  std::string cwd_path = spec.cwd.has_value() ? spec.cwd->string() : std::string{};

  sigset_t old_mask;
  block_forwarded_signals(old_mask);
  pid_t pid = ::fork();
  if (pid < 0) {
    (void)::sigprocmask(SIG_SETMASK, &old_mask, nullptr);
    close_if_open(in_pipe[0]);
    close_if_open(in_pipe[1]);
    close_if_open(out_pipe[0]);
    close_if_open(out_pipe[1]);
    close_if_open(err_pipe[0]);
    close_if_open(err_pipe[1]);
    res.stderr_str = std::string("fork failed: ") + std::strerror(errno);
    return res;
  }

  if (pid == 0) {
    // Inherited handlers must not run in the child: reset to default before unblocking.
    for (int sig : {SIGINT, SIGTERM, SIGHUP}) {
      (void)::signal(sig, SIG_DFL);
    }
    (void)::sigprocmask(SIG_SETMASK, &old_mask, nullptr);
    (void)::setpgid(0, 0);
    if (!cwd_path.empty()) {
      if (::chdir(cwd_path.c_str()) != 0) {
        ::_exit(126);
      }
    }
    auto ensure_above_stderr = [](int &fd) -> bool {
      if (fd < 0 || fd > STDERR_FILENO) {
        return true;
      }
      int nfd = ::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
      if (nfd < 0) {
        return false;
      }
      ::close(fd);
      fd = nfd;
      return true;
    };
    if (!ensure_above_stderr(in_pipe[0]) || !ensure_above_stderr(out_pipe[1])
        || (!spec.merge_stderr_to_stdout && !ensure_above_stderr(err_pipe[1]))) {
      ::_exit(126);
    }
    if (::dup2(in_pipe[0], STDIN_FILENO) < 0 || ::dup2(out_pipe[1], STDOUT_FILENO) < 0) {
      ::_exit(126);
    }
    int err_target = spec.merge_stderr_to_stdout ? out_pipe[1] : err_pipe[1];
    if (::dup2(err_target, STDERR_FILENO) < 0) {
      ::_exit(126);
    }
    for (int *fdp :
         {&in_pipe[0], &in_pipe[1], &out_pipe[0], &out_pipe[1], &err_pipe[0], &err_pipe[1]}) {
      if (*fdp > STDERR_FILENO) {
        close_if_open(*fdp);
      }
    }
    ::execve(exe_path.c_str(), argvp.data(), envp.data());
    ::_exit(127);
  }

  (void)::setpgid(pid, pid);
  register_child(pid);
  (void)::sigprocmask(SIG_SETMASK, &old_mask, nullptr);
  close_if_open(in_pipe[0]);
  close_if_open(out_pipe[1]);
  close_if_open(err_pipe[1]);

  if (spec.stdin_data.empty()) {
    close_if_open(in_pipe[1]);
  } else {
    set_nonblock(in_pipe[1]);
#ifdef F_SETNOSIGPIPE
    (void)::fcntl(in_pipe[1], F_SETNOSIGPIPE, 1);
#endif
  }
  set_nonblock(out_pipe[0]);
  if (err_pipe[0] >= 0) {
    set_nonblock(err_pipe[0]);
  }

  std::size_t stdin_offset = 0;
  auto const start_tp = std::chrono::steady_clock::now();
  bool reaped = false;
  bool echild = false;
  int wait_status = 0;

  auto reap_nohang = [&]() {
    if (reaped) {
      return;
    }
    while (true) {
      pid_t w = ::waitpid(pid, &wait_status, WNOHANG);
      if (w == pid) {
        reaped = true;
        unregister_child(pid);
        return;
      }
      if (w == 0) {
        return;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == ECHILD) {
        reaped = true;
        echild = true;
      }
      return;
    }
  };

  std::string err_line_buf;
  bool cancel_requested = false;
  auto emit_line = [&](std::string_view line) {
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (!cancel_requested && spec.on_stderr_line && !spec.on_stderr_line(line)) {
      cancel_requested = true;
    }
  };

  auto drain_fd = [&](int &fd, std::string &dst, bool is_err) {
    if (fd < 0) {
      return;
    }
    char buf[8192];
    while (true) {
      ssize_t n = ::read(fd, buf, sizeof(buf));
      if (n > 0) {
        auto count = static_cast<std::size_t>(n);
        dst.append(buf, count);
        if (is_err && spec.on_stderr_line) {
          err_line_buf.append(buf, count);
          std::size_t nl = 0;
          while ((nl = err_line_buf.find('\n')) != std::string::npos) {
            std::string line = err_line_buf.substr(0, nl);
            err_line_buf.erase(0, nl + 1);
            emit_line(line);
          }
        }
        if (spec.stream_output) {
          if (is_err) {
            std::cerr.write(buf, static_cast<std::streamsize>(count));
          } else {
            std::cout.write(buf, static_cast<std::streamsize>(count));
          }
        }
      } else if (n == 0) {
        if (is_err && !err_line_buf.empty()) {
          std::string tail = std::move(err_line_buf);
          err_line_buf.clear();
          emit_line(tail);
        }
        close_if_open(fd);
        break;
      } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      } else if (errno == EINTR) {
        continue;
      } else {
        close_if_open(fd);
        break;
      }
    }
  };

  // SIGTERM the child's process group, wait up to 200ms, then SIGKILL, and collect output.
  auto terminate_child = [&]() {
    (void)::kill(-pid, SIGTERM);
    auto term_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    while (!reaped && std::chrono::steady_clock::now() < term_deadline) {
      drain_fd(out_pipe[0], res.stdout_str, false);
      drain_fd(err_pipe[0], res.stderr_str, true);
      reap_nohang();
      if (reaped) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // A worker in the group may ignore SIGTERM after the leader exited: always
    // finish the group off (ESRCH when it is already empty).
    (void)::kill(-pid, SIGKILL);
    if (!reaped) {
      while (true) {
        pid_t w = ::waitpid(pid, &wait_status, 0);
        if (w == pid) {
          reaped = true;
          break;
        }
        if (w < 0 && errno == EINTR) {
          continue;
        }
        if (w < 0 && errno == ECHILD) {
          reaped = true;
          echild = true;
          break;
        }
        break;
      }
    }
    drain_fd(out_pipe[0], res.stdout_str, false);
    drain_fd(err_pipe[0], res.stderr_str, true);
    close_if_open(in_pipe[1]);
    close_if_open(out_pipe[0]);
    close_if_open(err_pipe[0]);
  };

  while (in_pipe[1] >= 0 || out_pipe[0] >= 0 || err_pipe[0] >= 0 || !reaped) {
    reap_nohang();

    if (cancel_requested) {
      terminate_child();
      break;
    }

    if (spec.timeout.has_value() && !res.timed_out && !reaped) {
      auto elapsed = std::chrono::steady_clock::now() - start_tp;
      if (elapsed >= *spec.timeout) {
        res.timed_out = true;
        terminate_child();
        break;
      }
    }

    if (in_pipe[1] < 0 && out_pipe[0] < 0 && err_pipe[0] < 0) {
      if (!reaped) {
        reap_nohang();
        if (reaped) {
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }
      break;
    }

    struct pollfd pfds[3]{};
    nfds_t nfds = 0;
    int idx_in = -1;
    int idx_out = -1;
    int idx_err = -1;
    if (in_pipe[1] >= 0) {
      idx_in = static_cast<int>(nfds);
      pfds[nfds++] = pollfd{in_pipe[1], POLLOUT, 0};
    }
    if (out_pipe[0] >= 0) {
      idx_out = static_cast<int>(nfds);
      pfds[nfds++] = pollfd{out_pipe[0], POLLIN, 0};
    }
    if (err_pipe[0] >= 0) {
      idx_err = static_cast<int>(nfds);
      pfds[nfds++] = pollfd{err_pipe[0], POLLIN, 0};
    }

    int poll_ms = 50;
    if (spec.timeout.has_value() && !reaped) {
      auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                   *spec.timeout - (std::chrono::steady_clock::now() - start_tp))
                   .count();
      if (rem <= 0) {
        poll_ms = 0;
      } else if (rem < poll_ms) {
        poll_ms = static_cast<int>(rem);
      }
    }

    int prc = ::poll(pfds, nfds, poll_ms);
    if (prc < 0) {
      if (errno == EINTR) {
        continue;
      }
      close_if_open(in_pipe[1]);
      close_if_open(out_pipe[0]);
      close_if_open(err_pipe[0]);
      break;
    }

    if (idx_in >= 0 && (pfds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP | POLLNVAL)) != 0) {
      if ((pfds[idx_in].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        close_if_open(in_pipe[1]);
      } else {
        while (stdin_offset < spec.stdin_data.size()) {
          ssize_t n = ::write(in_pipe[1], spec.stdin_data.data() + stdin_offset,
                              spec.stdin_data.size() - stdin_offset);
          if (n > 0) {
            stdin_offset += static_cast<std::size_t>(n);
          } else if (n < 0 && errno == EINTR) {
            continue;
          } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
          } else {
            close_if_open(in_pipe[1]);
            break;
          }
        }
        if (stdin_offset >= spec.stdin_data.size()) {
          close_if_open(in_pipe[1]);
        }
      }
    }
    if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
      drain_fd(out_pipe[0], res.stdout_str, false);
    }
    if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
      drain_fd(err_pipe[0], res.stderr_str, true);
    }
  }

  unregister_child(pid);
  close_if_open(in_pipe[1]);
  close_if_open(out_pipe[0]);
  close_if_open(err_pipe[0]);
  // A timeout wins over a callback cancellation raised while tearing down.
  res.cancelled = cancel_requested && !res.timed_out;

  if (spec.stream_output) {
    std::cout.flush();
    std::cerr.flush();
  }

  if (res.timed_out) {
    res.exit_code = 124;
  } else if (echild) {
    res.exit_code = -1;
  } else if (WIFEXITED(wait_status)) {
    res.exit_code = WEXITSTATUS(wait_status);
  } else if (WIFSIGNALED(wait_status)) {
    res.exit_code = 128 + WTERMSIG(wait_status);
  } else {
    res.exit_code = 1;
  }
  return res;
}

void install_signal_forwarding() {
  struct sigaction sa{};
  sa.sa_handler = forward_signal_handler;
  sigemptyset(&sa.sa_mask);
  for (int sig : {SIGINT, SIGTERM, SIGHUP}) {
    sigaddset(&sa.sa_mask, sig);
  }
  sa.sa_flags = 0;
  for (int sig : {SIGINT, SIGTERM, SIGHUP}) {
    (void)::sigaction(sig, &sa, nullptr);
  }
}

void set_result_line(std::string line, int exit_code) {
  (void)::signal(SIGPIPE, SIG_IGN); // A closed pipe must not replace the exit code.
  // Never freed, also not at the end of the program, because a signal can still come then.
  static auto &lines = *new std::list<ResultLine>;
  g_result_line.store(&lines.emplace_back(std::move(line), exit_code));
}

auto finish_with_result_line() noexcept -> int {
  sigset_t old_mask;
  block_forwarded_signals(old_mask);
  return write_result_line(static_cast<int>(ExitCode::ok));
}

void terminate_registered_children() noexcept { kill_tracked_groups(SIGTERM); }

auto registered_child_count() noexcept -> std::size_t {
  std::size_t n = 0;
  for (auto const &slot : g_children) {
    if (slot.load() > 0) {
      ++n;
    }
  }
  return n;
}

auto ProcessRunner::now() const -> std::chrono::steady_clock::time_point {
  return std::chrono::steady_clock::now();
}

void ProcessRunner::pause_until(std::chrono::steady_clock::time_point until) {
  if (util::getenv_opt("SHIPKIT_NO_SLEEP") != "1") {
    std::this_thread::sleep_until(until);
  }
}

auto parse_duration_seconds(std::string_view spec) -> Result<std::chrono::seconds> {
  auto const trimmed = util::trim(spec);
  if (trimmed.empty()) {
    return err(ExitCode::refused, "empty duration");
  }
  std::int64_t mult = 1;
  std::string_view num_part = trimmed;
  char last = trimmed.back();
  if (std::isalpha(static_cast<unsigned char>(last)) != 0) {
    num_part = trimmed.substr(0, trimmed.size() - 1);
    switch (last) {
    case 's':
      mult = 1;
      break;
    case 'm':
      mult = 60;
      break;
    case 'h':
      mult = 3600;
      break;
    case 'd':
      mult = 86400;
      break;
    default:
      return err(ExitCode::refused, "invalid duration unit in '" + std::string(trimmed) + "'");
    }
  }
  if (num_part.empty()) {
    return err(ExitCode::refused, "invalid duration '" + std::string(trimmed) + "'");
  }
  for (char ch : num_part) {
    if (std::isdigit(static_cast<unsigned char>(ch)) == 0) {
      return err(ExitCode::refused, "invalid duration '" + std::string(trimmed) + "'");
    }
  }
  std::int64_t val = 0;
  auto [ptr, ec] = std::from_chars(num_part.data(), num_part.data() + num_part.size(), val);
  if (ec != std::errc{} || ptr != num_part.data() + num_part.size() || val < 0
      || val > std::numeric_limits<std::int64_t>::max() / mult) {
    return err(ExitCode::refused, "duration out of range: '" + std::string(trimmed) + "'");
  }
  return std::chrono::seconds{val * mult};
}

} // namespace shipkit
