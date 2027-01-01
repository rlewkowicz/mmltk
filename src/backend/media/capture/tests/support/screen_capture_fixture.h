#pragma once
#include "backend/media/capture/source_rate.h"
#include "live_review_pattern.h"
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <stdexcept>

namespace mmltk::backend::media::capture::test_support {
enum class PortalStep : unsigned {
  Create,
  Select,
  Start,
  Remote
};

class FixtureDmaUnavailable final : public std::runtime_error {
  using std::runtime_error::runtime_error;
};
enum class NeutralSignal {
  None,
  HeaderGap,
  EmptyChunk
};
enum class FixtureFormats {
  Packed,
  Incompatible,
  NegotiationOnly
};
enum class InvalidLayout {
  None,
  ShortChunk,
  ExcessOffset,
  ShortStride,
  ExcessCrop
};
enum class FourthChannel {
  Padding,
  Alpha,
  Absent
};

struct MonitorPixelLayout final {
  std::uint32_t spa_format, fourcc;
  unsigned bytes;
};

struct MonitorPattern final {
  unsigned width = 1024, height = 768, transform = 0;
  bool rgb = false, bottom_up = false;
  FourthChannel fourth = FourthChannel::Padding;
  MonitorPixelLayout layout() const;
  bool stationary = false;
  bool producing = true;
  unsigned inset = 0;
  InvalidLayout invalid = InvalidLayout::None;
  FixtureFormats offers = FixtureFormats::Packed;
  bool select_modifier{};
  bool require_non_linear_modifier{};
  // An absolute DRM render node requests an actual GPU-rendered DMA-BUF.
  std::string render_node{};
  // Large uniform cells survive preview fitting and GPU texture filtering.
  bool tiled = false;
  bool review_pattern = false;
  SourceRate rate{60000, 1001};
  bool variable_rate{};
  bool sequence_marker{};
  unsigned marker_size = 1;

  std::array<unsigned, 2> marker_position() const {
    return {width / 2 + (width > 8 ? 2U : 0U), height / 2 + (height > 8 ? 2U : 0U)};
  }

  static std::array<std::uint8_t, 3> marker_color(std::uint64_t sequence) {
    return {static_cast<std::uint8_t>(sequence), static_cast<std::uint8_t>(sequence >> 8),
            static_cast<std::uint8_t>(sequence >> 16)};
  }

  std::array<std::uint8_t, 3> pixel(unsigned x, unsigned y) const {
    const auto base = tiled ? bgr(17 * (x / 32) + 5, 13 * (y / 32) + 7) : bgr(x, y);
    return review_pattern ? review_pattern_pixel(width, height, x, y, base) : base;
  }

  static std::array<std::uint8_t, 4> rgba(unsigned x, unsigned y) {
    const auto color = bgr(x, y);
    return {color[2], color[1], color[0], 255};
  }

  static std::array<std::uint8_t, 3> bgr(unsigned x, unsigned y) {
    return {static_cast<std::uint8_t>((3 * x + y) % 251),
            static_cast<std::uint8_t>((x + 5 * y) % 241),
            static_cast<std::uint8_t>((7 * x + 3 * y) % 239)};
  }
};

struct ScreenFixtureOptions final {
  MonitorPattern pattern{};
  std::optional<PortalStep> delay{};
  std::optional<PortalStep> refuse{};
  unsigned response = 2;
  bool use_serial = true;
  std::string remote_error{};
  bool invalid_fd_index = false;
};

struct ScreenFixtureFormat final {
  unsigned spa_format{}, width{}, height{};
  // An engaged modifier selects DMA-BUF. DRM_FORMAT_MOD_INVALID denotes implicit layout.
  std::optional<std::uint64_t> modifier;
  SourceRate rate{};
  bool operator==(const ScreenFixtureFormat&) const = default;
};

struct ScreenFixtureMode final {
  ScreenFixtureFormat format;
  unsigned planes{};
  bool operator==(const ScreenFixtureMode&) const = default;
};

struct ScreenFixtureNegotiation final {
  // The final SPA callback can precede a grant or an allocation failure.
  std::optional<ScreenFixtureMode> last_format, last_granted;
  bool format_current{};
  std::uint64_t changes{};
  void finalize(ScreenFixtureFormat);
  void withdraw();
  void grant(unsigned planes);
};

struct ScreenProductionWindow final {
  struct Frame {
    std::uint64_t sequence{}, produced_ns{}, tick{};
  };

