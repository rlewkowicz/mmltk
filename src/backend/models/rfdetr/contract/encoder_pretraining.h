#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include "model_topology.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::models::rfdetr {
/// Specifies the source tensor dimensions expected during encoder adaptation.
struct EncoderPretrainingGeometry final {
  /// Embedding channels divisible by the attention head count.
  std::uint16_t dimension;
  /// Intermediate channel count of the encoder feedforward block.
  std::uint16_t feedforward_dimension;
  /// Parallel attention heads in each encoder block.
  std::uint8_t heads;
  /// Number of source transformer blocks.
  std::uint8_t layers;
  /// Side length of a square source patch in pixels.
  std::uint8_t patch_size;
  /// Side length of the source positional embedding grid in patches.
  std::uint8_t position_grid;
  /// Input color channels, fixed at three for catalog assets.
  std::uint8_t channels = 3U;
  /// Tokens preceding spatial positions, currently one.
  std::uint8_t prefix_tokens = 1U;
  /// Extra learned registers, absent from supported assets.
  std::uint8_t register_tokens = 0U;
  /// Whether the source state includes a masking token.
  bool mask_token = false;
  /// Compare dimensions, token counts and mask-token availability.
  constexpr bool operator==(const EncoderPretrainingGeometry&) const noexcept = default;
};
MMLTK_REFLECT_FIELDS(EncoderPretrainingGeometry)

/// Pins a pretrained encoder download and its adaptation requirements.
struct EncoderPretrainingAsset final {
  /// Native backbone receiving the pretrained parameters.
  BackboneKind backbone;
  /// Repository identifier used to construct the pinned download URL.
  std::string_view source_repository;
  /// Forty lowercase hexadecimal digits naming the source commit.
  std::string_view source_revision;
  /// Expected safetensors filename at the pinned revision.
  std::string_view filename;
  /// Immutable repository URL for obtaining these weights.
  std::string_view download_url;
  /// Expected 64-digit lowercase SHA-256 text for the download.
  std::string_view sha256;
  /// Exact expected file length in bytes.
  std::uint64_t file_bytes;
  /// Source shape contract checked before adapting parameters.
  EncoderPretrainingGeometry geometry;
  /// Positive version identifying the parameter conversion rules.
  std::uint32_t adaptation_revision = 1U;
  /// Compare complete source pins and geometry requirements.
  constexpr bool operator==(const EncoderPretrainingAsset&) const noexcept = default;
};
MMLTK_REFLECT_FIELDS(EncoderPretrainingAsset)
/// Verified source specifications covering each supported backbone once. Publisher upload revisions
/// and file metadata identify the FP32 tensors. The PE importer excludes pooling and classification
/// parameters.
inline constexpr std::array kEncoderPretrainingAssets{
  EncoderPretrainingAsset{BackboneKind::DinoV2Small,
                          "facebook/dinov2-small",
                          "150c8e7bb7cef2d30ec31b13a517af14840ee3f7",
                          "model.safetensors",
                          "https://huggingface.co/facebook/dinov2-small/resolve/"
                          "150c8e7bb7cef2d30ec31b13a517af14840ee3f7/model.safetensors",
                          "ae1e99fcefd534ed978cdeb8326f08030c96e28b7a81ffcbc98a857c84d14be1",
                          88249960U,
                          {384U, 1536U, 6U, 12U, 14U, 37U, 3U, 1U, 0U, true}},
  EncoderPretrainingAsset{BackboneKind::DinoV2Base,
                          "facebook/dinov2-base",
                          "c73891fc3a90e8fe9ffead361cec7058e0319f03",
                          "model.safetensors",
                          "https://huggingface.co/facebook/dinov2-base/resolve/"
                          "c73891fc3a90e8fe9ffead361cec7058e0319f03/model.safetensors",
                          "d73036b56966966d07975d696bde331762f37297e2f095de8cea0040c3aa0841",
                          346345912U,
                          {768U, 3072U, 12U, 12U, 14U, 37U, 3U, 1U, 0U, true}},
  EncoderPretrainingAsset{BackboneKind::PeCoreTiny,
                          "timm/vit_pe_core_tiny_patch16_384.fb",
                          "29e4ebb6cc0502b84ba432add45499f4ffa44238",
                          "model.safetensors",
                          "https://huggingface.co/timm/vit_pe_core_tiny_patch16_384.fb/resolve/"
                          "29e4ebb6cc0502b84ba432add45499f4ffa44238/model.safetensors",
                          "d97f3436c9bf0cf067d92954d868012df87b74d438d153e386a4d2295166c253",
                          24579144U,
                          {192U, 768U, 3U, 12U, 16U, 24U}},
};

