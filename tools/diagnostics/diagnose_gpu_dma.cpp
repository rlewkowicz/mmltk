module;
#include "common/system/pcie_path.h"
#include <nlohmann/json.hpp>
/// Expose DMA package requests and read-only PCIe path observations.
export module mmltk.tools.diagnose_gpu_dma;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.gpu_dma_package;
import mmltk.tools.capture_host_policy;

/// Print package or device observations. Reject active qualification because it requires the
/// wrapper fixture.
export int mmltk_tool_diagnose_gpu_dma(int argc, char** argv) {
  /// Resolve package policy and capture prerequisites through the native tool owners.
  using namespace mmltk::tools;
  try {
    if (argc == 2 && std::string_view(argv[1]) == "capture-prerequisite") {
      std::cout << capture_rt::capture_prerequisite().dump() << '\n';
      return 0;
    }
    if (argc == 4 && std::string_view(argv[1]) == "peer-path") {
      const auto path = mmltk::common::system::negotiated_pcie_path(argv[2], argv[3]);
      json hops = json::array();
      for (const auto& hop : path.hops)
        hops.push_back({{"pci", hop.pci},
                        {"generation", hop.generation},
                        {"width", hop.width},
                        {"gt_s", hop.rate_gt},
                        {"one_way_B_s", hop.bytes_per_second}});
      std::cout << json{{"scope", "read-only snapshot, no traffic qualification"},
                        {"hops", hops},
                        {"one_way_B_s", path.bottleneck},
                        {"target_B_s", path.target()}}
                       .dump()
                << '\n';
      return 0;
    }
    if (argc != 3)
      throw ToolError("expected operation and checkout", 2);
    const auto action = dma::parse(argv[1]);
    if (action == dma::Action::qualify)
      throw ToolError("qualification requires the wrapper fixture", 2);
    std::cout << dma::request(action, argv[2]).dump() << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "GPU DMA: " << error.what() << '\n';
    return 1;
  }
}
