#pragma once
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/compiled/compiled_migration.h"
#include "backend/data/compiler/compile_output_options.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/data/mask_run.h"
#include "backend/imaging/resample/image_resize.h"
#include "common/io/file_memory.h"
#include "common/io/staging_directory.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mmltk::frameworks::gpu {
class DeviceDmaPool;
}

namespace mmltk::backend::data::testsupport {
// A repeated observer wakes one waiting test on its first matching update.
// Retire callbacks and their workers before destroying the signal.
class CompileNotice final {
  std::atomic_flag seen_{};
  std::promise<void> first_;

public:
  void notify();

  [[nodiscard]] bool seen() const noexcept { return seen_.test(); }

  void wait(std::string_view name, std::chrono::milliseconds timeout = std::chrono::seconds{2});
};

[[nodiscard]] mmltk::common::io::FileHandle create_compiled_fixture_file(
    const std::filesystem::path&, const FileHeader&, std::span<const std::byte> catalog = {});

// Scoped destination authority for physical tests only. Production readers
// still require independent endpoint enrollment and CUDA qualification.
class PhysicalTargets final {
public:
  PhysicalTargets(bool raw, const std::filesystem::path& root);
  [[nodiscard]] std::filesystem::path publish(const std::filesystem::path& legacy,
                                              const std::filesystem::path& directory) const;
  CompileOutputOptions layout{.format = CompileFormat::Tensor13};

private:
  std::vector<std::unique_ptr<common::io::StagingDirectory>> fixtures;
};

// Qualify the complete published source before a physical consumer chooses a GPU.
[[nodiscard]] frameworks::gpu::DeviceDmaPool& qualified_dma_pool(const CompiledDataset&);

struct FixtureSpec {
  std::string root_dir;
  std::string split = "train";
  int width = 65;
  int height = 65;
  int num_images = 20;
  int first_class_id = 1;
  int background_images = 10;
  bool pixel_evidence = false;
};

std::string dataset_dir(const FixtureSpec& spec);
std::string compiled_dir(const FixtureSpec& spec);
std::string compiled_bin_path(const FixtureSpec& spec);
// Three classes (COCO person, two-joint marker, no-joint object) plus background.
void create_keypoint_dataset(const FixtureSpec& spec);
void create_synthetic_dataset(const FixtureSpec& spec);
[[nodiscard]] CompilerConfig compiler_config(const FixtureSpec& spec);
[[nodiscard]] CompileOutputOptions single_tensor_volume(const std::filesystem::path&);
[[nodiscard]] std::array<CompiledSplitSource, 2> copied_train_val(
    const std::filesystem::path& train, const std::filesystem::path& validation);
// Two mixed-label person images in each of two nine-image Tensor13 splits.
[[nodiscard]] std::filesystem::path projection_source(const std::filesystem::path& root);
[[nodiscard]] CompilerConfig tensor_compiler_config(const FixtureSpec&,
                                                    const std::filesystem::path& volume);
void compile_existing_fixture(const FixtureSpec& spec);

struct CocoFixtureImage {
  std::uint64_t id;
  std::filesystem::path path;
};

// Compile source-order images against their original COCO categories, masks and optional joints.
[[nodiscard]] CompiledDataset compile_coco_fixture(const FixtureSpec&,
                                                   const std::filesystem::path& annotations,
                                                   std::span<const CocoFixtureImage> images,
                                                   bool keypoints);
void create_compiled_fixture(const FixtureSpec& spec, bool keypoints);
[[nodiscard]] CompiledDataset compile_fixture_source(const FixtureSpec& spec);
[[nodiscard]] std::vector<RLEPair> alternating_mask_runs(std::size_t count);
void replace_synthetic_image(const FixtureSpec& spec, int image_index, int width, int height);
std::vector<float> expected_nchw_stub(const std::string& path, int width, int height);
// Retained compiler algorithm: RGB8 resize, then the public planar converter.
std::vector<float> expected_resized_rgb(std::span<const std::uint8_t> rgb, std::uint32_t width,
                                        std::uint32_t height, std::uint32_t target_width,
                                        std::uint32_t target_height,
                                        mmltk::backend::imaging::resample::ImageResizeMode mode,
                                        bool perceptual);
void assert_image_matches(const float* actual, const std::vector<float>& expected);
}  // namespace mmltk::backend::data::testsupport
