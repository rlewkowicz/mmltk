#include "detail/image_upscaler_cuda.h"
#include "detail/image_upscaler_request_tile.h"
#include "shiftlut/shiftlut_onnx_ops.h"
#include "shiftlut_reference.h"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cuda_runtime_api.h>
#include <onnx/onnx_pb.h>
#include <onnxruntime_cxx_api.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
namespace onnx = mmltk_onnx;

class DeviceBuffer final {
public:
  explicit DeviceBuffer(std::size_t bytes) { MMLTK_REQUIRE_CUDA(cudaMalloc(&data_, bytes)); }

  ~DeviceBuffer() {
    if (cudaFree(data_) != cudaSuccess)
      std::terminate();
  }

  DeviceBuffer(const DeviceBuffer&) = delete;
  DeviceBuffer& operator=(const DeviceBuffer&) = delete;

  template <typename T>
  T* as() noexcept {
    return static_cast<T*>(data_);
  }

private:
  void* data_ = nullptr;
};

class Stream final {
public:
  Stream() { MMLTK_REQUIRE_CUDA(cudaStreamCreateWithFlags(&stream_, cudaStreamNonBlocking)); }

  ~Stream() {
    if (cudaStreamSynchronize(stream_) != cudaSuccess || cudaStreamDestroy(stream_) != cudaSuccess)
      std::terminate();
  }

  cudaStream_t get() const noexcept { return stream_; }

private:
  cudaStream_t stream_ = nullptr;
};

struct CaptureObservation final {
  mmltk::testsupport::TestGate::Receipt gate;
  std::size_t calls = 0;
  std::size_t captures = 0;
};

class CaptureIdentityKernel final {
public:
  explicit CaptureIdentityKernel(CaptureObservation& observation) : observation_(observation) {}

  OrtStatusPtr ComputeV2(OrtKernelContext* raw) noexcept {
    try {
      Ort::KernelContext context{raw};
      const auto stream = static_cast<cudaStream_t>(context.GetGPUComputeStream());
      cudaStreamCaptureStatus capture{};
      auto status = cudaStreamIsCapturing(stream, &capture);
      if (status != cudaSuccess)
        return Ort::GetApi().CreateStatus(ORT_RUNTIME_EXCEPTION, cudaGetErrorString(status));
      ++observation_.calls;
      if (capture == cudaStreamCaptureStatusActive) {
        ++observation_.captures;
        observation_.gate.ArriveAndWait();
      }
      const auto input = context.GetInput(0);
      constexpr std::int64_t shape[]{1};
      auto output = context.GetOutput(0, shape, 1);
      status = cudaMemcpyAsync(output.GetTensorMutableData<float>(), input.GetTensorData<float>(),
                               sizeof(float), cudaMemcpyDeviceToDevice, stream);
      return status == cudaSuccess
                 ? nullptr
                 : Ort::GetApi().CreateStatus(ORT_RUNTIME_EXCEPTION, cudaGetErrorString(status));
    } catch (const std::exception& error) {
      return Ort::GetApi().CreateStatus(ORT_RUNTIME_EXCEPTION, error.what());
    } catch (...) {
      return Ort::GetApi().CreateStatus(ORT_RUNTIME_EXCEPTION, "capture fixture failed");
    }
  }

private:
  CaptureObservation& observation_;
};

struct CaptureIdentityOperator final
    : Ort::CustomOpBase<CaptureIdentityOperator, CaptureIdentityKernel, true> {
  explicit CaptureIdentityOperator(CaptureObservation& observation) : observation_(observation) {}

  const char* GetName() const noexcept { return "CaptureIdentity"; }

  const char* GetExecutionProviderType() const noexcept { return "CUDAExecutionProvider"; }

  std::size_t GetInputTypeCount() const noexcept { return 1; }

  std::size_t GetOutputTypeCount() const noexcept { return 1; }

  ONNXTensorElementDataType GetInputType(std::size_t) const noexcept {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }

  ONNXTensorElementDataType GetOutputType(std::size_t) const noexcept {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }

  OrtStatusPtr CreateKernelV2(const OrtApi& api, const OrtKernelInfo*,
                              void** result) const noexcept {
    try {
      *result = new CaptureIdentityKernel(observation_);
      return nullptr;
    } catch (const std::exception& error) {
      return api.CreateStatus(ORT_RUNTIME_EXCEPTION, error.what());
    }
  }

private:
  CaptureObservation& observation_;
};

