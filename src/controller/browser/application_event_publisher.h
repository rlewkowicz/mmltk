#pragma once
#include <concepts>
#include <functional>
#include <type_traits>
#include <utility>
#include <variant>
#include "application_materializer.h"
#include "schema/application_schema.h"
#include "schema/system_members.h"
#include "client_record.h"
#include "visual_control_delivery.h"
#include "controller/contracts/visual_source.h"
#include "controller/presentation/visual/visual_system_types.h"

namespace mmltk::controller {
struct ApplicationSystems;
}  // namespace mmltk::controller

namespace mmltk::controller::browser {
/// Translate one system member's typed events into visual source notifications and published
/// browser records.
template <auto Member, class Composition = ApplicationSystems>
class ApplicationEventPublisher final {
public:
  /// Resolve the source system and its visual capabilities from the composition member.
  using system_cell = ApplicationSystemCell<Composition, Member>;
  /// Consume an owned browser event after projection.
  using Sink = std::function<void(SystemEvent)>;
  /// Report a lost essential event when direct delivery fails.
  using ContinuitySink = std::function<void()>;
  /// Notify presentation of the source identity whose frame or state may have changed.
  using SourceSink = std::function<void(PresentationSourceIdentity)>;

  /// Borrow the event sink and optional delivery queue. Keep both alive for all invocations and
  /// queued work.
  ApplicationEventPublisher(Sink& sink, ContinuitySink continuity, SourceSink source = {},
                            VisualControlDelivery* delivery = nullptr)
      : sink_(sink),
        continuity_(std::move(continuity)),
        source_(std::move(source)),
        delivery_(delivery) {}

  /// Visit an owned event, notify applicable visual readers and route published variants. Essential
  /// failures trigger continuity handling.
  template <class Variant>
  void operator()(Variant event) const noexcept {
    std::visit(
        [this]<class Event>(Event& value) noexcept {
          const auto generation =
              application_event_is_published<Event> && delivery_ ? delivery_->peer() : 0U;
          if constexpr (system_cell::produces_visual_source) {
            /// Identify the source and snapshot type used to recognize visual updates.
            using Projection = typename system_cell::type::visual_source;
            if constexpr (
                std::same_as<Event, VisualSourceChanged> ||
                requires {
                  requires std::same_as<
                      std::remove_cvref_t<decltype(value.snapshot)>,
                      ApplicationLogicalResultT<typename Projection::snapshot_type>>;
                } ||
                requires {
                  requires std::same_as<std::remove_cvref_t<decltype(value.frame)>, VisualFrame>;
                }) {
              try {
                if (source_)
                  source_(Projection::identity);
              } catch (...) {
              }
            }
          }
          if constexpr (application_event_is_published<Event>) {
            /// Select the delivery class governing telemetry admission and essential event loss.
            using Descriptor = ApplicationEventDescriptor<Composition, Member, Event>;
            try {
              if (!sink_)
                return;
              if (delivery_) {
                if constexpr (requires { Event::control_interval_ns; })
                  if (!delivery_->ObserveTelemetry(Event::control_interval_ns))
                    return;
                if (!generation)
                  return;
                delivery_->Submit(generation, Descriptor::delivery,
                                  [delivery = delivery_, generation, event = std::move(value)] {
                                    delivery->PublishEvent(
                                        generation,
                                        encode_system_event<Member, Event, Composition>(event));
                                  });
              } else
                sink_(encode_system_event<Member, Event, Composition>(value));
            } catch (...) {
              if constexpr (event_is_essential(Descriptor::delivery)) {
                try {
                  if (delivery_)
                    delivery_->LoseContinuity(generation);
                  else if (continuity_)
                    continuity_();
                } catch (...) {
                }
              }
            }
          }
        },
        event);
  }

private:
  /// Borrow the direct destination whose presence also enables queued delivery.
  Sink& sink_;
  /// Owned fallback callback for essential failures without a delivery queue.
  ContinuitySink continuity_;
  /// Optional presentation notification independent of browser event publication.
  SourceSink source_;
  /// Borrow the peer-aware queue or leave null for direct synchronous publication.
  VisualControlDelivery* delivery_;
};
}  // namespace mmltk::controller::browser
