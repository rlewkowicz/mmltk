#pragma once
#include <cstddef>

namespace mmltk::backend::ml::runtime {
/// Return the shared scalar widths for runtime and analysis types, distinguishing boolean from
/// unsigned byte and returning zero for unknown values.
template <class Element>
[[nodiscard]] constexpr std::size_t element_width(Element type) noexcept {
  switch (type) {
    case Element::Float16:
      return 2;
    case Element::Float32:
    case Element::Int32:
      return 4;
    case Element::Int64:
      return 8;
    default:
      if constexpr (requires { Element::Bool; })
        return type == Element::Bool;
      else
        return type == Element::Uint8;
  }
}
}  // namespace mmltk::backend::ml::runtime