int reflected(int coordinate, int extent) {
  if (extent == 1)
    return 0;
  const int period = (extent - 1) * 2;
  coordinate = (coordinate % period + period) % period;
  return coordinate < extent ? coordinate : period - coordinate;
}

std::vector<std::uint8_t> oracle(const char* kind, std::uint32_t width, std::uint32_t height,
                                 int pattern, std::size_t bytes) {
  const auto path = std::filesystem::path(MMLTK_TEST_SOURCE_ROOT) /
                    "build/validation/atlas-viewer-residency/shiftlut" /
                    (std::string(kind) + "_" + std::to_string(width) + "_" +
                     std::to_string(height) + "_" + std::to_string(pattern) + ".rgba");
  INFO("Independent upstream oracle required: "
       << path << "; run ./mmltk --export-shiftlut --source ../ShiftLUT --verify-only");
  REQUIRE(std::filesystem::is_regular_file(path));
  REQUIRE(std::filesystem::file_size(path) == bytes);
  std::vector<std::uint8_t> result(bytes);
  std::ifstream input(path, std::ios::binary);
  REQUIRE(static_cast<bool>(
      input.read(reinterpret_cast<char*>(result.data()), static_cast<std::streamsize>(bytes))));
  return result;
}
}  // namespace

TEST_CASE("ONNX graph capture permits independent worker allocation and retains replay",
          "[upscale_gpu][capture]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable");
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  mmltk::testsupport::TestGate capture{"ONNX CUDA provider capture"};
  CaptureObservation observation{capture.receipt()};
  CaptureIdentityOperator operation{observation};
  Ort::CustomOpDomain domain{"mmltk.test"};
  domain.Add(&operation);
  Ort::Env environment{ORT_LOGGING_LEVEL_ERROR, "capture_concurrency"};
  DeviceBuffer input(sizeof(float));
  DeviceBuffer output(sizeof(float));
  Stream stream;
  const float expected = 1.25F;
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(input.as<void>(), &expected, sizeof(expected),
                                     cudaMemcpyHostToDevice, stream.get()));
  Ort::SessionOptions options;
  options.SetIntraOpNumThreads(1);
  options.SetInterOpNumThreads(1);
  options.Add(domain);
  Ort::CUDAProviderOptions cuda_options;
  cuda_options.Update(
      std::unordered_map<std::string, std::string>{{"device_id", "0"}, {"enable_cuda_graph", "1"}});
  cuda_options.UpdateWithValue("user_compute_stream", stream.get());
  options.AppendExecutionProvider_CUDA_V2(*cuda_options);
  onnx::ModelProto model;
  model.set_ir_version(8);
  auto* opset = model.add_opset_import();
  opset->set_domain("mmltk.test");
  opset->set_version(1);
  auto* graph = model.mutable_graph();
  graph->set_name("capture_concurrency");
  for (const auto& [name, value] :
       {std::pair{"input", graph->add_input()}, std::pair{"output", graph->add_output()}}) {
    value->set_name(name);
    auto* tensor = value->mutable_type()->mutable_tensor_type();
    tensor->set_elem_type(onnx::TensorProto::FLOAT);
    tensor->mutable_shape()->add_dim()->set_dim_value(1);
  }
  auto* node = graph->add_node();
  node->set_domain("mmltk.test");
  node->set_op_type("CaptureIdentity");
  node->add_input("input");
  node->add_output("output");
  const auto bytes = model.SerializeAsString();
  Ort::Session session{environment, bytes.data(), bytes.size(), options};
  constexpr std::int64_t shape[]{1};
  Ort::MemoryInfo memory{"Cuda", OrtArenaAllocator, 0, OrtMemTypeDefault};
  auto input_value = Ort::Value::CreateTensor<float>(memory, input.as<float>(), 1, shape, 1);
  auto output_value = Ort::Value::CreateTensor<float>(memory, output.as<float>(), 1, shape, 1);
  Ort::IoBinding binding{session};
  binding.BindInput("input", input_value);
  binding.BindOutput("output", output_value);
  const auto release = [](void* address) {
    CHECK(cudaFree(address) == cudaSuccess);
  };
  std::unique_ptr<void, decltype(release)> independent{nullptr, release};
  auto inference = mmltk::testsupport::launch_async([&] {
    const auto selected = cudaSetDevice(0);
    if (selected != cudaSuccess)
      throw std::runtime_error(cudaGetErrorString(selected));
    Ort::RunOptions run;
    for (int iteration = 0; iteration < 3; ++iteration)
      session.Run(run, binding);
    const auto captured_calls = observation.calls;
    for (int iteration = 0; iteration < 3; ++iteration)
      session.Run(run, binding);
    return std::pair{captured_calls, observation.calls};
  });
  const auto settle_capture = release_on_exit(capture);
  REQUIRE(capture.WaitEntered(std::chrono::seconds{10}));
  void* allocation = nullptr;
  const auto allocation_status = cudaMalloc(&allocation, 64U);
  independent.reset(allocation);
  static_cast<void>(cudaGetLastError());
  capture.Release();
  CHECK(allocation_status == cudaSuccess);
  const auto calls = mmltk::testsupport::await_test_future(inference, "captured ONNX inference",
                                                           std::chrono::seconds{10});
  CHECK(observation.captures == 1U);
  CHECK(calls.first == calls.second);
  float actual = 0.0F;
  MMLTK_REQUIRE_CUDA(
      cudaMemcpy(&actual, output.as<void>(), sizeof(actual), cudaMemcpyDeviceToHost));
  CHECK(actual == expected);
}

