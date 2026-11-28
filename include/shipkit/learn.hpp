#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "shipkit/types.hpp"

namespace shipkit {

[[nodiscard]] auto reviews_ledger_path() -> std::filesystem::path;

[[nodiscard]] auto parse_iso8601_utc_ns(std::string_view iso) -> Result<std::int64_t>;

[[nodiscard]] auto has_review_for_land(std::filesystem::path const &ledger_path,
                                       std::string_view plan_id, std::string_view worktree_slug,
                                       std::string_view first_commit_at) -> Result<bool>;

[[nodiscard]] auto has_review_for_plan(std::filesystem::path const &ledger_path,
                                       std::string_view plan_id) -> Result<bool>;

} // namespace shipkit
