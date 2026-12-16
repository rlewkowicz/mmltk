#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <vector>
#include "src/frameworks/reflection/reflected_declarations.h"
#include <nlohmann/json_fwd.hpp>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
namespace mmltk::common::system {
struct DmaVolume {
 MMLTK_MAX_PATH_BYTES std::string directory;
 MMLTK_MAX_BYTES(36U) std::string uuid;
 std::uint64_t available{};
 bool operator==(const DmaVolume&) const = default;
};
MMLTK_REFLECT_FIELDS(DmaVolume)
[[nodiscard]] std::vector<DmaVolume> inspect_dma_storage(const std::filesystem::path& profile,bool application);
// Both the standalone driver and the unprivileged application speak this
// protocol. The application uses the mounted host root and its build identity.
enum class DmaAction : std::uint8_t { status, preflight, build, enroll, check, install, verify, trial, restore, qualify, capture };
MMLTK_REFLECT_ENUM(DmaAction)
struct DmaSetupExchange {
 DmaAction action;
 std::string package;
 std::string session;
 std::string selection;
 std::stop_token stop{};
 std::function<void()> authorized{};
 std::function<int()> fixture{};
 std::function<std::string()> capture{};
};
struct DmaSetupDenied final : std::runtime_error { using std::runtime_error::runtime_error; };
struct DmaSetupUncertain final : std::runtime_error { using std::runtime_error::runtime_error; };
[[nodiscard]] nlohmann::json transact_dma_setup(const DmaSetupExchange&);
}  // namespace mmltk::common::system
