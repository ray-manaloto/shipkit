#include "shipkit/herdr_tidy.hpp"

#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#endif

#include <algorithm>
#include <cerrno>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "shipkit/util.hpp"

namespace shipkit {

auto process_cwd(int pid) -> Result<std::filesystem::path> {
#ifdef __APPLE__
  struct proc_vnodepathinfo info{};
  if (proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &info, sizeof(info)) == sizeof(info)) {
    return std::filesystem::path(info.pvi_cdir.vip_path);
  }
  if (errno == ESRCH) {
    return std::filesystem::path{};
  }
#else
  std::error_code ec;
  auto path = std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/cwd", ec);
  if (!ec) {
    return path;
  }
  if (ec == std::errc::no_such_file_or_directory
      && !std::filesystem::exists("/proc/" + std::to_string(pid))) {
    return std::filesystem::path{};
  }
#endif
  return err(ExitCode::refused, "cannot inspect cwd for PID " + std::to_string(pid));
}

void scan_agent_processes(ProcessRunner &runner, std::filesystem::path const &root, bool allow_self,
                          LiveAgents &scan) {
  ProcessSpec spec;
  spec.argv = {"ps", "-A", "-o", "pid=,ppid=,comm="};
  spec.timeout = std::chrono::seconds{30};
  auto result = runner.run(spec);
  if (result.exit_code != 0 || result.timed_out || result.stdout_str.empty()) {
    scan.problems.emplace_back("agent process scan failed");
    return;
  }
  std::unordered_map<int, int> parents;
  std::vector<std::pair<int, std::string>> agents;
  std::istringstream lines(result.stdout_str);
  for (std::string line; std::getline(lines, line);) {
    std::istringstream fields(line);
    int pid = 0, parent = 0;
    if (!(fields >> pid >> parent) || pid < 0 || parent < 0) {
      scan.problems.emplace_back("malformed agent process scan");
      return;
    }
    parents.emplace(pid, parent);
    std::string command;
    std::getline(fields, command);
    std::filesystem::path executable(util::trim(command));
    auto name = executable.filename().string();
    if (name.empty()) {
      scan.problems.emplace_back("agent process scan returned an empty command");
      return;
    }
    if (is_managed_agent(name) || executable.parent_path().parent_path().filename() == "claude") {
      agents.emplace_back(pid, name);
    }
  }
  std::unordered_set<int> ancestors;
  for (int pid = getpid(); pid > 1 && ancestors.insert(pid).second && parents.contains(pid);) {
    pid = parents.at(pid);
  }
  if (allow_self && !scan.self_tab.empty() && !util::getenv_opt("SHIPKIT_LAND_PARENT")
      && !ancestors.contains(scan.self_pid) && !ancestors.contains(scan.terminal_pid)) {
    scan.problems.push_back("cannot verify caller process for " + scan.self_tab);
    scan.self_tab.clear();
  }
  for (const auto &[pid, name] : agents) {
    auto cwd = process_cwd(pid);
    if (!cwd) {
      scan.problems.push_back(cwd.error().message);
    } else if (!cwd->empty() && util::is_inside(*cwd, root)) {
      if (std::ranges::any_of(scan.occupied, [pid](auto const &tab) {
            return pid == tab.pid || pid == tab.terminal_pid;
          })) {
        continue;
      }
      if (!(allow_self && !scan.self_tab.empty()
            && (pid == scan.self_pid || ancestors.contains(pid)))) {
        scan.problems.push_back(name + " (PID " + std::to_string(pid) + ")");
      }
    }
  }
}

} // namespace shipkit
