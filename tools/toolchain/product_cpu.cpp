#include "product_cpu.h"
import std;
import mmltk.tools.cpp_digest;
import mmltk.tools.cpp_support;

namespace mmltk::tools {
namespace {
/// Select the product architecture from the host environment.
constexpr std::string_view target_variable = "MMLTK_CPU_TARGET";
}  // namespace

ProductCpu::ProductCpu() : target_(env(target_variable, "x86-64-v3")), identity_(target_) {
  if (target_ == "x86-64-v3")
    return;
  if (target_ != "native")
    throw ToolError("MMLTK_CPU_TARGET must be x86-64-v3 or native");
  tune_ = target_;
  // Native compiler switches have the same spelling on every machine. Include
  // every visible core's feature set, without volatile clocks or processor IDs.
  std::set<std::string> features;
  bool has_flags = false;
  for (const auto& line : lines(read_text("/proc/cpuinfo"))) {
    const auto colon = line.find(':');
    if (colon == std::string::npos)
      continue;
    const auto key = trim(std::string_view(line).substr(0, colon));
    if (key != "vendor_id" && key != "cpu family" && key != "model" && key != "stepping" &&
        key != "microcode" && key != "flags")
      continue;
    const auto value = trim(std::string_view(line).substr(colon + 1));
    if (key == "flags" && !value.empty())
      has_flags = true;
    features.insert(key + "=" + value);
  }
  if (!has_flags)
    throw ToolError("native CPU target requires x86 feature flags in /proc/cpuinfo");
  Sha256 digest;
  for (const auto& field : features)
    digest.field(field);
  identity_ += "-" + digest.finish();
}

ProductCpu::Bindings ProductCpu::bindings() const {
  return {
    {{target_variable, target_}, {"MMLTK_CPU_TUNE", tune_}, {"MMLTK_CPU_IDENTITY", identity_}}};
}

ProductCpu ProductCpu::from_image() {
  ProductCpu cpu;
  for (const auto& [name, value] : cpu.bindings())
    if (env(name) != value)
      throw ToolError("development image CPU target does not match this host");
  return cpu;
}

CompilerCache ProductCpu::cache_paths(const std::filesystem::path& root) const {
  const auto cargo = root / "cargo";
  const auto compilation = target_ == "native" ? root / identity_ : root;
  const auto ccache = compilation / "ccache";
  const auto firefox = compilation / "firefox";
  return {
    .home = root / "container-home",
    .tools = root / "cmake/tools",
    .cargo = cargo,
    .cargo_home = cargo / "home",
    .cargo_target = cargo / "target/browser-app",
    .mozbuild = root / "firefox/mozbuild",
    .compilation = compilation,
    .cmake = compilation / "cmake",
    .ccache = ccache,
    .ccache_tmp = ccache / "tmp",
    .firefox = firefox,
    .firefox_obj = firefox / "obj-minimal-opt",
    .sccache = firefox / "sccache",
  };
}
}  // namespace mmltk::tools
