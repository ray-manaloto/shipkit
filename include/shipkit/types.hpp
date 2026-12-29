#pragma once

#include <expected>
#include <string>
#include <string_view>

namespace shipkit {

enum class ExitCode : int {
  ok = 0,
  check_failed = 1,
  timeout = 2,
  refused = 3,
  api_unavailable = 4,
};

struct Error {
  ExitCode code = ExitCode::refused;
  std::string message;
};

template <typename T>
using Result = std::expected<T, Error>;

[[nodiscard]] inline auto err(ExitCode code, std::string message) -> std::unexpected<Error> {
  return std::unexpected<Error>{Error{code, std::move(message)}};
}

[[nodiscard]] constexpr auto version() noexcept -> std::string_view {
#ifdef SHIPKIT_VERSION
  return SHIPKIT_VERSION;
#else
  return "0.1.10";
#endif
}

} // namespace shipkit
