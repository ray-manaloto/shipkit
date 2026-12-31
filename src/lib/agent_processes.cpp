#include "shipkit/herdr_tidy.hpp"

#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "shipkit/util.hpp"

namespace shipkit {

#ifndef __APPLE__
namespace {

// A process is over once its only thread left is exiting (PF_EXITING, 4). Both come from one read,
// so a thread that starts another one or calls exec meanwhile is not missed.
auto is_over(std::filesystem::path const &proc) -> bool {
  std::ifstream file(proc / "stat");
  std::string stat;
  std::getline(file, stat, '\0'); // Does not throw when the process is reaped during the read.
  std::istringstream rest(stat.substr(stat.rfind(')') + 1));
  std::vector<std::string> const fields(std::istream_iterator<std::string>(rest), {});
  std::error_code ec;
  return fields.size() > 17
           ? (std::strtoul(fields[6].c_str(), nullptr, 10) & 4U) != 0 && fields[17] == "1"
           : !std::filesystem::exists(proc, ec) && !ec;
}

// Reads a link such as cwd from the first thread that has it, because the main thread may have
// ended before the others. Empty when the process is over.
auto read_process_link(int pid, std::string const &link) -> Result<std::filesystem::path> {
  auto const proc = std::filesystem::path("/proc") / std::to_string(pid);
  // The threads of an ending process leave one by one. 100 of them took 55 ms at most.
  for (int tries = 0; tries < 200; ++tries) {
    std::error_code ec, unread;
    for (std::filesystem::directory_iterator it(proc / "task", ec), end; !ec && it != end;
         it.increment(ec)) {
      auto path = std::filesystem::read_symlink(it->path() / link, unread);
      if (!unread) {
        return path;
      }
    }
    if (is_over(proc)) {
      return std::filesystem::path{};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }
  return err(ExitCode::refused, "cannot inspect " + link + " for PID " + std::to_string(pid));
}

} // namespace
#endif

auto process_cwd(int pid) -> Result<std::filesystem::path> {
#ifdef __APPLE__
  struct proc_vnodepathinfo info{};
  if (proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &info, sizeof(info)) == sizeof(info)) {
    return std::filesystem::path(info.pvi_cdir.vip_path);
  }
  if (errno == ESRCH) {
    return std::filesystem::path{};
  }
  return err(ExitCode::refused, "cannot inspect cwd for PID " + std::to_string(pid));
#else
  return read_process_link(pid, "cwd");
#endif
}

void scan_agent_processes(ProcessRunner &runner, std::filesystem::path const &root, bool allow_self,
                          LiveAgents &scan) {
  ProcessSpec spec;
  spec.argv = {"ps", "-A", "-o", "pid=,ppid=,stat=,comm="};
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
    std::string state;
    if (!(fields >> pid >> parent >> state) || pid < 0 || parent < 0) {
      scan.problems.emplace_back("malformed agent process scan");
      return;
    }
    if (state.starts_with('Z') && !state.contains('l')) { // l: other threads are left.
      continue;
    }
    parents.emplace(pid, parent);
    std::string command;
    std::getline(fields, command);
    std::filesystem::path executable(util::trim(command.substr(0, command.rfind(" <defunct>"))));
    auto name = executable.filename().string();
    if (name.empty()) {
      scan.problems.emplace_back("agent process scan returned an empty command");
      return;
    }
#ifdef __linux__
    // Claude's native installer runs a version-named executable. Linux ps prints only comm.
    if (name.front() >= '0' && name.front() <= '9' && name.find('.') != std::string::npos) {
      auto program = read_process_link(pid, "exe");
      if (!program) {
        scan.problems.push_back("cannot identify versioned process PID " + std::to_string(pid));
      }
      executable = program.value_or("");
    }
#endif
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
  auto belongs_to = [&](int pid, int terminal, int foreground) {
    // Bound the walk even for an inconsistent process snapshot during PID reuse.
    for (std::size_t depth = 0; pid > 1 && depth < parents.size(); ++depth) {
      if (pid == terminal || pid == foreground) {
        return true;
      }
      auto it = parents.find(pid);
      if (it == parents.end() || it->second == pid) {
        break;
      }
      pid = it->second;
    }
    return false;
  };
  for (const auto &[pid, name] : agents) {
    auto cwd = process_cwd(pid);
    if (!cwd) {
      scan.problems.push_back(cwd.error().message);
    } else if (!cwd->empty() && util::is_inside(*cwd, root)) {
      if (std::ranges::any_of(scan.occupied, [&](auto const &tab) {
            return belongs_to(pid, tab.terminal_pid, tab.pid);
          })) {
        continue;
      }
      if (!(allow_self && !scan.self_tab.empty()
            && belongs_to(pid, scan.terminal_pid, scan.self_pid))) {
        ++scan.native_occupants;
        scan.problems.push_back(name + " (PID " + std::to_string(pid) + ")");
      }
    }
  }
}

} // namespace shipkit
