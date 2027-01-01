#include "compact_mask_read.h"
#include "mask_pack_cuda_abi.h"
#include "common/math/checked_arithmetic.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <algorithm>
#include <bit>
#include <span>
#include <stdexcept>
#include <string>

namespace mmltk::backend::imaging::raster::detail {
CompactMaskRead::CompactMaskRead(assist::Canvas target) : target_(target) {
  const auto pixels = common::math::checked_multiply(target.width, target.height,
                                                     "Compact mask exceeds 32-bit run offsets");
  const auto r = target.content;
  if (!r.width || !r.height || r.width > target.width || r.height > target.height ||
      r.x > target.width - r.width || r.y > target.height - r.height)
    throw std::invalid_argument("Compact mask content lies outside its target");
  word_capacity_ = pixels / 32U + (pixels % 32U != 0);
}

std::size_t CompactMaskRead::bytes() const noexcept {
  static_assert(sizeof(unsigned) % alignof(MaskWord) == 0 &&
                alignof(unsigned) >= alignof(MaskWord));
  return sizeof(unsigned) + word_capacity_ * sizeof(MaskWord);
}

std::vector<data::RLEPair> CompactMaskRead::Read(assist::Candidate mask, unsigned source_width,
                                                 unsigned source_height, cudaStream_t native,
                                                 std::function_ref<void()> wait, void* device,
                                                 void* pinned, std::size_t maximum_runs,
                                                 const char* owner) const {
  /// Propagate failures while packing and transferring occupied mask words.
  using frameworks::gpu::ensure_cuda_ok;
  auto* count = static_cast<unsigned*>(device);
  auto* words = reinterpret_cast<MaskWord*>(count + 1);
  auto* host_count = static_cast<unsigned*>(pinned);
  auto* host_words = reinterpret_cast<MaskWord*>(host_count + 1);
  ensure_cuda_ok(cudaMemsetAsync(count, 0, sizeof(*count), native),
                 "reset occupied mask word count");
  ensure_cuda_ok(
      pack_occupied_mask_words(mask, source_width, source_height, target_, count, words, native),
      "pack occupied mask words");
  ensure_cuda_ok(cudaMemcpyAsync(host_count, count, sizeof(*count), cudaMemcpyDeviceToHost, native),
                 "read occupied mask word count");
  wait();
  if (*host_count > word_capacity_)
    throw std::runtime_error(std::string(owner) + " mask count exceeds canvas");
  if (!*host_count)
    return {};
  const std::span occupied(host_words, *host_count);
  ensure_cuda_ok(cudaMemcpyAsync(occupied.data(), words, occupied.size_bytes(),
                                 cudaMemcpyDeviceToHost, native),
                 "read occupied mask words");
  wait();
  std::ranges::sort(occupied, {}, &MaskWord::offset);
  std::vector<data::RLEPair> runs;
  for (const auto word : occupied) {
    auto bits = word.bits;
    while (bits) {
      const unsigned begin = std::countr_zero(bits), length = std::countr_one(bits >> begin);
      const auto start = word.offset + begin;
      if (!runs.empty() && runs.back().start + runs.back().length == start)
        runs.back().length += length;
      else {
        if (runs.size() == maximum_runs)
          throw std::length_error(std::string(owner) + " mask run capacity exceeded");
        runs.push_back({start, length});
      }
      bits = begin + length == 32 ? 0U : bits & (~0U << (begin + length));
    }
  }
  return runs;
}
}  // namespace mmltk::backend::imaging::raster::detail