  struct Interval {
    const Frame& frame;
    const Frame& next;

    [[nodiscard]] bool ordered() const {
      return frame.produced_ns && next.sequence > frame.sequence &&
             next.sequence - frame.sequence == 1 && next.produced_ns > frame.produced_ns;
    }

    [[nodiscard]] std::uint64_t missed_ticks() const {
      return next.tick > frame.tick ? next.tick - frame.tick - 1 : 1;
    }

    [[nodiscard]] std::uint64_t period_ns() const {
      return next.produced_ns > frame.produced_ns ? next.produced_ns - frame.produced_ns : 0;
    }
  };

  // A leading sample and one subsequent tick delimit 300 complete source periods.
  std::array<Frame, 302> frames{};
  ScreenFixtureMode mode{};
  std::uint64_t mode_changes_before{}, mode_changes_after{}, allocations_before{},
      allocations_after{};

  [[nodiscard]] Interval interval(std::size_t index) const {
    return {frames.at(index), frames.at(index + 1)};
  }

  [[nodiscard]] std::uint64_t nominal_period_ns() const {
    const auto rate = mode.format.rate;
    return rate.numerator ? 1'000'000'000ULL * rate.denominator / rate.numerator : 0;
  }
};

struct ScreenFixtureObservations final {
  ScreenFixtureNegotiation negotiation{};
  std::array<unsigned, 4> calls{};
  unsigned request_closes{}, session_closes{}, monitor_selections{};
  std::uint64_t published{}, recycled{}, source_ticks{}, served_ticks{}, missed_ticks{};
  bool targeted_by_serial{}, producer_registered{};
  bool producer_streaming{};
  std::string producer_error{};
  std::uint64_t allocations{};
  unsigned format_offers{};

  const ScreenFixtureMode* active_mode() const {
    const auto& mode = negotiation.last_format;
    if (!producer_streaming || !negotiation.format_current || !mode || !mode->planes)
      return nullptr;
    const auto& format = mode->format;
    return format.spa_format && format.width && format.height && format.rate.numerator &&
                   format.rate.denominator
               ? &*mode
               : nullptr;
  }
};

std::string monitor_render_node(std::string pci_address);

class ScreenCaptureFixture final {
public:
  explicit ScreenCaptureFixture(ScreenFixtureOptions = {});
  ~ScreenCaptureFixture();
  ScreenCaptureFixture(const ScreenCaptureFixture&) = delete;
  ScreenCaptureFixture& operator=(const ScreenCaptureFixture&) = delete;
  const std::string& bus_address() const;
  ScreenFixtureObservations observations() const;
  bool wait_for(PortalStep, std::chrono::milliseconds timeout = std::chrono::seconds(5)) const;
  std::uint64_t submissions(int borrowed_fd) const;
  bool wait_for_recycle(std::chrono::milliseconds timeout = std::chrono::seconds(5)) const;
  bool wait_for_close(std::chrono::milliseconds timeout = std::chrono::seconds(5)) const;
  void begin_measurement();
  int measurement_fd() const;
  ScreenProductionWindow finish_measurement();
  void resume();
  void change(MonitorPattern);
  void remove_source();
  void set_neutral(NeutralSignal);
  bool wait_for_retirement(int fd,
                           std::chrono::milliseconds timeout = std::chrono::seconds(5)) const;
  void close_portal_session();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::capture::test_support