// CLEANUP-OFF: Test admission, context reporting and a namespace alias only; CUDA setup is shared by select_cuda_test_device.
TEST_CASE("Direct neural tile preparation preserves FP32 lookup decisions and pitched crop borders",
          "[upscale_gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable");
  const auto device = mmltk::testsupport::select_cuda_test_device(0);
  INFO(device);
  namespace tiles = mmltk::backend::imaging::upscale::image_upscaler_cuda;
  // CLEANUP-ON
  const mmltk::backend::imaging::upscale::ImageUpscalerRequest crop{
    .crop_x = 13, .crop_y = 9, .crop_width = 193, .crop_height = 195};
  const auto ordered = tiles::request_tiles(crop, 32U);
  constexpr std::array expected_tiles{tiles::Tile{0, 0, 192, 192}, tiles::Tile{192, 0, 1, 192},
                                      tiles::Tile{0, 192, 192, 3}, tiles::Tile{192, 192, 1, 3}};
  REQUIRE(ordered.size() == expected_tiles.size());
  std::size_t ordinal = 0;
  for (const auto tile : ordered) {
    const auto& reference = expected_tiles[ordinal++];
    CHECK(tile.origin_x == reference.origin_x);
    CHECK(tile.origin_y == reference.origin_y);
    CHECK(tile.core_width == reference.core_width);
    CHECK(tile.core_height == reference.core_height);
  }
  CHECK(tiles::request_tiles(crop, 16U).size() == 1U);
  CHECK(tiles::request_tiles({}, 32U).empty());
  CHECK_THROWS_AS(tiles::request_tiles(crop, 128U), std::invalid_argument);
  // CLEANUP-IGNORE: Geometry generators exercise independent NIS sharpening and LUT conversion cases; the Boolean axes have different meanings.
  const auto width = GENERATE(1U, 3U, 19U, 257U);
  const auto height = GENERATE(1U, 5U);
  const bool lut = GENERATE(false, true);
  const std::size_t pitch = width * 4U + 37U;
  std::vector<std::uint8_t> source(pitch * height, 0xD7);
  for (std::uint32_t y = 0; y < height; ++y)
    for (std::uint32_t x = 0; x < width; ++x)
      for (std::uint32_t c = 0; c < 4; ++c)
        source[y * pitch + x * 4 + c] = static_cast<std::uint8_t>((y * 97 + x * 13 + c * 71) % 256);
  DeviceBuffer device_source(source.size());
  DeviceBuffer device_tile(3U * 256U * 256U * sizeof(float));
  DeviceBuffer device_reference(3U * width * height * sizeof(float));
  Stream stream;
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(device_source.as<void>(), source.data(), source.size(),
                                     cudaMemcpyHostToDevice, stream.get()));
  mmltk::backend::imaging::upscale::tests::normalize_reference(
      device_source.as<std::uint8_t>(), pitch, width, height, device_reference.as<float>(),
      stream.get());
  const std::uint32_t halo = lut ? 32U : 16U;
  const std::uint32_t crop_x = width > 1 ? 1U : 0U;
  const auto crop_width = width - crop_x;
  const bool crop_top = GENERATE(false, true);
  const std::uint32_t crop_y = crop_top && height > 1U ? 1U : 0U;
  const auto crop_height = height - crop_y;
  const auto origin = crop_width > 192 ? 192U : 0U;
  const tiles::Tile tile{.origin_x = origin,
                         .origin_y = 0,
                         .core_width = std::min(192U, crop_width - origin),
                         .core_height = crop_height};
  tiles::prepare_tile({reinterpret_cast<CUdeviceptr>(device_source.as<std::uint8_t>()),
                       {.width = width, .height = height, .pitch_bytes = pitch}},
                      crop_x, crop_y, crop_width, crop_height, tile, lut, halo,
                      device_tile.as<float>(), stream.get());
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
  std::vector<float> actual(3U * 256U * 256U);
  MMLTK_REQUIRE_CUDA(cudaMemcpy(actual.data(), device_tile.as<void>(),
                                actual.size() * sizeof(float), cudaMemcpyDeviceToHost));
  using Format = mmltk::frameworks::gpu::ImageFormat;
  for (const auto format : {Format::Rgb8, Format::Bgr8, Format::PlanarRgb, Format::PlanarBgr}) {
    const auto plane =
        format == Format::PlanarRgb || format == Format::PlanarBgr ? pitch * height : 0U;
    std::vector<std::uint8_t> encoded(2 * plane + pitch * height, 0xBC);
    for (unsigned y = 0; y < height; ++y)
      for (unsigned x = 0; x < width; ++x)
        for (unsigned c = 0; c < 3; ++c) {
          const auto index = format == Format::Bgr8 || format == Format::PlanarBgr ? 2U - c : c;
          encoded[y * pitch + (plane ? x + plane * index : 3 * x + index)] =
              source[y * pitch + x * 4 + c];
        }
    DeviceBuffer typed(encoded.size());
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(typed.as<void>(), encoded.data(), encoded.size(),
                                       cudaMemcpyHostToDevice, stream.get()));
    tiles::prepare_tile({reinterpret_cast<CUdeviceptr>(typed.as<void>()),
                         {.format = format,
                          .width = width,
                          .height = height,
                          .pitch_bytes = pitch,
                          .plane_bytes = plane,
                          .available_bytes = encoded.size()}},
                        crop_x, crop_y, crop_width, crop_height, tile, lut, halo,
                        device_tile.as<float>(), stream.get());
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    std::vector<float> compared(actual.size());
    MMLTK_REQUIRE_CUDA(cudaMemcpy(compared.data(), device_tile.as<void>(),
                                  compared.size() * sizeof(float), cudaMemcpyDeviceToHost));
    const auto mismatch = std::mismatch(compared.begin(), compared.end(), actual.begin());
    if (mismatch.first != compared.end()) {
      const auto index = std::distance(compared.begin(), mismatch.first);
      CAPTURE(width, height, lut, crop_top, format, index, *mismatch.first, *mismatch.second);
      FAIL("typed source tile differs from the RGBA tile");
    }
  }
  std::vector<float> reference(static_cast<std::size_t>(3U) * width * height);
  MMLTK_REQUIRE_CUDA(cudaMemcpy(reference.data(), device_reference.as<void>(),
                                reference.size() * sizeof(float), cudaMemcpyDeviceToHost));
  constexpr std::array means{0.485F, 0.456F, 0.406F};
  constexpr std::array deviations{0.229F, 0.224F, 0.225F};
  for (std::size_t index = 0; index < actual.size(); ++index) {
    const auto channel = index / (256U * 256U);
    const auto x =
        reflected(static_cast<int>(tile.origin_x + index % 256U) - static_cast<int>(halo),
                  static_cast<int>(crop_width)) +
        static_cast<int>(crop_x);
    const auto y = reflected(static_cast<int>(index / 256U % 256U) - static_cast<int>(halo),
                             static_cast<int>(crop_height)) +
                   static_cast<int>(crop_y);
    const float byte =
        source[static_cast<std::size_t>(y) * pitch + static_cast<std::size_t>(x) * 4 + channel];
    const float normalized = std::fma(byte, 1.0F / 255.0F, -means[channel]) / deviations[channel];
    REQUIRE(std::bit_cast<std::uint32_t>(normalized) ==
            std::bit_cast<std::uint32_t>(
                reference[channel * width * height + static_cast<std::size_t>(y) * width +
                          static_cast<std::size_t>(x)]));
    const float expected =
        std::clamp(std::fma(normalized, deviations[channel], means[channel]), 0.0F, 1.0F) *
        (lut ? 255.0F : 1.0F);
    REQUIRE(std::bit_cast<std::uint32_t>(actual[index]) == std::bit_cast<std::uint32_t>(expected));
    REQUIRE(std::floor(actual[index] / 4.0F) == std::floor(expected / 4.0F));
  }
  std::vector<std::uint8_t> unchanged(source.size());
  MMLTK_REQUIRE_CUDA(cudaMemcpy(unchanged.data(), device_source.as<void>(), unchanged.size(),
                                cudaMemcpyDeviceToHost));
  CHECK(unchanged == source);
}

