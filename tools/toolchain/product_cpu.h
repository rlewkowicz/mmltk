#pragma once
#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
namespace mmltk::tools {
struct CompilerCache {
 std::filesystem::path home, tools, cargo, cargo_home, cargo_target, mozbuild;
 std::filesystem::path compilation, cmake, ccache, ccache_tmp, firefox, firefox_obj, sccache;
};
class ProductCpu {
public:
 ProductCpu();
 static ProductCpu from_image();
 const std::string& target() const { return target_; }
 const std::string& identity() const { return identity_; }
 const std::string& tune() const { return tune_; }
 using Bindings = std::array<std::pair<std::string_view, std::string_view>, 3>;
 Bindings bindings() const;
 CompilerCache cache_paths(const std::filesystem::path& root) const;

private:
 std::string target_, identity_, tune_ = "generic";
};
}  // namespace mmltk::tools
