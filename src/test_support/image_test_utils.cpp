#include "src/test_support/image_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <vector>
namespace mmltk::testsupport {
void append_bytes(void* context, void* data, const int size) {
 auto& output = *static_cast<std::vector<std::uint8_t>*>(context);
 const auto* begin = static_cast<const std::uint8_t*>(data);
 output.insert(output.end(), begin, begin + size);
}
RgbaTestImage read_rgba_image(const std::filesystem::path& path) {
 RgbaTestImage result;
 int channels = 0;
 result.pixels.reset(stbi_load(path.c_str(), &result.width, &result.height, &channels, 4));
 REQUIRE(result.pixels);
 return result;
}
}  // namespace mmltk::testsupport
