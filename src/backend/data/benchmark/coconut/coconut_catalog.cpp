#include "detail/coconut_catalog.h"
#include "pch_std.h"

namespace mmltk::backend::data::benchmark_internal {
namespace {
/// Describes one pinned annotation file within a release repository.
struct ReleaseFile {
  /// Borrows the repository-relative path used to construct its download URL.
  const char* path;
  /// Records the expected artifact length in bytes.
  std::uint64_t bytes;
  /// Borrows the expected SHA-256 digest for download verification.
  const char* digest;
};

/// Builds an edition descriptor and download catalog from a pinned repository revision, expected
/// row count and file list.
CoconutReleaseComponent release(CoconutEdition edition, std::string_view repository,
                                std::string_view revision, std::uint64_t rows,
                                std::initializer_list<ReleaseFile> files) {
  CoconutReleaseComponent result{edition, repository, revision, rows, {}};
  result.annotations.reserve(files.size());
  const auto base = "https://huggingface.co/datasets/xdeng77/" + std::string(repository) +
                    "/resolve/" + std::string(revision) + "/";
  for (const auto& file : files) {
    auto name = std::filesystem::path(file.path).filename().string();
    result.annotations.push_back({"coconut-" + std::string(repository) + "-" + name,
                                  base + file.path, std::move(name), file.bytes, file.digest,
                                  BenchmarkDatasetSource::kCoconut});
  }
  return result;
}
}  // namespace

std::span<const CoconutReleaseComponent> coconut_release_catalog() {
  static const std::array components{
    release(CoconutEdition::Small, "coconut_s", "c1042175f261f49d9675cc6bc68e595683a4f924", 118200U,
            {{"data/train-00000-of-00002.parquet", 407672938U,
              "cf24194bf3444d0fc2283e0887b7a404681dbc38b2e36545e8a3bf54b705ad68"},
             {"data/train-00001-of-00002.parquet", 409576152U,
              "5168e05340c81f4d690df6bc4f4fd77337a45f2b090c739116be52ea5b2b599b"}}),
    release(CoconutEdition::Base, "coconut_b", "f9180881fc6cb441a5d7deeba59a3e929387ee41", 241602U,
            {{"data/train-00000-of-00004.parquet", 417218921U,
              "cfddd65e62ffeafe32229a43f06c475facfb039d2107be02b380134cb4be38ae"},
             {"data/train-00001-of-00004.parquet", 417769003U,
              "dc2b2620aa21cf5e65aad124cbc340c6497ddbb3df4d52d9aaea6a8ba045b5b0"},
             {"data/train-00002-of-00004.parquet", 400871427U,
              "da7a7d97b0673f40f5a8beccab1c83fa5775d75896f2b64c109090f159074290"},
             {"data/train-00003-of-00004.parquet", 405293848U,
              "77795dd8a8f2b356f45be708bb161d9a24aa74d11ef8ef93cacc958c4b4ae8ec"}}),
    release(CoconutEdition::RelabeledValidation, "relabeled_coco_val",
            "f41d331a4f6e906579bf13c9e379d84e273a23f7", 5000U,
            {{"data/train-00000-of-00001.parquet", 32911960U,
              "c789a84761f6f7c94ad893ae014fc60f816876afa2177c745a230fb9baf4d109"}}),
    release(CoconutEdition::Large, "coconut_large", "ce8605783330498d380d2ef2e52fcbe5194419b3", 0U,
            {{"panoptic_object365.tar", 1081620480U,
              "dbe35c1fdc82e1b42482c4cfb127b1c3dfe2ce2b2fe19300507cb0258e4a4a61"},
             {"panseg_object365_train_v2.json", 269109522U,
              "a1fa2f5791a02ae49c76eb854c5cbc32e8397278f8d37031ad11e6a1a832ed90"}}),
    release(CoconutEdition::XLarge, "coconut_xlarge", "2f9c829748bc52b186b4ae180a9917fcdd7840ab",
            0U,
            {{"coconuts_xlarge.tar", 3186698240U,
              "eee06af317b733e779fb656462a9213dcb9526d7a2d1dd7fdef470bfb3a0dcbc"}}),
    release(CoconutEdition::ObjectsValidation, "coconut_val",
            "e41441b35b54a7db685cec2d284bbd9102b5a00b", 0U,
            {{"coconut_val.json", 98286577U,
              "bdec55c675c8cc25741d772f3b8143c01cd4c5f223274d4800346293ae3d2ec9"},
             {"coconut_val.tar", 262789120U,
              "c38d687dd89fac616148ad0ebc7bb7c206fa36c9f883f909f05510f458d963b4"}})};
  return components;
}

const CoconutReleaseComponent& coconut_release_component(CoconutEdition edition) {
  for (const auto& component : coconut_release_catalog())
    if (component.edition == edition)
      return component;
  throw std::invalid_argument("unknown COCONut edition");
}

const CatalogArtifact& coconut_unlabeled_images_artifact() {
  static const CatalogArtifact artifact{"coco-unlabeled2017",
                                        "http://images.cocodataset.org/zips/unlabeled2017.zip",
                                        "unlabeled2017.zip", 20126613414ULL, ""};
  return artifact;
}

const CatalogArtifact& coconut_validation_images_artifact() {
  static const CatalogArtifact artifact{
    "coconut-objects365-validation-images",
    "https://drive.usercontent.google.com/"
    "download?id=1-wzLtddJucBVBJ67ailLrfMNmLGFag4i&export=download&confirm=t",
    "object365_val_images.tar",
    5084467200ULL,
    "",
    BenchmarkDatasetSource::kObjects365V1};
  return artifact;
}

std::span<const unsigned> coconut_objects_training_shards(CoconutEdition edition) {
  static constexpr std::array large{32U, 35U, 40U, 50U};
  static constexpr std::array xlarge{17U, 23U, 25U, 28U, 38U, 42U, 44U};
  if (edition == CoconutEdition::Large)
    return large;
  if (edition == CoconutEdition::XLarge)
    return xlarge;
  throw std::invalid_argument("COCONut edition has no Objects365 training patches");
}

std::string_view coconut_namespace_name(CoconutImageNamespace source) {
  switch (source) {
    case CoconutImageNamespace::CocoTrain:
      return "coco-train2017";
    case CoconutImageNamespace::CocoUnlabeled:
      return "coco-unlabeled2017";
    case CoconutImageNamespace::CocoValidation:
      return "coco-val2017";
    case CoconutImageNamespace::Objects365V1:
      return "objects365-v1";
    case CoconutImageNamespace::Objects365V2:
      return "objects365-v2";
  }
  throw std::invalid_argument("invalid COCONut image namespace");
}
}  // namespace mmltk::backend::data::benchmark_internal
