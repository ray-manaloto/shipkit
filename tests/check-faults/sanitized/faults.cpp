#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <limits>
#include <string_view>
#include <thread>

int heap();
int known_leak();

namespace {

int leak() {
  void *volatile lost = std::malloc(64);
  lost = nullptr;
  return lost == nullptr ? 0 : 1;
}

int overflow() {
  int volatile number = std::numeric_limits<int>::max();
  number = number + 1;
  return 0;
}

// The test ignores how its child ends.
int child(char const *program) {
  if (::fork() == 0) {
    ::execl(program, program, "heap", nullptr);
    ::_exit(9);
  }
  int status = 0;
  ::wait(&status);
  return 0;
}

int shared = 0;

int race() {
  std::thread other([] { ++shared; });
  ++shared;
  other.join();
  return 0;
}

} // namespace

int main(int count, char **words) {
  std::string_view const fault = count > 1 ? words[1] : "none";
  if (fault == "heap" || fault == "plain-library")
    return heap();
  if (fault == "leak")
    return leak();
  if (fault == "known-leak")
    return known_leak();
  if (fault == "skipped")
    return 77;
  if (fault == "overflow" || fault == "address-only")
    return overflow();
  if (fault == "child")
    return child(words[0]);
  return fault == "race" || fault == "known-race" ? race() : 0;
}
