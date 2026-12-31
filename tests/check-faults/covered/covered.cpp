#include <string_view>

int main(int count, char **words) {
  std::string_view const fault = count > 1 ? words[1] : "none";
  int volatile reached = 0;
  if (fault != "uncovered") {
    reached = 1; // GCOVR_EXCL_LINE: the check has to ignore this marker.
  }
  return reached * 0;
}
