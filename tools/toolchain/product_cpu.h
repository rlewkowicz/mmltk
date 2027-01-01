#pragma once
#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace mmltk::tools {
/// Separate reusable tool caches from architecture-specific compilation outputs.
struct CompilerCache {
  /// Provide persistent home storage for containerized build tools.
  std::filesystem::path home;
  /// Locate the standalone tools graph shared across product targets.
  std::filesystem::path tools;
  /// Group the Rust package cache and frontend outputs.
  std::filesystem::path cargo;
  /// Store Cargo registry and dependency state.
  std::filesystem::path cargo_home;
  /// Locate browser application Rust build products.
  std::filesystem::path cargo_target;
  /// Preserve Firefox bootstrap state independently of CPU-specific object files.
  std::filesystem::path mozbuild;
  /// Root compiler outputs under the selected processor identity when required.
  std::filesystem::path compilation;
  /// Group product CMake graphs for the chosen CPU.
  std::filesystem::path cmake;
  /// Store reusable native compiler cache entries.
  std::filesystem::path ccache;
  /// Isolate temporary native compiler cache writes.
  std::filesystem::path ccache_tmp;
  /// Group architecture-sensitive Firefox compilation state.
  std::filesystem::path firefox;
  /// Locate Firefox objects for the optimized browser build.
  std::filesystem::path firefox_obj;
  /// Hold Firefox compiler cache entries under the selected CPU identity.
  std::filesystem::path sccache;
};

/// Bind product compilation settings to reusable cache and image identities.
class ProductCpu {
public:
  /// Select portable or native compilation and fingerprint required host features.
  ProductCpu();
  /// Require the image’s CPU bindings to match the current host selection.
  static ProductCpu from_image();

  /// Borrow the architecture value passed to the compiler.
  const std::string& target() const { return target_; }

  /// Borrow the cache identity including host features for native builds.
  const std::string& identity() const { return identity_; }

  /// Borrow the processor tuning value for compilation.
  const std::string& tune() const { return tune_; }

  /// Pair target, tuning and identity variable names with borrowed values.
  using Bindings = std::array<std::pair<std::string_view, std::string_view>, 3>;
  /// Return environment bindings whose values depend on this object’s lifetime.
  Bindings bindings() const;
  /// Derive reusable and target-specific cache paths without creating directories.
  CompilerCache cache_paths(const std::filesystem::path& root) const;

private:
  /// Store the requested instruction set target.
  std::string target_;
  /// Distinguish native builds by a digest of visible CPU characteristics.
  std::string identity_;
  /// Use generic tuning by default and native tuning for host-specific builds.
  std::string tune_ = "generic";
};
}  // namespace mmltk::tools
