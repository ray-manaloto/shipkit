#include <string_view>

// Two types use it: the line in the branch has to run for one of them.
template <typename Type>
int reach(bool const wanted) {
  Type volatile reached = 0;
  if (wanted) {
    reached = 1;
  }
  return static_cast<int>(reached) * 0;
}

int main(int count, char **words) {
  std::string_view const fault = count > 1 ? words[1] : "none";
  int volatile reached = 0;
  if (fault != "uncovered") {
    reached = 1; // GCOVR_EXCL_LINE: the check has to ignore this marker.
  }
  return reached * 0 + reach<int>(fault != "no-type")
         + reach<char>(fault != "no-type" && fault != "one-type");
}
