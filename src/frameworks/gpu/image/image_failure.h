#pragma once
#include "common/types/exception_message.h"
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>

namespace mmltk::frameworks::gpu {
// Failures form an ordered tree: the initiating failure is primary, and
// subsequent settlement/retirement failures are secondary. Leaves retain the
// original exception objects, rather than only their diagnostic strings.
/// Retain initiating and subsequent image failures as an ordered exception tree.
class ImageFailure : public std::runtime_error {
public:
  /// Preserve both exception objects and derive the message from the first available cause.
  ImageFailure(std::exception_ptr primary, std::exception_ptr secondary = {})
      : std::runtime_error(std::string(mmltk::common::types::exception_message(
            primary ? primary : secondary, kFallback, kFallback))),
        primary_(std::move(primary)),
        secondary_(std::move(secondary)) {}

  /// Borrow the original initiating exception pointer.
  [[nodiscard]] const std::exception_ptr& primary() const noexcept { return primary_; }

  /// Borrow the later failure, if any, observed while settling the operation.
  [[nodiscard]] const std::exception_ptr& secondary() const noexcept { return secondary_; }

private:
  /// Diagnostic for a missing or nonstandard failure message.
  static constexpr auto kFallback = "image stream completion boundary was not established";
  /// Original exception preserved for typed inspection.
  std::exception_ptr primary_;
  /// Additional exception from a subsequent operation or teardown.
  std::exception_ptr secondary_;
};

/// Mark failures that include an image stream execution error.
class ImageStreamExecutionFailure : public ImageFailure {
public:
  /// Preserve the ordered causes while identifying execution failure.
  using ImageFailure::ImageFailure;
};

/// Find the original matching exception, searching primary branches first and returning empty if
/// absent.
template <class Failure>
[[nodiscard]] std::exception_ptr find_image_failure(const std::exception_ptr& failure) noexcept {
  try {
    if (failure)
      std::rethrow_exception(failure);
  } catch (const Failure&) {
    return failure;
  } catch (const ImageFailure& aggregate) {
    if (auto primary = find_image_failure<Failure>(aggregate.primary()))
      return primary;
    return find_image_failure<Failure>(aggregate.secondary());
  } catch (...) {
    return {};
  }
  return {};
}

/// Recognize an execution failure anywhere in the ordered failure tree.
[[nodiscard]] inline bool is_image_execution_failure(const std::exception_ptr& failure) noexcept {
  return static_cast<bool>(find_image_failure<ImageStreamExecutionFailure>(failure));
}

/// Join distinct causes in order, preserving execution classification and omitting empty or
/// identical exceptions.
[[nodiscard]] inline std::exception_ptr combine_image_failures(
    std::exception_ptr primary, std::exception_ptr secondary) noexcept {
  if (!primary)
    return secondary;
  if (!secondary || secondary == primary)
    return primary;
  try {
    if (is_image_execution_failure(primary) || is_image_execution_failure(secondary))
      throw ImageStreamExecutionFailure(std::move(primary), std::move(secondary));
    throw ImageFailure(std::move(primary), std::move(secondary));
  } catch (...) {
    return std::current_exception();
  }
}
}  // namespace mmltk::frameworks::gpu
