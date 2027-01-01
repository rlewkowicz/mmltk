#pragma once
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

namespace mmltk::acceptance::wayland::studio {
using Inspector = std::function_ref<nlohmann::json(std::vector<std::string>)>;
void prepare_upscale_cache(const std::filesystem::path& working);
// One isolated lifetime, including native startup, inspector admission and shutdown.
void visit_browser(const std::filesystem::path& working, const std::filesystem::path& evidence,
                   bool high_dpi, std::optional<unsigned> elapsed_ms, const std::string& fixture,
                   std::function_ref<void(Inspector)> visit);
[[nodiscard]] std::string await_layout_script(std::string_view id, std::string_view condition);
[[nodiscard]] nlohmann::json reveal(Inspector, nlohmann::json layout, const char* id);
void run();
[[nodiscard]] nlohmann::json operation_tree(const nlohmann::json& layout);
[[nodiscard]] nlohmann::json compare(const std::filesystem::path& reference,
                                     const std::filesystem::path& candidate);
[[nodiscard]] nlohmann::json case_matrix(bool smoke);
[[nodiscard]] nlohmann::json read_reference(const std::filesystem::path& directory);
}  // namespace mmltk::acceptance::wayland::studio
