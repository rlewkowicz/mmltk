#pragma once
#include <cstdint>
#include <format>
#include <iterator>
#include <string>
#include <string_view>

namespace mmltk::backend::imaging {
inline constexpr std::string_view kMaskRleEncoding = "row_major_start_length";

inline void append_mask_rle_run(std::string& encoded, std::uint64_t start, std::uint64_t length) {
 if (!encoded.empty()) encoded.push_back(' ');
 std::format_to(std::back_inserter(encoded), "{}:{}", start, length);
}
}  // namespace mmltk::backend::imaging
