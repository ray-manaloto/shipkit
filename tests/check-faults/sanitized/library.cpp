#include <cstdlib>

int heap() {
  int *const numbers = new int[4]();
  int volatile index = 4;
  int const value = numbers[index];
  delete[] numbers;
  return value * 0;
}

int known_leak() {
  void *volatile lost = std::malloc(64);
  lost = nullptr;
  return lost == nullptr ? 0 : 1;
}

#ifdef PLANT_OPTIONS
extern "C" char const *__asan_default_options() { return "detect_leaks=0"; }
#endif