/// Borrow the matching static pretraining asset or return null.
[[nodiscard]] constexpr const EncoderPretrainingAsset* find_encoder_pretraining_asset(
    const BackboneKind backbone) noexcept {
  for (const auto& asset : kEncoderPretrainingAssets)
    if (asset.backbone == backbone)
      return &asset;
  return nullptr;
}

/// Accept exactly the requested number of lowercase hexadecimal digits.
[[nodiscard]] constexpr bool encoder_pretraining_hex_valid(const std::string_view text,
                                                           const std::size_t size) noexcept {
  if (text.size() != size)
    return false;
  for (const char byte : text)
    if (!((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f')))
      return false;
  return true;
}

/// Check coverage, unique source pins, URLs and compatible encoder geometry at compile time.
[[nodiscard]] consteval bool encoder_pretraining_catalog_is_valid() {
  constexpr auto kinds = mmltk::frameworks::reflection::enum_entries<BackboneKind>();
  if (kinds.size() != kEncoderPretrainingAssets.size())
    return false;
  for (const auto kind : kinds)
    if (find_encoder_pretraining_asset(kind.value) == nullptr)
      return false;
  for (std::size_t index = 0; index < kEncoderPretrainingAssets.size(); ++index) {
    const auto& asset = kEncoderPretrainingAssets[index];
    const auto& geometry = asset.geometry;
    if (!mmltk::frameworks::reflection::enum_contains(asset.backbone) ||
        asset.source_repository.empty() ||
        !encoder_pretraining_hex_valid(asset.source_revision, 40U) ||
        !encoder_pretraining_hex_valid(asset.sha256, 64U) ||
        asset.filename != "model.safetensors" || asset.file_bytes == 0U ||
        asset.adaptation_revision == 0U ||
        asset.download_url != std::string("https://huggingface.co/") +
                                  std::string(asset.source_repository) + "/resolve/" +
                                  std::string(asset.source_revision) + "/" +
                                  std::string(asset.filename) ||
        geometry.dimension == 0U || geometry.feedforward_dimension == 0U || geometry.heads == 0U ||
        geometry.dimension % geometry.heads != 0U || geometry.layers == 0U ||
        geometry.patch_size == 0U || geometry.position_grid == 0U || geometry.channels != 3U ||
        geometry.prefix_tokens != 1U || geometry.register_tokens != 0U)
      return false;
    for (std::size_t sibling = index + 1U; sibling < kEncoderPretrainingAssets.size(); ++sibling) {
      const auto& other = kEncoderPretrainingAssets[sibling];
      if (asset.backbone == other.backbone || asset.source_repository == other.source_repository ||
          asset.download_url == other.download_url || asset.sha256 == other.sha256)
        return false;
    }
  }
  return true;
}

static_assert(encoder_pretraining_catalog_is_valid());

/// Persists the source identity and adaptation revision of a pretrained encoder.
struct EncoderPretrainingProvenance final {
  /// Source repository name copied from the selected asset.
  MMLTK_MIN_BYTES(1U) MMLTK_MAX_NAME_BYTES std::string asset_id;
  /// Exact upstream revision encoded as 40 hexadecimal characters.
  MMLTK_MIN_BYTES(40U) MMLTK_MAX_BYTES(40U) std::string source_revision;
  /// Digest of the original encoder file in lowercase hexadecimal.
  MMLTK_MIN_BYTES(64U) MMLTK_MAX_BYTES(64U) std::string sha256;
  /// Conversion rule revision used for this model’s encoder.
  MMLTK_MINIMUM(std::uint32_t, 1U) std::uint32_t adaptation_revision = 1U;
  /// Compare the stored source and conversion identities.
  bool operator==(const EncoderPretrainingProvenance&) const = default;
};
MMLTK_REFLECT_FIELDS(EncoderPretrainingProvenance)
static_assert(
    mmltk::frameworks::reflection::ingress_policies_are_valid<EncoderPretrainingProvenance>());

/// Check field bounds and lowercase hexadecimal identifiers independently of asset availability.
[[nodiscard]] inline bool encoder_pretraining_provenance_valid(
    const EncoderPretrainingProvenance& value) {
  return !mmltk::frameworks::reflection::validate_reflected_fields(value) &&
         encoder_pretraining_hex_valid(value.source_revision, 40U) &&
         encoder_pretraining_hex_valid(value.sha256, 64U);
}

/// Copy the source pins and adaptation version into independently owned metadata.
[[nodiscard]] inline EncoderPretrainingProvenance encoder_pretraining_provenance(
    const EncoderPretrainingAsset& asset) {
  return {std::string(asset.source_repository), std::string(asset.source_revision),
          std::string(asset.sha256), asset.adaptation_revision};
}
}  // namespace mmltk::backend::models::rfdetr
