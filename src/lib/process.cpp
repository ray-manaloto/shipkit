#include "shipkit/process.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "shipkit/util.hpp"

extern char **environ;

namespace shipkit {
namespace {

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

auto build_env(std::vector<std::string> const &unset_env,
               std::vector<std::pair<std::string, std::string>> const &set_env)
  -> std::vector<std::string> {
  std::unordered_map<std::string, std::string> env_map;
  if (environ != nullptr) {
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

} // namespace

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

  auto resolved_exe = find_in_path(spec.argv[0]);
  if (!resolved_exe.has_value()) {
    res.exit_code = 127;
    res.stderr_str = "command not found: " + spec.argv[0];
    return res;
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

  auto env_storage = build_env(spec.unset_env, spec.set_env);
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

  pid_t pid = ::fork();
  if (pid < 0) {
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
    (void)::setpgid(0, 0);
    if (!cwd_path.empty()) {
      if (::chdir(cwd_path.c_str()) != 0) {
        ::_exit(126);
      }
    }
    if (::dup2(in_pipe[0], STDIN_FILENO) < 0 || ::dup2(out_pipe[1], STDOUT_FILENO) < 0) {
      ::_exit(126);
    }
    int err_target = spec.merge_stderr_to_stdout ? out_pipe[1] : err_pipe[1];
    if (::dup2(err_target, STDERR_FILENO) < 0) {
      ::_exit(126);
    }
    close_if_open(in_pipe[0]);
    close_if_open(in_pipe[1]);
    close_if_open(out_pipe[0]);
    close_if_open(out_pipe[1]);
    close_if_open(err_pipe[0]);
    close_if_open(err_pipe[1]);
    ::execve(exe_path.c_str(), argvp.data(), envp.data());
    ::_exit(127);
  }

  (void)::setpgid(pid, pid);
  close_if_open(in_pipe[0]);
  close_if_open(out_pipe[1]);
  close_if_open(err_pipe[1]);

  if (spec.stdin_data.empty()) {
    close_if_open(in_pipe[1]);
  } else {
    set_nonblock(in_pipe[1]);
  }
  set_nonblock(out_pipe[0]);
  if (err_pipe[0] >= 0) {
    set_nonblock(err_pipe[0]);
  }

  std::size_t stdin_offset = 0;
  auto const start_tp = std::chrono::steady_clock::now();
  bool reaped = false;
  int wait_status = 0;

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
        if (spec.stream_output) {
          if (is_err) {
            std::cerr.write(buf, static_cast<std::streamsize>(count));
          } else {
            std::cout.write(buf, static_cast<std::streamsize>(count));
          }
        }
      } else if (n == 0) {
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

  while (in_pipe[1] >= 0 || out_pipe[0] >= 0 || err_pipe[0] >= 0 || !reaped) {
    if (!reaped) {
      pid_t w = ::waitpid(pid, &wait_status, WNOHANG);
      if (w == pid) {
        reaped = true;
      }
    }

    if (spec.timeout.has_value() && !res.timed_out) {
      auto elapsed = std::chrono::steady_clock::now() - start_tp;
      if (elapsed >= *spec.timeout) {
        res.timed_out = true;
        (void)::kill(-pid, SIGTERM);
        auto term_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (!reaped && std::chrono::steady_clock::now() < term_deadline) {
          if (::waitpid(pid, &wait_status, WNOHANG) == pid) {
            reaped = true;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!reaped) {
          (void)::kill(-pid, SIGKILL);
          (void)::waitpid(pid, &wait_status, 0);
          reaped = true;
        }
        drain_fd(out_pipe[0], res.stdout_str, false);
        drain_fd(err_pipe[0], res.stderr_str, true);
        close_if_open(in_pipe[1]);
        close_if_open(out_pipe[0]);
        close_if_open(err_pipe[0]);
        break;
      }
    }

    if (in_pipe[1] < 0 && out_pipe[0] < 0 && err_pipe[0] < 0) {
      if (!reaped) {
        if (::waitpid(pid, &wait_status, WNOHANG) == pid) {
          reaped = true;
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
    if (spec.timeout.has_value()) {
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
    if (prc < 0 && errno == EINTR) {
      continue;
    }

    if (idx_in >= 0 && (pfds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
      if ((pfds[idx_in].revents & (POLLERR | POLLHUP)) != 0) {
        close_if_open(in_pipe[1]);
      } else {
        while (stdin_offset < spec.stdin_data.size()) {
          ssize_t n = ::write(in_pipe[1], spec.stdin_data.data() + stdin_offset,
                              spec.stdin_data.size() - stdin_offset);
          if (n > 0) {
            stdin_offset += static_cast<std::size_t>(n);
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
    if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      drain_fd(out_pipe[0], res.stdout_str, false);
    }
    if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      drain_fd(err_pipe[0], res.stderr_str, true);
    }
  }

  if (spec.stream_output) {
    std::cout.flush();
    std::cerr.flush();
  }

  if (res.timed_out) {
    res.exit_code = 124;
  } else if (WIFEXITED(wait_status)) {
    res.exit_code = WEXITSTATUS(wait_status);
  } else if (WIFSIGNALED(wait_status)) {
    res.exit_code = 128 + WTERMSIG(wait_status);
  } else {
    res.exit_code = 1;
  }
  return res;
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
  std::int64_t val = 0;
  for (char ch : num_part) {
    if (std::isdigit(static_cast<unsigned char>(ch)) == 0) {
      return err(ExitCode::refused, "invalid duration '" + std::string(trimmed) + "'");
    }
    val = val * 10 + (ch - '0');
  }
  return std::chrono::seconds{val * mult};
}

} // namespace shipkit
