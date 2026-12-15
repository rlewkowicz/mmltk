module;
#include <nlohmann/json.hpp>
export module mmltk.tools.diagnose_gpu_dma;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.gpu_dma_package;

export int mmltk_tool_diagnose_gpu_dma(int argc, char** argv) {
 using namespace mmltk::tools;
 try {
  if (argc != 3) throw ToolError("expected operation and checkout", 2);
  const auto action = dma::parse(argv[1]);
  if (action == dma::Action::qualify) throw ToolError("qualification requires the wrapper fixture", 2);
  std::cout << dma::request(action, argv[2]).dump() << '\n';
  return 0;
 } catch (const std::exception& error) {
  std::cerr << "GPU DMA: " << error.what() << '\n';
  return 1;
 }
}
