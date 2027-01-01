#pragma once
#include <string>
#include <string_view>
// Native reflected declarations, compiled independently of the Python bridge.
/// Serialize presets, encoder assets and class capacities from native declarations.
[[nodiscard]] std::string rfdetr_native_catalog_json();
/// Return bounded configuration JSON or reject an unknown preset or invalid group count.
[[nodiscard]] std::string rfdetr_native_configuration_json(std::string_view preset, int groups);
