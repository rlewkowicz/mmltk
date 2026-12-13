#pragma once
#include <concepts>
#include <cstdint>
#include <functional>
#include <type_traits>
#include <utility>
#include <variant>
#include "src/controller/browser/application_materializer.h"
#include "src/controller/browser/visual_control_delivery.h"
#include "src/controller/contracts/application_systems.h"
#include "src/controller/presentation/visual_system_types.h"
namespace mmltk::controller::browser {
template <auto Member, class Composition = ApplicationSystems>
class ApplicationEventPublisher final {
public:
 using Sink = std::function<void(SystemEvent)>;
 using ContinuitySink = std::function<void()>;
 using SourceSink = std::function<void(PresentationSourceIdentity)>;
 ApplicationEventPublisher(Sink& sink, ContinuitySink continuity, SourceSink source = {}, VisualControlDelivery* delivery = nullptr)
     : sink_(sink), continuity_(std::move(continuity)), source_(std::move(source)), delivery_(delivery) {}
 template <class Variant>
 void operator()(Variant event) const noexcept {
  std::visit([this]<class Event>(Event& value) noexcept {
   const auto generation = [&]() -> std::uint64_t {
    if constexpr (application_schema_detail::annotation_count<^^Event, contracts::reflection::Event>() != 0U)
     if (delivery_) return delivery_->peer();
    return 0U;
   }();
   using System = std::remove_pointer_t<std::remove_cvref_t<decltype(std::declval<Composition>().*Member)>>;
   if constexpr (requires { typename System::visual_source; }) {
    using Projection = typename System::visual_source;
    if constexpr (std::same_as<Event, VisualSourceChanged> || requires {
                   requires std::same_as<std::remove_cvref_t<decltype(value.snapshot)>, ApplicationLogicalResultT<typename Projection::snapshot_type>>;
                  } || requires { requires std::same_as<std::remove_cvref_t<decltype(value.frame)>, VisualFrame>; }) {
     try {
      if (source_) source_(Projection::identity);
     } catch (...) {}
    }
   }
   if constexpr (application_schema_detail::annotation_count<^^Event, contracts::reflection::Event>() != 0U) {
    using Descriptor = ApplicationEventDescriptor<Composition, Member, Event>;
    try {
     if (!sink_) return;
     if (delivery_) {
      if constexpr (requires { Event::control_interval_ns; })
       if (!delivery_->ObserveTelemetry(Event::control_interval_ns)) return;
      if (!generation) return;
      delivery_->Submit(generation, [delivery = delivery_, generation, event = std::move(value)] {
       if constexpr (Descriptor::delivery == contracts::reflection::EventDelivery::Transient) {
        try {
         delivery->PublishEvent(generation, encode_system_event<Member, Event, Composition>(event));
        } catch (...) {}
       } else {
        delivery->PublishEvent(generation, encode_system_event<Member, Event, Composition>(event));
       }
      }, Descriptor::delivery != contracts::reflection::EventDelivery::Transient);
     } else
      sink_(encode_system_event<Member, Event, Composition>(value));
    } catch (...) {
     if constexpr (Descriptor::delivery != contracts::reflection::EventDelivery::Transient) {
      try {
       if (delivery_)
        delivery_->LoseContinuity(generation);
       else if (continuity_)
        continuity_();
      } catch (...) {}
     }
    }
   }
  }, event);
 }

private:
 Sink& sink_;
 ContinuitySink continuity_;
 SourceSink source_;
 VisualControlDelivery* delivery_;
};
}  // namespace mmltk::controller::browser
