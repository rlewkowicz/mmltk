#pragma once
#include <iosfwd>
#include <string>

namespace mmltk::controller::browser {
/// Write Rust bindings for the reflected application surface and return the matching protocol
/// marker. Propagate schema and symbol conflicts.
[[nodiscard]] std::string emit_application_bindings(std::ostream& output);
}  // namespace mmltk::controller::browser
