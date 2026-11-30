#pragma once
#include <array>
#include <tuple>
#include <cstdint>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <filesystem>
#include <map>
#include <set>
#include "audit_replay.h"
#include "src/backend/media/capture/tests/support/screen_capture_fixture.h"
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
// Preserve rotated application logs for exact replay. Hard links pin each inode
// once inside this session's temporary directory on the evidence filesystem.
class ScreenApplicationLog final {
public:
 ScreenApplicationLog() = default;
 ~ScreenApplicationLog();
 ScreenApplicationLog(const ScreenApplicationLog&) = delete;
 ScreenApplicationLog& operator=(const ScreenApplicationLog&) = delete;
 void observe(const std::filesystem::path& active);
 [[nodiscard]] std::size_t size() const noexcept { return generations_; }
 [[nodiscard]] std::filesystem::path file(std::size_t index) const { return directory_ / std::to_string(index); }

private:
 std::filesystem::path directory_;
 std::size_t generations_{};
};
class ScreenAudit final {
public:
 using ProductionWindow = backend::media::capture::test_support::ScreenProductionWindow;
 void record_window(ProductionWindow);
 [[nodiscard]] nlohmann::json latency_evidence(std::size_t window) const;
 void native(const nlohmann::json& record);
 void browser(const nlohmann::json& record, SurfaceAudit& surfaces);
 void consume(const nlohmann::json& application_record);
 void read_application(const ScreenApplicationLog& log, const backend::media::capture::test_support::MonitorPattern* monitor = nullptr);
 [[nodiscard]] nlohmann::json portal_evidence(bool consented) const;
 [[nodiscard]] std::string_view join_failure(const SurfaceAudit& surfaces, bool analysis) const;
 void check(std::string_view profile, const std::filesystem::path& evidence, const SurfaceAudit& surfaces, const backend::media::capture::test_support::MonitorPattern& monitor,
  const backend::media::capture::test_support::ScreenFixtureObservations& fixture) const;

private:
 using PhysicalFrame = std::pair<std::uint64_t, std::uint64_t>;
 struct Measurement {
  ProductionWindow production;
  struct Frame {
   nlohmann::json delivery, submission, ready;
   std::uint64_t source_session{}, local_sequence{};
  };
  std::array<Frame, std::tuple_size_v<decltype(ProductionWindow::frames)>> frames{};
  std::uint64_t session{};
  // Each publication contributes its PTS to the first tick at which it is usable.
  std::array<std::uint64_t, std::tuple_size_v<decltype(ProductionWindow::frames)>> usable_pts{};
  using Call = std::array<std::uint64_t,5>;
  std::map<Call,nlohmann::json> model_outcomes;
 };
 std::vector<Measurement> windows_;
 std::optional<Measurement::Call> active_model_;
 std::vector<nlohmann::json> allocations_, cold_models_;
 nlohmann::json first_ready_;
 std::map<std::uint64_t, std::array<std::uint64_t,2>> preparation_;
 void observe_latency(const nlohmann::json&);
 std::unique_ptr<AuditReplay> replay_;
 std::set<PhysicalFrame> wanted_frames_, wanted_buffers_, wanted_formats_;
 std::map<std::uint64_t, PhysicalFrame> publications_;
 std::string model_failure_;
 std::uint64_t published_count_{}, delivered_count_{}, unique_transferred_{}, consumed_buffers_{}, preparing_deliveries_{}, model_calls_{}, model_completions_{}, replacements_{}, transfers_{},
  input_attempts_{};
 std::uint64_t first_arrival_{}, last_arrival_{}, maximum_pool_{}, maximum_storage_{}, maximum_receiver_{};
 std::map<std::uint64_t, std::uint64_t> last_delivery_;
 struct Publication {
  std::uint64_t time_ns, generation;
 };
 std::map<PhysicalFrame, Publication> committed_;
 const backend::media::capture::test_support::MonitorPattern* monitor_{};
 bool delivery_pass_{}, preparing_{};
 std::vector<nlohmann::json> draws_, annotation_opens_;
 std::map<PhysicalFrame, nlohmann::json> inputs_;
 std::map<PhysicalFrame, nlohmann::json> negotiated_, delivered_, transferred_;
 using Submission = std::pair<PhysicalFrame, std::uint64_t>;
 std::set<Submission> wanted_models_;
 std::map<Submission, nlohmann::json> models_;
 nlohmann::json authorized_, closed_, formats_, rejected_;
};
}  // namespace mmltk::acceptance::wayland
