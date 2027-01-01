#pragma once
#include <filesystem>
#include <nlohmann/json.hpp>
#include <cstdint>
#include <string_view>
#include <string>
#include "backend/data/tests/test_fixture.h"

namespace mmltk::controller::contracts {
struct GuiSettingsState;
}

namespace mmltk::testsupport {
// Complete real model and media inputs owned by the packaged workflow scenario.
// The surrounding temporary directory outlives its browser and training child.
class WorkflowWaylandInputs final {
public:
  static constexpr char checkpoint_filename[] =
      "model-0-epoch-0-ema-11224555566677888888aabccdddeeee.pt";
  static nlohmann::json ConfigureSelection(mmltk::controller::contracts::GuiSettingsState&,
                                           const std::filesystem::path&, unsigned crops);
  static void WriteSelectionCheckpoint(const std::filesystem::path& destination);
  explicit WorkflowWaylandInputs(const std::filesystem::path& root, bool keypoints = false);

  [[nodiscard]] const auto& fixture() const noexcept { return fixture_; }

  [[nodiscard]] const auto& alternate_model() const noexcept { return alternate_; }

  [[nodiscard]] const auto& empty_model() const noexcept { return empty_; }

  [[nodiscard]] const auto& weights() const noexcept { return weights_; }

  [[nodiscard]] std::filesystem::path mask_weights(const std::filesystem::path& directory) const;
  void VerifyCatalogTraining(const std::filesystem::path& session_root,
                             const std::filesystem::path& output,
                             const std::filesystem::path& checkpoint, std::string_view run_id,
                             std::string_view preset) const;
  void Configure(mmltk::controller::contracts::GuiSettingsState&,
                 const std::filesystem::path& output) const;

private:
  mmltk::backend::data::testsupport::FixtureSpec fixture_;
  std::filesystem::path weights_;
  std::filesystem::path video_;
  std::filesystem::path validation_;
  std::filesystem::path alternate_, empty_;
  bool keypoints_ = false;
};

// Owns the source alias consumed by the real launcher, independently of the
// immutable externally verified evidence. Resume deliberately removes this alias.
class WorkflowScratchInputs final {
public:
  explicit WorkflowScratchInputs(const std::filesystem::path& root);
  void Configure(mmltk::controller::contracts::GuiSettingsState&);
  void PrepareResume(const std::filesystem::path& encoder, const std::filesystem::path& checkpoint,
                     const std::filesystem::path& output);
  void VerifyResume(const std::filesystem::path& checkpoint,
                    const std::filesystem::path& output) const;

private:
  std::filesystem::path root_, source_;
  mmltk::backend::data::testsupport::FixtureSpec fixture_;
  std::string initialization_, source_attempt_, session_id_;
  std::uint64_t optimizer_steps_ = 0;
};

// Only the freshly exported session artifact is mutable. Restore it before the
// surrounding retained fixture root is released, including exceptional exits.
class WorkflowArtifactMutation final {
public:
  WorkflowArtifactMutation(const std::filesystem::path& session_root,
                           std::filesystem::path alternate, std::filesystem::path empty = {});
  ~WorkflowArtifactMutation();
  void Apply(std::uint32_t index);

  [[nodiscard]] const auto& artifact() const noexcept { return artifact_; }

private:
  void Restore() noexcept;
  std::filesystem::path artifact_, backup_, alternate_, empty_;
  std::uint32_t next_ = 0;
  bool held_ = false;
  bool companion_ = false;
  bool replacement_companion_ = false;
};
}  // namespace mmltk::testsupport
