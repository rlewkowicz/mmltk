#pragma once
#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <stop_token>
#include <string>
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::common::system {
/// Operations shared by the DMA package driver and setup helper, with application requests limited
/// by session policy. The application uses the mounted host root and its own build identity.
enum class DmaAction : std::uint8_t {
  /// Inspect enrolled host state or report the local package candidate before enrollment.
  status,
  /// Check package selection and stock recovery readiness without installing a kernel.
  preflight,
  /// Build the candidate DMA package in the driver, outside the helper exchange.
  build,
  /// Register a reviewed package digest and optional application identity through the privileged
  /// installer.
  enroll,
  /// Request a read-only inspection with additional host verification.
  check,
  /// Stage the enrolled package as a separate boot entry.
  install,
  /// Request verification of the running DMA trial. The standalone driver routes this spelling to
  /// its GPU memory tests.
  verify,
  /// Arm the installed DMA entry for a subsequent boot without rebooting the host.
  activate,
  /// Select stock recovery and revoke live receipts without unloading a running driver.
  restore,
  /// Report an authorized fixture outcome to the helper. The standalone command runs the GPU memory
  /// suite directly.
  qualify,
  /// Submit stable physical capture evidence for an enrolled application session.
  capture
};
MMLTK_REFLECT_ENUM(DmaAction)

/// Inputs and synchronous callbacks for one request to the host DMA setup helper.
struct DmaSetupExchange {
  /// Requested operation, checked against the caller's session type and required evidence
  /// callbacks.
  DmaAction action;
  /// Expected enrolled manifest digest, or empty to use the currently enrolled identity.
  std::string package;
  /// Nonempty presentation identity selects the application's mounted host paths and restricted
  /// action set.
  std::string session;
  /// Application package selection echoed by the helper as part of the request identity.
  std::string selection;
  /// Cancellation token that shuts down the helper socket to interrupt the exchange.
  std::stop_token stop{};
  /// Optional callback invoked after authorization and before acknowledging permission to proceed.
  std::function<void()> authorized{};
  /// Qualification callback returning zero for success, 124 for timeout and any other status for
  /// failure.
  std::function<int()> fixture{};
  /// Supply identical nonempty JSON evidence of at most 16384 bytes on repeated calls throughout
  /// capture confirmation.
  std::function<std::string()> capture{};
};

/// The helper explicitly denied the request before a confirmed operation could proceed.
struct DmaSetupDenied final : std::runtime_error {
  /// Preserve the helper's denial reason for presentation to the caller.
  using std::runtime_error::runtime_error;
};

/// Completion could not be established after acknowledgment. Inspect durable state before retrying.
struct DmaSetupUncertain final : std::runtime_error {
  /// Carry the recovery instruction and the underlying exchange failure together.
  using std::runtime_error::runtime_error;
};

/// Exchange an identity-bound request with the privileged helper and return its reply including the
/// result object. Distinguish explicit denial from uncertain completion.
[[nodiscard]] nlohmann::json transact_dma_setup(const DmaSetupExchange&);
}  // namespace mmltk::common::system
