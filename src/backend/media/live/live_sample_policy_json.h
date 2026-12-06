#pragma once
#include <cstdint>
#include <utility>
#include <nlohmann/json.hpp>

namespace mmltk::backend::media::live {
[[nodiscard]] inline nlohmann::json live_sample_policy_json(std::uint64_t revision, float inherited_confidence, nlohmann::json policy) {
 nlohmann::json result{{"revision", revision}, {"inherited_confidence", inherited_confidence}};
 result["policy"] = std::move(policy);
 return result;
}
}  // namespace mmltk::backend::media::live
