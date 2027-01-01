#pragma once
#include "frameworks/reflection/reflection_metadata.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <meta>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace mmltk::tools {
/// Group native executables by the role requested through the wrapper.
enum class NativeSuite : std::uint8_t {
  /// Exercise application systems with their backend integrations.
  application_systems,
  /// Isolate controller, domain and service contract checks.
  application_contracts,
  /// Verify physical browser transport and attachment behavior.
  transport,
  /// Cover browser process ownership and shell shutdown.
  browser_runtime,
  /// Reserve packaged Wayland hardware acceptance for explicit selection.
  workspace_wayland,
  /// Run core runtime, dataset and compiler checks.
  core,
  /// Exercise the native detector model and its deployment paths.
  rfdetr,
  /// Run the general inventory excluding explicit workspace acceptance.
  all,
  /// Select every native executable for compilation in declaration order.
  build
};
MMLTK_REFLECT_ENUM(NativeSuite)
/// Determine which storage grants accompany a test program.
enum class TestInputs : std::uint8_t {
  /// Run without dedicated raw or dataset input selection.
  Ordinary,
  /// Expose the requested raw storage endpoints.
  Raw,
  /// Prepare the dataset environment for this executable.
  Dataset
};
/// Control admission priority and eligibility for splitting tests.
enum class TestSchedule : std::uint8_t {
  /// Queue the executable as an ordinary whole-program job.
  Ordinary,
  /// Start this executable early alongside other long-running work.
  Priority,
  /// Permit automatic splitting in an unfiltered parallel batch.
  Shardable
};

/// Associate storage requirements and scheduling constraints with one program.
struct TestPolicy {
  /// Choose the input environment exposed during execution.
  TestInputs inputs{};
  /// Guide batch admission independently of suite order.
  TestSchedule schedule{};
};

/// Describe explicit suite positions and runtime requirements at compile time.
struct TestPlan {
  /// Assign one executable a place within a named suite.
  struct Position {
    /// Identify the explicitly ordered suite receiving this program.
    NativeSuite suite;
    /// Use a one-based position unique within the suite.
    std::uint8_t ordinal;
  };

  /// Size per-suite storage from the registered suite declarations.
  static constexpr auto suite_count = frameworks::reflection::enum_entries<NativeSuite>().size();
  /// Store positions by suite with zero indicating absent membership.
  std::array<std::uint8_t, suite_count> order{};
  /// Preserve input and scheduling choices for runtime dispatch.
  TestPolicy policy;

