#pragma once

namespace mmltk::backend::models::rfdetr::testsupport {
enum class CheckpointEnvelope {
  Legacy,
  Raw,
  Lightning,
  CompiledLightning,
  Collision,
  RawStateDict
};
}  // namespace mmltk::backend::models::rfdetr::testsupport
