#pragma once
#include <cstdint>
#include <filesystem>
#include <map>
#include <string_view>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>
namespace mmltk::backend::media::capture::test_support {
struct MonitorPattern;
struct ScreenFixtureObservations;
}  // namespace mmltk::backend::media::capture::test_support
namespace mmltk::acceptance::wayland {
struct SurfaceAudit;
class ScreenAudit final {
public:
 void native(const nlohmann::json& record);
 void browser(const nlohmann::json& record, const SurfaceAudit& surfaces);
 void consume(const nlohmann::json& application_record);
 void read_application(const std::filesystem::path& path);
 [[nodiscard]] nlohmann::json portal_evidence(bool consented) const;
 [[nodiscard]] std::string_view join_failure(const SurfaceAudit& surfaces, bool analysis) const;
 void check(std::string_view profile, const std::filesystem::path& evidence, const SurfaceAudit& surfaces, const backend::media::capture::test_support::MonitorPattern& monitor,
  const backend::media::capture::test_support::ScreenFixtureObservations& fixture) const;

private:
 using PhysicalFrame = std::pair<std::uint64_t, std::uint64_t>;
 std::map<std::uint64_t, PhysicalFrame> publications_;
 std::vector<nlohmann::json> draws_, annotation_opens_;
 std::map<PhysicalFrame, nlohmann::json> inputs_;
 std::map<PhysicalFrame, nlohmann::json> negotiated_, delivered_, transferred_;
 std::multimap<PhysicalFrame, nlohmann::json> models_;
 nlohmann::json authorized_, closed_, formats_, rejected_;
};
}  // namespace mmltk::acceptance::wayland
