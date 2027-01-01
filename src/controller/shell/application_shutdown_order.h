#pragma once
#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <meta>
#include "controller/browser/schema/system_members.h"
#include "controller/application_systems.h"

namespace mmltk::controller::shell {
/// Order worker stops, joins and terminal checks exactly once per composition member outside the
/// separate settings and presentation barriers.
inline constexpr std::array kWorkerShutdownOrder{
  ^^ApplicationSystems::live,        ^^ApplicationSystems::upscale,
  ^^ApplicationSystems::annotation,  ^^ApplicationSystems::explore,
  ^^ApplicationSystems::predict,     ^^ApplicationSystems::export_system,
  ^^ApplicationSystems::validation,  ^^ApplicationSystems::training,
  ^^ApplicationSystems::model,       ^^ApplicationSystems::dataset,
  ^^ApplicationSystems::file_dialog,
};
static_assert(
    [] consteval {
      std::size_t workers = 0;
      for (auto member : browser::application_system_members<ApplicationSystems>) {
        const bool worker = member != (^^ApplicationSystems::settings) &&
                            member != (^^ApplicationSystems::presentation);
        if (std::ranges::count(kWorkerShutdownOrder, member) != (worker ? 1 : 0))
          return false;
        if (worker)
          ++workers;
      }
      return workers == kWorkerShutdownOrder.size();
    }(),
    "each worker must have exactly one shutdown position");

/// Visit installed workers in shutdown order and require a nonthrowing terminal query on visual
/// producers.
template <class Visit>
void visit_shutdown_workers(const ApplicationSystems& systems, Visit visit) noexcept {
  template for (constexpr auto member : kWorkerShutdownOrder) {
    /// Resolve the typed worker and its pointer from the current shutdown position.
    using Cell = browser::ReflectedSystem<ApplicationSystems, member>;
    if constexpr (Cell::produces_visual_source) {
      static_assert(
          requires(const typename Cell::type& producer) {
            { producer.stopped() } noexcept -> std::same_as<bool>;
          }, "visual producers must expose their terminal state after shutdown");
    }
    visit.template operator()<Cell>(*(systems.*Cell::pointer));
  }
}
}  // namespace mmltk::controller::shell
