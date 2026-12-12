#pragma once
#include "src/backend/media/live/live_measurement.h"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>
#include <utility>
#include <nlohmann/json.hpp>
namespace mmltk::acceptance::wayland {
class PerformanceAudit final {
 using Measurement = backend::media::live::performance::LiveMeasurement;
 Measurement* shared_{};
 unsigned index_{};
 nlohmann::json windows_ = nlohmann::json::array();
 std::uint64_t cpu_before_{}, fixture_begin_ns_{};
public:
 explicit PerformanceAudit(const std::filesystem::path& file);
 ~PerformanceAudit();
 PerformanceAudit(const PerformanceAudit&) = delete;
 PerformanceAudit& operator=(const PerformanceAudit&) = delete;
 static nlohmann::json common(const nlohmann::json& before, const nlohmann::json& after);
 bool attached() const { return shared_->attached.load(std::memory_order_acquire); }
 static nlohmann::json platform(int host_pid);
 void arm(std::string_view label, bool instrumented, std::uint64_t begin_ns, std::uint64_t end_ns);
 void begin_observation();
 void end(std::optional<std::uint64_t> produced, std::optional<std::uint64_t> allocations, std::optional<std::uint64_t> ticks, std::optional<std::uint64_t> missed);
 void browser(nlohmann::json evidence) { windows_.back()["browser"] = std::move(evidence); }
 nlohmann::json report(std::uint64_t period_ns) const;
};
}
