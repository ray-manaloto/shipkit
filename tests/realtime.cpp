#include <mutex>
#include <string_view>

#include "shipkit/util.hpp"

namespace {

auto accepts_slug(std::string_view slug) [[clang::nonblocking]] -> bool {
  return shipkit::util::is_valid_slug(slug);
}

void acquire_lock(std::mutex &mutex) [[clang::nonblocking]] { std::lock_guard guard(mutex); }

} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--lock") {
    std::mutex mutex;
    acquire_lock(mutex);
    return 1;
  }

  return argc == 3 && accepts_slug(argv[1]) && !accepts_slug(argv[2]) ? 0 : 1;
}