TEST_CASE("Direct tile stitching preserves rounding ties alpha seams and pitched guard bytes",
          "[upscale_gpu]") {
  // CLEANUP-IGNORE: CUDA admission and selected-device diagnostics precede independent tile-stitching and ShiftLUT replay oracles.
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable");
  const auto device = mmltk::testsupport::select_cuda_test_device(0);
  INFO(device);
  namespace tiles = mmltk::backend::imaging::upscale::image_upscaler_cuda;
  const bool lut = GENERATE(false, true);
  const auto width = GENERATE(1U, 3U, 19U, 196U, 257U, 1028U);
  const auto height = GENERATE(1U, 5U, 12U, 20U);
  const std::uint32_t source_width = (width + 3U) / 4U;
  const std::uint32_t source_height = (height + 3U) / 4U;
  const std::size_t pitch = width * 4U + 23U;
  constexpr std::size_t tile_plane = 1024U * 1024U;
  std::vector<float> model(3U * tile_plane);
  for (std::size_t index = 0; index < model.size(); ++index) {
    const float value = static_cast<float>(index % 515) * 0.5F - 1.0F;
    model[index] = lut ? value : value / 255.0F;
  }
  std::vector<std::uint8_t> result(pitch * height + 61, 0xA9);
  DeviceBuffer input(model.size() * sizeof(float));
  DeviceBuffer target(result.size());
  Stream stream;
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(input.as<void>(), model.data(), model.size() * sizeof(float),
                                     cudaMemcpyHostToDevice, stream.get()));
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(target.as<void>(), result.data(), result.size(),
                                     cudaMemcpyHostToDevice, stream.get()));
  std::vector<tiles::Tile> layout;
  for (std::uint32_t x = 0U; x < source_width; x += 47U)
    layout.push_back({.origin_x = x,
                      .origin_y = 0U,
                      .core_width = std::min(47U, source_width - x),
                      .core_height = source_height});
  const auto halo = lut ? 32U : 16U;
  for (const auto tile : layout)
    tiles::stitch_tile(input.as<float>(), tile, lut, halo, target.as<std::uint8_t>(), pitch, width,
                       height, stream.get());
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
  MMLTK_REQUIRE_CUDA(
      cudaMemcpy(result.data(), target.as<void>(), result.size(), cudaMemcpyDeviceToHost));
  for (const auto tile : layout) {
    for (std::uint32_t y = 0; y < tile.core_height * 4; ++y) {
      for (std::uint32_t x = 0; x < tile.core_width * 4; ++x) {
        if (y >= height || tile.origin_x * 4U + x >= width)
          continue;
        const auto destination = static_cast<std::size_t>(y) * pitch + (tile.origin_x * 4 + x) * 4;
        for (std::size_t c = 0; c < 3; ++c) {
          const auto value = model[c * tile_plane + (y + halo * 4) * 1024 + x + halo * 4];
          const auto expected = static_cast<std::uint8_t>(std::nearbyint(
              std::clamp(value * (lut ? 1.0F / 255.0F : 1.0F), 0.0F, 1.0F) * 255.0F));
          REQUIRE(result[destination + c] == expected);
        }
        REQUIRE(result[destination + 3] == 255);
      }
    }
  }
  for (std::size_t y = 0; y < height; ++y)
    for (std::size_t byte = width * 4; byte < pitch; ++byte)
      REQUIRE(result[y * pitch + byte] == 0xA9);
  for (std::size_t byte = pitch * height; byte < result.size(); ++byte)
    REQUIRE(result[byte] == 0xA9);
}