  /// Reject repeated positions, zero ordinals and explicit membership in derived suites.
  consteval TestPlan(std::initializer_list<Position> positions, TestInputs inputs = {},
                     TestSchedule schedule = {})
      : policy{inputs, schedule} {
    for (const auto [suite, ordinal] : positions) {
      auto& slot = order.at(std::to_underlying(suite));
      if (suite == NativeSuite::build || suite == NativeSuite::all || !ordinal || slot)
        throw "invalid or repeated native suite membership";
      slot = ordinal;
    }
  }
};
/// Name native build targets and declare their execution policy once.
enum class NativeTestProgram : std::uint8_t {
  /// Run application acceptance with the dataset environment.
  mmltk_acceptance[[= TestPlan({{NativeSuite::core, 2}}, TestInputs::Dataset)]],
  /// Exercise backend data handling with dataset access.
  mmltk_backend_data_tests[[= TestPlan({{NativeSuite::core, 3}}, TestInputs::Dataset)]],
  /// Check image resampling in the core suite.
  mmltk_backend_imaging_resample_tests[[= TestPlan({{NativeSuite::core, 4}})]],
  /// Exercise raster operations used by the detector suite.
  mmltk_backend_imaging_raster_tests[[= TestPlan({{NativeSuite::rfdetr, 3}})]],
  /// Cover backend annotation imaging in general native runs.
  mmltk_backend_imaging_annotation_tests[[= TestPlan({})]],
  /// Grant raw source access for exploratory imaging tests.
  mmltk_backend_imaging_explore_tests[
      [= TestPlan({{NativeSuite::application_systems, 12}}, TestInputs::Raw)]],
  /// Exercise backend upscaling independently of controller tests.
  mmltk_backend_imaging_upscale_tests[[= TestPlan({})]],
  /// Verify live media integration in application system runs.
  mmltk_backend_media_live_tests[[= TestPlan({{NativeSuite::application_systems, 13}})]],
  /// Check neural network layers before higher-level detector programs.
  mmltk_backend_ml_layers_tests[[= TestPlan({{NativeSuite::rfdetr, 1}})]],
  /// Verify CUDA machine learning operations within the detector suite.
  mmltk_backend_ml_cuda_tests[[= TestPlan({{NativeSuite::rfdetr, 2}})]],
  /// Check model discovery and catalog behavior in core runs.
  mmltk_backend_models_catalog_tests[[= TestPlan({{NativeSuite::core, 5}})]],
  /// Validate detector model contracts before core execution.
  mmltk_backend_models_rfdetr_contract_tests[[= TestPlan({{NativeSuite::rfdetr, 4}})]],
  /// Allow automatic sharding of the detector core workload.
  mmltk_backend_models_rfdetr_core_tests[
      [= TestPlan({{NativeSuite::rfdetr, 5}}, TestInputs::Ordinary, TestSchedule::Shardable)]],
  /// Exercise detector training data transformations.
  mmltk_backend_models_rfdetr_augmentation_tests[[= TestPlan({{NativeSuite::rfdetr, 6}})]],
  /// Provide dataset inputs for detector export checks.
  mmltk_backend_models_rfdetr_export_tests[
      [= TestPlan({{NativeSuite::rfdetr, 7}}, TestInputs::Dataset)]],
  /// Share video coverage between application and detector suites.
  mmltk_backend_media_video_tests[
      [= TestPlan({{NativeSuite::application_systems, 14}, {NativeSuite::rfdetr, 8}})]],
  /// Run detector inference against the dataset environment.
  mmltk_backend_models_rfdetr_inference_tests[
      [= TestPlan({{NativeSuite::rfdetr, 9}}, TestInputs::Dataset)]],
  /// Prioritize dataset-backed detector training when scheduling parallel jobs.
  mmltk_backend_models_rfdetr_training_tests[
      [= TestPlan({{NativeSuite::rfdetr, 10}}, TestInputs::Dataset, TestSchedule::Priority)]],
  /// Cover common Linux system behavior in the core suite.
  mmltk_common_system_tests[[= TestPlan({{NativeSuite::core, 6}})]],
  /// Check shared concurrency primitives in core runs.
  mmltk_common_concurrency_tests[[= TestPlan({{NativeSuite::core, 7}})]],
  /// Verify annotation controller behavior across system and contract suites.
  mmltk_controller_annotation_tests[[= TestPlan(
      {{NativeSuite::application_systems, 1}, {NativeSuite::application_contracts, 1}})]],
  /// Exercise browser controller ownership in both application selections.
  mmltk_controller_browser_tests[[= TestPlan(
      {{NativeSuite::application_systems, 2}, {NativeSuite::application_contracts, 2}})]],
  /// Start core coverage with visual systems shared across application suites.
  mmltk_controller_visual_systems_tests[[= TestPlan({{NativeSuite::application_systems, 7},
                                                     {NativeSuite::application_contracts, 5},
                                                     {NativeSuite::core, 1}})]],
  /// Check exploration controller behavior separately from raw image access.
  mmltk_controller_explore_tests[[= TestPlan(
      {{NativeSuite::application_systems, 8}, {NativeSuite::application_contracts, 6}})]],
  /// Exercise the upscaling controller through both application selections.
  mmltk_controller_upscale_tests[[= TestPlan(
      {{NativeSuite::application_systems, 9}, {NativeSuite::application_contracts, 7}})]],
  /// Verify live controller contracts and integration behavior.
  mmltk_controller_live_tests[[= TestPlan(
      {{NativeSuite::application_systems, 10}, {NativeSuite::application_contracts, 8}})]],
  /// Check shared controller services in both application suites.
  mmltk_controller_services_tests[[= TestPlan(
      {{NativeSuite::application_systems, 3}, {NativeSuite::application_contracts, 3}})]],
  /// Exercise shared test support used by application systems and contracts.
  mmltk_test_support_tests[[= TestPlan(
      {{NativeSuite::application_systems, 4}, {NativeSuite::application_contracts, 4}})]],
  /// Verify application shell integration in the systems suite.
  mmltk_controller_shell_tests[[= TestPlan({{NativeSuite::application_systems, 5}})]],
  /// Exercise controller coordination of data and compute systems.
  mmltk_controller_data_compute_systems_tests[
      [= TestPlan({{NativeSuite::application_systems, 6}})]],
  /// Supply dataset access for command-line entrypoint tests.
  mmltk_entrypoints_cli_tests[[= TestPlan({{NativeSuite::core, 8}}, TestInputs::Dataset)]],
  /// Check desktop runtime behavior in the isolated browser suite.
  mmltk_entrypoints_desktop_tests[[= TestPlan({{NativeSuite::browser_runtime, 1}})]],
  /// Exercise Firefox process ownership separately from packaged acceptance.
  mmltk_controller_firefox_process_tests[[= TestPlan({{NativeSuite::browser_runtime, 2}})]],
  /// Run tool entrypoint checks as part of core coverage.
  mmltk_entrypoints_tools_tests[[= TestPlan({{NativeSuite::core, 9}})]],
  /// Exercise shared GPU infrastructure in application system runs.
  mmltk_frameworks_gpu_tests[[= TestPlan({{NativeSuite::application_systems, 11}})]],
  /// Check process framework behavior in the general inventory.
  mmltk_frameworks_process_tests[[= TestPlan({})]],
  /// Verify serialization behavior in the application contract suite.
  mmltk_frameworks_serialization_tests[[= TestPlan({{NativeSuite::application_contracts, 9}})]],
  /// Isolate transport framework checks from full browser runtime execution.
  mmltk_frameworks_transport_tests[[= TestPlan({{NativeSuite::transport, 1}})]],
  /// Run packaged workspace integration exclusively through Wayland selection.
  mmltk_workspace_wayland_integration[[= TestPlan({{NativeSuite::workspace_wayland, 1}})]],
};
MMLTK_REFLECT_ENUM(NativeTestProgram)
/// Materialize ordered program lists and validate suite annotations at compile time.
inline constexpr auto native_inventory = frameworks::reflection::materialize<NativeTestProgram>(
    []<class Program, class Reflection>() consteval {
      constexpr auto count = Reflection::enumerators.size();
      /// Store the immutable results of reflecting native program declarations.
      struct Inventory {
        /// Index launch requirements directly by program identity.
        std::array<TestPolicy, count> policies{};
        /// Borrow ordered program spans backed by static arrays.
        std::array<std::span<const Program>, TestPlan::suite_count> suites{};
      } result;
      std::array<std::array<std::optional<Program>, count>, TestPlan::suite_count> slots{};
      std::array<std::size_t, TestPlan::suite_count> sizes{};
      std::size_t shardable = 0;
      template for (constexpr auto item : Reflection::enumerators) {
        constexpr auto plan = frameworks::reflection::reflected_annotation<item, TestPlan>();
        constexpr auto program = [:item:];
        if (std::to_underlying(program) != sizes[std::to_underlying(NativeSuite::build)])
          throw "noncontiguous native test inventory";
        result.policies[std::to_underlying(program)] = plan.policy;
        shardable += plan.policy.schedule == TestSchedule::Shardable;
        for (const auto suite : frameworks::reflection::enum_entries<NativeSuite>()) {
          const auto index = std::to_underlying(suite.value);
          const auto ordinal = plan.order[index];
          if (suite.value == NativeSuite::all &&
              plan.order[std::to_underlying(NativeSuite::workspace_wayland)])
            continue;
          if (!ordinal && suite.value != NativeSuite::all && suite.value != NativeSuite::build)
            continue;
          auto& slot = slots[index].at(ordinal ? ordinal - 1 : sizes[index]);
          if (slot)
            throw "duplicate native suite position";
          slot = program;
          ++sizes[index];
        }
      }
      if (shardable != 1)
        throw "expected one automatically sharded native program";
      for (std::size_t index = 0; index < slots.size(); ++index) {
        std::vector<Program> ordered;
        for (std::size_t i = 0; i < sizes[index]; ++i)
          ordered.push_back(slots[index][i].value());
        if (ordered.empty())
          throw "empty native suite";
        if (index == std::to_underlying(NativeSuite::workspace_wayland) && ordered.size() != 1)
          throw "expected a single Wayland binary";
        result.suites[index] = std::define_static_array(ordered);
      }
      return result;
    });

/// Return the ordered program view for a registered suite.
constexpr auto suite_programs(NativeSuite suite) {
  return native_inventory.suites.at(std::to_underlying(suite));
}

/// Return the selected program's launch policy or ordinary defaults when no program was resolved.
constexpr TestPolicy test_policy(std::optional<NativeTestProgram> program) {
  return program ? native_inventory.policies.at(std::to_underlying(*program)) : TestPolicy{};
}
}  // namespace mmltk::tools
