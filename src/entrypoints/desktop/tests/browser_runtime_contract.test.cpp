#include <catch2/catch_test_macros.hpp>
#include <array>
#include <string>
#include <string_view>
#include <vector>
#include "browser_runtime_options.h"
#include "controller/presentation/presentation_system.h"
#include "controller/services/firefox/firefox_process_owner.h"
#include "controller/shell/application_shell.h"
#include "frameworks/reflection/reflected_descriptors.h"

namespace {
namespace services = mmltk::controller::services;
namespace shell = mmltk::controller::shell;

TEST_CASE("desktop runtime success follows Firefox and shell results") {
  const services::FirefoxProcessLifecycle firefox{
    .terminal = services::FirefoxProcessTerminal::Exited, .status = 0};
  CHECK(services::browser_runtime_exit_status(firefox, true) == 0);
  CHECK(services::browser_runtime_exit_status(firefox, false) != 0);
}

TEST_CASE("desktop shell configuration carries presentation settings") {
  const shell::ApplicationShellConfig configuration;
  CHECK(configuration.presentation.cuda_device_index == 0);
  CHECK(configuration.presentation.numa_node == -1);
  CHECK(configuration.presentation.extent.width == 1200U);
  CHECK(configuration.presentation.extent.height == 800U);
  CHECK(configuration.presentation.pitch_bytes == 4800U);
  CHECK(configuration.file_dialog_launch_directory == "/host");
  using Presentation = shell::ApplicationShellConfig::PresentationConfig;
  const Presentation width_only{.import_socket = {}, .extent = {.width = 2048U}};
  CHECK(width_only.pitch_bytes == 4800U);
  const Presentation explicit_pitch{
    .import_socket = {}, .extent = {.width = 2048U, .height = 256U}, .pitch_bytes = 8192U};
  CHECK(explicit_pitch.pitch_bytes == 8192U);
  const Presentation normalize_pitch{.import_socket = {}, .pitch_bytes = 0U};
  CHECK(normalize_pitch.pitch_bytes == 0U);
}
}  // namespace

TEST_CASE("desktop NUMA override is reflected, validated and materialized") {
  for (const auto option : {"--device-id", "--gpu"}) {
    const std::array<std::string_view, 5> arguments{option, "2", "--numa-node", "3", "--gdrcopy"};
    const auto configuration =
        mmltk::entrypoints::desktop::parse_browser_runtime_options(arguments);
    CHECK(configuration.presentation.cuda_device_index == 2);
    CHECK(configuration.presentation.numa_node == 3);
    CHECK(configuration.source_transfer == mmltk::backend::data::SourceTransfer::GdrCopy);
  }
  using mmltk::backend::data::SourceTransfer;
  using mmltk::entrypoints::desktop::parse_browser_runtime_options;
  CHECK_FALSE(parse_browser_runtime_options({}).source_transfer);
  for (const std::string_view token : {"--gdrcopy=", "--gdrcopy=2"}) {
    CHECK_THROWS_AS(parse_browser_runtime_options(std::array{token}),
                    mmltk::frameworks::reflection::ParseError);
  }
  for (const std::string_view value : {"--gdrcopy=true", "--gdrcopy=1"})
    CHECK(parse_browser_runtime_options(std::array{value}).source_transfer ==
          SourceTransfer::GdrCopy);
  for (const std::string_view value : {"--gdrcopy=false", "--gdrcopy=0"})
    CHECK(parse_browser_runtime_options(std::array{value}).source_transfer == SourceTransfer::H2d);
  CHECK(parse_browser_runtime_options(
            std::array<std::string_view, 1>{"--source-transfer=dma-required"})
            .source_transfer == SourceTransfer::DmaRequired);
  CHECK_THROWS(parse_browser_runtime_options(
      std::array<std::string_view, 2>{"--gdrcopy", "--source-transfer=auto"}));
  const std::array<std::string_view, 1> removed{"--h2d-dataloader"};
  CHECK_THROWS(mmltk::entrypoints::desktop::parse_browser_runtime_options(removed));
  const std::array<std::string_view, 2> invalid{"--numa-node", "-2"};
  CHECK_THROWS(mmltk::entrypoints::desktop::parse_browser_runtime_options(invalid));
}

TEST_CASE("ordinary shell and native presentation configuration disable acceptance perturbation") {
  const shell::ApplicationShellConfig shell_configuration;
  const mmltk::controller::PresentationNativeConfiguration native_configuration;
  CHECK_FALSE(shell_configuration.pending_supersession_acceptance);
  CHECK_FALSE(native_configuration.pending_supersession_acceptance);
  CHECK_FALSE(shell_configuration.completion_acceptance);
  CHECK_FALSE(native_configuration.completion_acceptance);
}

TEST_CASE("desktop scoped options retain public spellings help and emission order") {
  namespace desktop = mmltk::entrypoints::desktop;
  namespace reflection = mmltk::frameworks::reflection;
  const auto configuration = desktop::parse_browser_runtime_options(
      std::array<std::string_view, 3>{"--gpu=2", "--numa-node=3", "--gdrcopy"});
  std::vector<std::string> emitted;
  reflection::emit(emitted, configuration, desktop::kBrowserExecutionOptions);
  CHECK((emitted == std::vector<std::string>{"--device-id", "2", "--numa-node", "3",
                                             "--source-transfer", "gdr-copy"}));
  CHECK(reflection::help("desktop [options]", "Desktop", desktop::kBrowserExecutionOptions) ==
        "Desktop\nUsage: desktop [options]\nExecution"
        "\n  --device-id, --gpu  CUDA-visible visual device"
        "\n  --numa-node  GPU-local NUMA node (-1 selects automatic locality)"
        "\n  --source-transfer, --gdrcopy  Compiled inputs (Auto, DmaRequired, H2d, GdrCopy)");
  for (const std::string_view spelling :
       {"--cuda-device-index", "--no-numa-node", "--h2d-dataloader"}) {
    CHECK_THROWS(desktop::parse_browser_runtime_options(std::array{spelling}));
  }
}