// CLEANUP-IGNORE: CUDA admission and selected-device diagnostics precede independent tile-stitching and ShiftLUT replay oracles.
TEST_CASE(
    "Resident ShiftLUT tiled RGBA matches independent upstream oracles across graph replay and "
    "capacity changes",
    "[upscale_gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable");
  const auto device = mmltk::testsupport::select_cuda_test_device(0);
  INFO(device);
  namespace tiles = mmltk::backend::imaging::upscale::image_upscaler_cuda;
  namespace lut = mmltk::backend::imaging::upscale::shiftlut;
  const bool graph = GENERATE(false, true);
  Stream stream;
  std::uint64_t allocation_count = 0;
  lut::Operators operators{0, &allocation_count};
  Ort::Env environment{ORT_LOGGING_LEVEL_ERROR, "shiftlut_equivalence"};
  Ort::SessionOptions options;
  lut::configure_verification_session(operators, options, 0, graph, stream.get());
  const auto model = std::filesystem::path(MMLTK_TEST_SOURCE_ROOT) /
                     "src/backend/imaging/upscale/assets/ShiftLUT_fp32.onnx";
  // Explicitly destroy all ORT bindings/session before the physical owner.
  {
    Ort::Session session{environment, model.c_str(), options};
    DeviceBuffer input(3U * 256U * 256U * sizeof(float));
    DeviceBuffer output(3U * 1024U * 1024U * sizeof(float));
    DeviceBuffer source((197U * 4U + 31U) * 193U);
    DeviceBuffer target((197U * 16U + 47U) * 193U * 4U);
    constexpr std::array<std::int64_t, 4> input_shape{1, 3, 256, 256},
        output_shape{1, 3, 1024, 1024};
    Ort::MemoryInfo memory{"Cuda", OrtArenaAllocator, 0, OrtMemTypeDefault};
    auto input_value = Ort::Value::CreateTensor<float>(memory, input.as<float>(), 3U * 256U * 256U,
                                                       input_shape.data(), input_shape.size());
    auto output_value = Ort::Value::CreateTensor<float>(
        memory, output.as<float>(), 3U * 1024U * 1024U, output_shape.data(), output_shape.size());
    // CLEANUP-IGNORE: The LUT oracle binds the externally visible model inputs and outputs directly so generator binding mistakes remain observable.
    Ort::IoBinding binding{session};
    binding.BindInput("image", input_value);
    binding.BindOutput("upscaled", output_value);
    Ort::RunOptions run;
    REQUIRE(allocation_count == 1U);
    for (const auto geometry :
         std::array<std::array<std::uint32_t, 2>, 4>{{{1, 1}, {5, 3}, {197, 193}, {5, 3}}}) {
      const auto width = geometry[0], height = geometry[1];
      const std::size_t source_pitch = width * 4U + 31U, target_pitch = width * 16U + 47U;
      for (int pattern = 0; pattern < 2; ++pattern) {
        const auto pixels = oracle("source", width, height, pattern, width * height * 4U);
        const auto expected = oracle("expected", width, height, pattern, width * height * 64U);
        MMLTK_REQUIRE_CUDA(cudaMemcpy2DAsync(source.as<void>(), source_pitch, pixels.data(),
                                             width * 4U, width * 4U, height, cudaMemcpyHostToDevice,
                                             stream.get()));
        MMLTK_REQUIRE_CUDA(
            cudaMemsetAsync(target.as<void>(), 0xB7, target_pitch * height * 4U, stream.get()));
        for (std::uint32_t y = 0; y < height; y += 192U) {
          for (std::uint32_t x = 0; x < width; x += 192U) {
            const tiles::Tile tile{.origin_x = x,
                                   .origin_y = y,
                                   .core_width = std::min(192U, width - x),
                                   .core_height = std::min(192U, height - y)};
            tiles::prepare_tile({reinterpret_cast<CUdeviceptr>(source.as<std::uint8_t>()),
                                 {.width = width, .height = height, .pitch_bytes = source_pitch}},
                                0, 0, width, height, tile, true, 32U, input.as<float>(),
                                stream.get());
            session.Run(run, binding);
            tiles::stitch_tile(output.as<float>(), tile, true, 32U, target.as<std::uint8_t>(),
                               target_pitch, width * 4U, height * 4U, stream.get());
          }
        }
        MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
        CHECK(allocation_count == 1U);
        std::vector<std::uint8_t> actual(target_pitch * height * 4U);
        MMLTK_REQUIRE_CUDA(
            cudaMemcpy(actual.data(), target.as<void>(), actual.size(), cudaMemcpyDeviceToHost));
        for (std::size_t y = 0; y < height * 4U; ++y) {
          REQUIRE(std::equal(expected.begin() + static_cast<std::ptrdiff_t>(y * width * 16U),
                             expected.begin() + static_cast<std::ptrdiff_t>((y + 1) * width * 16U),
                             actual.begin() + static_cast<std::ptrdiff_t>(y * target_pitch)));
          for (std::size_t byte = width * 16U; byte < target_pitch; ++byte)
            REQUIRE(actual[y * target_pitch + byte] == 0xB7);
        }
      }
    }
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
  }
  REQUIRE(operators.Release() == cudaSuccess);
}

TEST_CASE("ShiftLUT allocation evidence is scoped to an opted-in operator",
          "[upscale_gpu][probe]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable");
  namespace lut = mmltk::backend::imaging::upscale::shiftlut;
  Stream stream;
  Ort::Env environment{ORT_LOGGING_LEVEL_ERROR, "shiftlut_allocation_evidence"};
  const auto model = std::filesystem::path(MMLTK_TEST_SOURCE_ROOT) /
                     "src/backend/imaging/upscale/assets/ShiftLUT_fp32.onnx";
  std::uint64_t allocations = 0;
  lut::Operators observed{0, &allocations};
  lut::Operators ordinary;
  for (auto* operators : {&observed, &ordinary, &observed}) {
    Ort::SessionOptions options;
    lut::configure_verification_session(*operators, options, 0, false, stream.get());
    {
      Ort::Session session{environment, model.c_str(), options};
      CHECK(allocations == 1U);
    }
  }
  REQUIRE(observed.Release() == cudaSuccess);
  REQUIRE(ordinary.Release() == cudaSuccess);
}
