#pragma once

namespace mmltk::controller::contracts {
/// Smallest permitted brush radius in pixels.
inline constexpr int kMinAnnotationBrushRadius = 1;
/// Largest brush radius accepted by annotation input.
inline constexpr int kMaxAnnotationBrushRadius = 128;
/// Initial brush radius in pixels before user adjustment.
inline constexpr int kDefaultAnnotationBrushRadius = 12;
/// Smallest cleanup neighborhood radius in pixels.
inline constexpr int kMinAnnotationMaskCleanupRadius = 1;
/// Largest permitted mask cleanup radius in pixels.
inline constexpr int kMaxAnnotationMaskCleanupRadius = 32;
/// Initial pixel radius used for mask cleanup.
inline constexpr int kDefaultAnnotationMaskCleanupRadius = 2;
}  // namespace mmltk::controller::contracts
