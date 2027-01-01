#include <catch2/catch_test_macros.hpp>
#include <array>
#include <cstddef>
#include <meta>
#include <string_view>
#include <type_traits>
#include <utility>
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/shell/application_shell.h"
#include "controller/shell/application_shutdown_order.h"
#include "controller/shell/application_system_storage.h"
#include "controller/subsystems/explore/explore_system.h"
#include "controller/subsystems/upscale/upscale_system.h"
#include "controller/subsystems/validate/validation_system.h"

namespace mmltk::controller::shell {
namespace {
TEST_CASE("application shell is a single non-copyable ordinary composition") {
  STATIC_CHECK(std::is_constructible_v<ApplicationShell, ApplicationShellConfig>);
  STATIC_CHECK_FALSE(std::is_copy_constructible_v<ApplicationShell>);
  STATIC_CHECK_FALSE(std::is_copy_assignable_v<ApplicationShell>);
}

TEST_CASE("Worker shutdown covers each dependency once outside setup and presentation") {
  constexpr auto expected = std::to_array<std::string_view>({
    "live",
    "upscale",
    "annotation",
    "explore",
    "predict",
    "export_system",
    "validation",
    "training",
    "model",
    "dataset",
    "file_dialog",
  });
  constexpr auto names = [] consteval {
    std::array<std::string_view, kWorkerShutdownOrder.size()> order{};
    std::size_t index = 0;
    for (const auto member : kWorkerShutdownOrder)
      order[index++] = std::define_static_string(std::meta::identifier_of(member));
    return order;
  }();
  STATIC_CHECK(names == expected);
  const ApplicationSystemConfiguration configuration;
  CHECK(configuration.file_dialog_launch_directory == "/host");
}

TEST_CASE("shell visual wiring exposes exact-frame Upscale warm-up") {
  STATIC_CHECK(std::is_same_v<decltype(UpscaleRequest{}.source), VisualFrame>);
  STATIC_CHECK(std::is_same_v<decltype(UpscaleRequest{}.document), VisualDocumentFacts>);
  STATIC_CHECK(std::is_same_v<decltype(ExploreSnapshot{}.document), VisualDocumentFacts>);
  STATIC_CHECK(std::is_trivially_copyable_v<UpscaleRequest>);
  STATIC_CHECK(noexcept(std::declval<UpscaleSystem&>().Warm(VisualExtent{})));
  STATIC_CHECK(noexcept(std::declval<ValidationSystem&>().DisplaySettingsChanged()));
  STATIC_CHECK(
      std::is_invocable_r_v<VisualDocumentRead, ExactVisualDocumentBorrower, const VisualFrame&>);
}
}  // namespace
}  // namespace mmltk::controller::shell
