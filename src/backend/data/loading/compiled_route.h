#pragma once
#include <cstdint>
#include <string>
#include "data_loading_options.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::data {
/// Record one compiled reader's admission decision until that reader retires.
struct CompiledRoute final {
  /// Identify the CUDA device assigned to the reader.
  int device{};
  /// Identify the distributed participant issuing these reads.
  std::uint32_t rank{};
  /// Retain the requested source transfer policy.
  SourceTransfer selected{};
  /// Record the route that passed admission.
  SourceTransfer actual{};
  /// Distinguish a raw partition source from file storage.
  bool raw{};
  /// Explain the route choice within the bounded diagnostic text field.
  MMLTK_MAX_BYTES(512U) std::string reason;
  /// Compare assignment, requested and effective route, storage kind and reason.
  bool operator==(const CompiledRoute&) const = default;
};
MMLTK_REFLECT_FIELDS(CompiledRoute)
}  // namespace mmltk::backend::data
