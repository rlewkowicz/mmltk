#pragma once
#include <cstdint>
#include <string>
#include "src/backend/data/loading/data_loading_options.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::data {
// Copied at admission and retired with the issuing reader.
struct CompiledRoute final {
 int device{};
 std::uint32_t rank{};
 SourceTransfer selected{}, actual{};
 bool raw{};
 MMLTK_MAX_BYTES(512U) std::string reason;
 bool operator==(const CompiledRoute&) const = default;
};
MMLTK_REFLECT_FIELDS(CompiledRoute)
}  // namespace mmltk::backend::data
