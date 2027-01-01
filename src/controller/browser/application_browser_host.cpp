#include "application_browser_host.h"
#include "visual_control_delivery.h"
#include <atomic>
#include <meta>
#include <mutex>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include "application_materializer.h"
#include "controller/contracts/application_boundary.h"
#include "controller/application_systems.h"
#include "controller/contracts/integration_control.h"
#include "controller/presentation/presentation_acceptance_gate.h"
#include "controller/subsystems/explore/explore_acceptance_gate.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::controller::browser {
namespace {
/// Refer to the browser transport types shared by host callbacks and output admission.
namespace transport = mmltk::frameworks::transport;

/// Return the runtime diagnostic label for a server observation or an empty view for unknown
/// events.
[[nodiscard]] constexpr std::string_view diagnostic_name(
    const transport::BrowserServerEvent event) noexcept {
  switch (event) {
    case transport::BrowserServerEvent::Started:
      return "browser.server.started";
    case transport::BrowserServerEvent::PeerOpened:
      return "browser.server.peer_opened";
    case transport::BrowserServerEvent::PeerReplaced:
      return "browser.server.peer_replaced";
    case transport::BrowserServerEvent::PeerClosed:
      return "browser.server.peer_closed";
    case transport::BrowserServerEvent::BinaryReceived:
      return "browser.server.binary_received";
    case transport::BrowserServerEvent::InvalidMessage:
      return "browser.server.invalid_message";
    case transport::BrowserServerEvent::RecordCoalesced:
      return "browser.server.record_coalesced";
    case transport::BrowserServerEvent::StaleStateDiscarded:
      return "browser.server.stale_state_discarded";
    case transport::BrowserServerEvent::QueueHighWater:
      return "browser.server.queue_high_water";
    case transport::BrowserServerEvent::RecordEnqueued:
      return "browser.server.record_enqueued";
    case transport::BrowserServerEvent::TransientDropped:
      return "browser.server.transient_dropped";
    case transport::BrowserServerEvent::CriticalCapacityClosed:
      return "browser.server.critical_capacity_closed";
    case transport::BrowserServerEvent::WriteAccepted:
      return "browser.server.write_accepted";
    case transport::BrowserServerEvent::WriteBackpressured:
      return "browser.server.write_backpressured";
    case transport::BrowserServerEvent::WriteDrained:
      return "browser.server.write_drained";
  }
  return {};
}
}  // namespace

/// Retain protocol callback state while borrowing the server and installed application systems.
struct ApplicationBrowserHost::Impl final {
  /// Connect generation-aware visual publication and loss handling to the borrowed server.
  Impl(transport::BrowserServer& server_value,
       const services::RuntimeDiagnosticTarget diagnostics_value)
      : server(&server_value),
        diagnostics(diagnostics_value),
        visual_events([this](std::uint64_t generation,
                             SystemEvent event) { publish(std::move(event), generation); },
                      [this](std::uint64_t generation) { continuity_lost(generation); }) {}

  /// Publish the systems pointer once. Repeating the same installation succeeds and replacement
  /// fails.
  [[nodiscard]] bool install(ApplicationSystems& value) noexcept {
    ApplicationSystems* expected = nullptr;
    return systems.compare_exchange_strong(expected, &value, std::memory_order_release,
                                           std::memory_order_acquire) ||
           expected == &value;
  }

  /// Encode and submit one record with its delivery priority and optional state key. Essential
  /// failures request peer closure. A transient queue rejection is tolerated.
  [[nodiscard]] bool publish_record(const ServerRecord& record,
                                    const std::uint64_t generation = 0U) noexcept {
    const auto* event = std::get_if<SystemEvent>(&record);
    const bool essential = !event || event_is_essential(event->delivery);
    const auto record_priority = essential ? transport::BrowserRecordPriority::Critical
                                           : transport::BrowserRecordPriority::Transient;
    const auto* state =
        event && event->delivery == contracts::reflection::EventDelivery::LatestState ? event
                                                                                      : nullptr;
    const auto failed = [&]() noexcept {
      if (essential)
        continuity_lost(generation);
      return false;
    };
    try {
      wire::ByteBuffer encoded;
      const auto encoding = encode_server_record(record, encoded);
      if (!encoding) {
        diagnostics.Emit([&] {
          return services::RuntimeDiagnosticFact{
            .owner = contracts::DiagnosticOwner::BrowserRuntime,
            .event = "browser.record.encode_rejected",
            .value = static_cast<std::uint64_t>(encoding.error().code),
            .detail = static_cast<std::uint64_t>(record_priority),
          };
        });
        return failed();
      }
      diagnostics.Emit([&] {
        return services::RuntimeDiagnosticFact{
          .owner = contracts::DiagnosticOwner::BrowserRuntime,
          .event = "browser.record.serialized",
          .value = encoded.size(),
          .detail = static_cast<std::uint64_t>(record_priority)};
      });
      const auto result = server->publish(
          {
            .bytes = std::move(encoded),
            .priority = record_priority,
            .state_system = state != nullptr ? state->system_id : 0U,
            .state_event = state != nullptr ? state->event_id : 0U,
            .state_revision = state != nullptr ? state->state_revision : 0U,
          },
          generation);
      if (!essential || result == transport::BrowserRecordPush::Enqueued)
        return true;
      diagnostics.Emit([&] {
        return services::RuntimeDiagnosticFact{
          .owner = contracts::DiagnosticOwner::BrowserRuntime,
          .event = "browser.record.publish_rejected",
          .value = static_cast<std::uint64_t>(result),
          .detail = static_cast<std::uint64_t>(record_priority),
        };
      });
    } catch (...) {
      if (diagnostics.valid()) {
        const auto error = map_current_exception();
        diagnostics.Emit([&] {
          return services::RuntimeDiagnosticFact{
            .owner = contracts::DiagnosticOwner::BrowserRuntime,
            .event = "browser.record.publish_exception",
            .value = static_cast<std::uint64_t>(error.category),
            .detail = static_cast<std::uint64_t>(record_priority),
            .message = error.detail,
          };
        });
      }
    }
    return failed();
  }

  /// Start visual delivery and issue a fresh input epoch with the initial snapshots. Close the peer
  /// if bootstrap cannot be established.
  void opened() noexcept {
    try {
      auto* installed = systems.load(std::memory_order_acquire);
      if (admission.load(std::memory_order_acquire) && installed != nullptr) {
        visual_events.BeginPeer(server->output_generation());
        if (installed->presentation != nullptr)
          installed->presentation->SetApplicationPeerConnected(true);
        std::uint64_t epoch;
        {
          std::scoped_lock lock(input_mutex);
          if (input_epoch == std::numeric_limits<std::uint64_t>::max())
            throw contracts::UnavailableError("input epoch exhausted");
          epoch = ++input_epoch;
          auto bootstrap = materialize_bootstrap(*installed);
          bootstrap.input_epoch = epoch;
          (void)publish_record(std::move(bootstrap));
        }
        return;
      }
    } catch (...) {
    }
    continuity_lost();
  }

  /// Apply the bootstrapped epoch to visual input systems once worker admission opens. Lose
  /// continuity on failure.
  void activated() noexcept {
    auto* installed = systems.load(std::memory_order_acquire);
    if (!admission.load(std::memory_order_acquire) || !installed)
      return;
    std::uint64_t epoch;
    {
      std::scoped_lock lock(input_mutex);
      epoch = input_epoch;
    }
    try {
      ApplicationSchema<ApplicationSystems>::VisitVisualSources(
          [&]<class Cell, std::meta::info, class Projection>() {
            if (auto* system = installed->*Cell::pointer)
              system->SetInputPeer(epoch);
          });
    } catch (...) {
      continuity_lost();
    }
  }

  /// Decode a borrowed frame and dispatch its intent, interaction or integration receipt. Return
  /// false when the connection cannot continue.
  [[nodiscard]] bool record(const std::span<const std::byte> bytes) noexcept {
    auto* installed = systems.load(std::memory_order_acquire);
    if (!admission.load(std::memory_order_acquire) || installed == nullptr) {
      diagnostics.Emit([&] {
        return services::RuntimeDiagnosticFact{
          .owner = contracts::DiagnosticOwner::BrowserRuntime,
          .event = "browser.record.unavailable",
          .value = bytes.size(),
          .detail = installed == nullptr ? 1U : 0U,
        };
      });
      return false;
    }
    try {
      auto decoded = decode_client_record_view({.first = bytes});
      if (!decoded) {
        diagnostics.Emit([&] {
          const auto error = decoded.error();
          return services::RuntimeDiagnosticFact{
            .owner = contracts::DiagnosticOwner::BrowserRuntime,
            .event = error.compact ? "browser.interaction.decode_rejected"
                                   : "browser.record.decode_rejected",
            .value = bytes.size(),
            .detail = error.compact ? 0U : static_cast<std::uint64_t>(error.code),
          };
        });
        return false;
      }
      return std::visit(
          [this, installed]<class Type>(const Type& value) {
            if constexpr (std::same_as<Type, Intent>) {
              const auto endpoint_id = value.endpoint_id;
              const auto correlation = value.correlation;
              std::string_view name;
              auto reply = dispatch_intent(*installed, value, [&]<class Endpoint>() noexcept {
                diagnostics.Emit([&] {
                  if constexpr (!std::is_void_v<Endpoint>) {
                    name = std::define_static_string(std::string(Endpoint::system_cell::name) +
                                                     "." + std::string(Endpoint::name));
                  }
                  return services::RuntimeDiagnosticFact{
                    .owner = contracts::DiagnosticOwner::BrowserRuntime,
                    .event = "browser.intent.received",
                    .participant = name,
                    .sequence = endpoint_id,
                    .value = correlation,
                  };
                });
              });
              if (reply.error.has_value()) {
                diagnostics.Emit([&] {
                  return services::RuntimeDiagnosticFact{
                    .owner = contracts::DiagnosticOwner::BrowserRuntime,
                    .event = "browser.intent.rejected",
                    .participant = name,
                    .sequence = endpoint_id,
                    .value = correlation,
                    .detail = static_cast<std::uint64_t>(reply.error->category),
                    .message = reply.error->detail,
                  };
                });
              } else {
                diagnostics.Emit([&] {
                  return services::RuntimeDiagnosticFact{
                    .owner = contracts::DiagnosticOwner::BrowserRuntime,
                    .event = "browser.intent.accepted",
                    .participant = name,
                    .sequence = endpoint_id,
                    .value = correlation,
                  };
                });
              }
              const bool published = publish_record(std::move(reply));
              if (!published) {
                diagnostics.Emit([&] {
                  return services::RuntimeDiagnosticFact{
                    .owner = contracts::DiagnosticOwner::BrowserRuntime,
                    .event = "browser.intent.reply_rejected",
                    .participant = name,
                    .sequence = endpoint_id,
                    .value = correlation,
                  };
                });
              }
              return published;
            } else if constexpr (std::same_as<Type, InteractionView>) {
              return interaction(*installed, value);
            } else if constexpr (std::same_as<Type, IntegrationControl>) {
              const bool accepted = integration && integration->ObserveFrontend(value.receipt);
              if (!accepted && diagnostics.valid()) {
                try {
                  /// Select reflected conversion for rejected frontend receipt diagnostics.
                  namespace serialization = mmltk::frameworks::serialization;
                  /// Represent diagnostic receipt data with the same dynamic values as the
                  /// protocol.
                  using Value = serialization::wire::Value;
                  auto receipt = serialization::reflected_value(value.receipt);
                  if (receipt) {
                    diagnostics.write_browser_event(
                        "browser.integration.rejected",
                        Value(Value::Object{
                          {"receipt", std::move(*receipt)},
                          {"gate_installed", Value(static_cast<bool>(integration))},
                        }));
                  }
                } catch (...) {
                }
              }
              return accepted;
            }
          },
          *decoded);
    } catch (...) {
      if (diagnostics.valid()) {
        const auto error = map_current_exception();
        diagnostics.Emit([&] {
          return services::RuntimeDiagnosticFact{
            .owner = contracts::DiagnosticOwner::BrowserRuntime,
            .event = "browser.record.exception",
            .value = static_cast<std::uint64_t>(error.category),
            .message = error.detail,
          };
        });
      }
      return false;
    }
  }

  /// Dispatch compact input, rejecting malformed records and reporting application errors.
  /// Essential input failures end continuity.
  bool interaction(ApplicationSystems& installed, InteractionView value) noexcept {
    const auto result = dispatch_interaction(installed, value);
    if (result.disposition == InteractionDispatchDisposition::ProtocolInvalid) {
      diagnostics.Emit([&] {
        return services::RuntimeDiagnosticFact{
          .owner = contracts::DiagnosticOwner::BrowserRuntime,
          .event = "browser.interaction.protocol_invalid",
          .sequence = result.endpoint_id,
        };
      });
      return false;
    }
    if (result.disposition == InteractionDispatchDisposition::ApplicationRejected &&
        result.error.has_value()) {
      const auto& error = result.error.value();
      (void)publish_record(InteractionRejected{.endpoint_id = result.endpoint_id, .error = error});
      if (result.essential_input) {
        continuity_lost();
        return false;
      }
      diagnostics.Emit([&] {
        return services::RuntimeDiagnosticFact{
          .owner = contracts::DiagnosticOwner::BrowserRuntime,
          .event = "browser.interaction.rejected",
          .participant = result.endpoint_name,
          .sequence = result.endpoint_id,
          .value = static_cast<std::uint64_t>(error.category),
          .message = error.detail,
        };
      });
    } else if (result.disposition == InteractionDispatchDisposition::Accepted) {
      diagnostics.Emit([&] {
        return services::RuntimeDiagnosticFact{
          .owner = contracts::DiagnosticOwner::BrowserRuntime,
          .event = "browser.interaction.accepted",
          .participant = result.endpoint_name,
          .sequence = result.endpoint_id,
          .value = result.generation,
        };
      });
    }
    return true;
  }

  /// Forward an event to the selected generation only while application admission is open.
  void publish(SystemEvent event, std::uint64_t generation = 0U) noexcept {
    if (!admission.load(std::memory_order_acquire))
      return;
    (void)publish_record(std::move(event), generation);
  }

  /// Report lost state continuity and request closure of the affected generation.
  void continuity_lost(std::uint64_t generation = 0U) noexcept {
    diagnostics.Emit([&] {
      return services::RuntimeDiagnosticFact{
        .owner = contracts::DiagnosticOwner::BrowserRuntime,
        .event = "browser.state_continuity_lost",
      };
    });
    if (server)
      server->close_peer(generation);
  }

  /// Start application bootstrap from the server's retained callback context.
  static void Opened(void* context) noexcept { static_cast<Impl*>(context)->opened(); }

  /// Activate input ownership after the transport's initial drain.
  static void Activated(void* context) noexcept { static_cast<Impl*>(context)->activated(); }

  /// Pass a frame through the retained host and return its connection decision.
  static bool Record(void* context, const std::span<const std::byte> bytes) noexcept {
    return static_cast<Impl*>(context)->record(bytes);
  }

  /// End visual delivery and, while admitted, notify presentation and invalidate visual input
  /// ownership.
  void closed() noexcept {
    visual_events.EndPeer();
    if (!admission.load(std::memory_order_acquire))
      return;
    auto* installed = systems.load(std::memory_order_acquire);
    if (installed != nullptr) {
      if (installed->presentation != nullptr)
        installed->presentation->SetApplicationPeerConnected(false);
      ApplicationSchema<ApplicationSystems>::VisitVisualSources(
          [&]<class Cell, std::meta::info, class Projection>() {
            if (auto* system = installed->*Cell::pointer) {
              if constexpr (requires { system->PeerClosed(); })
                system->PeerClosed();
              else
                system->SetInputPeer(0U);
            }
          });
    }
  }

  /// Forward one peer closure from the transport callback context.
  static void Closed(void* context) noexcept { static_cast<Impl*>(context)->closed(); }

  /// Attach the browser event name and numeric observation to a runtime diagnostic.
  static void Diagnostic(void* context, const transport::BrowserServerEvent event,
                         const std::size_t value) noexcept {
    auto& self = *static_cast<Impl*>(context);
    self.diagnostics.Emit([&] {
      return services::RuntimeDiagnosticFact{
        .owner = contracts::DiagnosticOwner::BrowserRuntime,
        .event = diagnostic_name(event),
        .value = value,
      };
    });
  }

  /// Serialize input epoch assignment with reads during activation.
  std::mutex input_mutex;
  /// Latest input identity allocated for a bootstrap. Zero precedes the first connection.
  std::uint64_t input_epoch = 0U;
  /// Retain the optional acceptance gate that consumes frontend receipts.
  std::shared_ptr<ExploreAcceptanceGate> integration;
  /// Retain the optional presentation gate used for completion coordination.
  std::shared_ptr<PresentationAcceptanceGate> completion_acceptance;
  /// Borrow the transport for the entire callback and publication lifetime.
  transport::BrowserServer* server = nullptr;
  /// Optional observer for protocol failures and transport activity.
  services::RuntimeDiagnosticTarget diagnostics;
  /// Borrow the single installed application composition, initially absent.
  std::atomic<ApplicationSystems*> systems = nullptr;
  /// Gate application dispatch and publication during shutdown.
  std::atomic_bool admission = true;
  /// Coordinate visual delivery with the currently connected peer generation.
  VisualControlDelivery visual_events;
};

ApplicationBrowserHost::ApplicationBrowserHost(transport::BrowserServer& server,
                                               const services::RuntimeDiagnosticTarget diagnostics)
    : impl_(std::make_shared<Impl>(server, diagnostics)) {
}

bool ApplicationBrowserHost::install(ApplicationSystems& systems) noexcept {
  return impl_->install(systems);
}

void ApplicationBrowserHost::install_integration(
    std::shared_ptr<ExploreAcceptanceGate> gate,
    std::shared_ptr<PresentationAcceptanceGate> completion) {
  if (!gate || impl_->integration)
    throw std::invalid_argument("integration gate installation is unique");
  gate->SetDiagnostics(impl_->diagnostics);
  std::weak_ptr<Impl> weak = impl_;
  gate->SetFrontendCommand([weak](const contracts::IntegrationControlReceipt receipt) {
    const auto owner = weak.lock();
    return owner && owner->admission.load(std::memory_order_acquire) &&
           owner->publish_record(IntegrationControl{.receipt = receipt});
  });
  gate->SetRedrawCommand([weak] {
    const auto owner = weak.lock();
    if (!owner || !owner->admission.load(std::memory_order_acquire))
      return false;
    const auto installed = owner->systems.load(std::memory_order_acquire);
    if (!installed || !installed->presentation)
      return false;
    const auto selected = installed->presentation->selection().selected;
    if (!selected.valid())
      return false;
    static_cast<void>(installed->presentation->Select(selected));
    return true;
  });
  if (completion) {
    std::weak_ptr<ExploreAcceptanceGate> receiver = gate;
    completion->SetObserver([receiver](const PresentationAcceptanceGate::Receipt receipt) {
      if (const auto target = receiver.lock()) {
        const auto event = [&] {
          switch (receipt.boundary) {
            case PresentationAcceptanceGate::Boundary::Completion:
              return ExploreAcceptanceGate::ControlEvent::NativeCompletionHeld;
            case PresentationAcceptanceGate::Boundary::Capacity:
              return ExploreAcceptanceGate::ControlEvent::NativeCapacityAvailable;
            case PresentationAcceptanceGate::Boundary::Supersession:
              return ExploreAcceptanceGate::ControlEvent::PendingSupersessionHeld;
          }
          std::unreachable();
        }();
        if (!target->ObserveControl({.event = event,
                                     .source_high = receipt.source_high,
                                     .source_low = receipt.source_low,
                                     .transfer = receipt.transfer,
                                     .publication = receipt.publication}))
          target->Stop();
      }
    });
    gate->SetCompletionCommand(
        [weak, completion](const ExploreAcceptanceGate::ControlCommand command) {
          const auto owner = weak.lock();
          if (!owner || !owner->admission.load(std::memory_order_acquire))
            return false;
          /// Select which presentation completion action the integration gate requested.
          using Command = ExploreAcceptanceGate::ControlCommand;
          /// Identify the frontend receipt emitted for the completed action.
          using Kind = contracts::IntegrationControlKind;
          if (command == Command::ReleasePendingSupersession)
            return completion->ReleaseSupersession();
          Kind kind;
          if (command == Command::ArmNativeCompletion) {
            if (!completion->Arm())
              return false;
            kind = Kind::CapacityArmed;
          } else if (command == Command::ReleaseNativeCompletion) {
            if (!completion->Release())
              return false;
            kind = Kind::CapacityCompletionReleased;
          } else
            return false;
          return owner->publish_record(IntegrationControl{
            .receipt = {.kind = kind, .sequence = owner->integration->FrontendSequence()}});
        });
    impl_->completion_acceptance = std::move(completion);
  }
  impl_->integration = std::move(gate);
}

transport::BrowserServer::Callbacks ApplicationBrowserHost::callbacks() const noexcept {
  return {
    .context = impl_,
    .opened = &Impl::Opened,
    .activated = &Impl::Activated,
    .record = &Impl::Record,
    .closed = &Impl::Closed,
    .diagnostic = impl_->diagnostics.valid() ? &Impl::Diagnostic : nullptr,
  };
}

VisualControlDelivery& ApplicationBrowserHost::visual_events() noexcept {
  return impl_->visual_events;
}

void ApplicationBrowserHost::publish(SystemEvent event) noexcept {
  impl_->publish(std::move(event));
}

void ApplicationBrowserHost::continuity_lost() noexcept {
  impl_->continuity_lost();
}

void ApplicationBrowserHost::close_admission() noexcept {
  impl_->admission.store(false, std::memory_order_release);
  impl_->visual_events.EndPeer();
  if (impl_->integration) {
    impl_->integration->SetFrontendCommand({});
    impl_->integration->SetRedrawCommand({});
    impl_->integration->SetCompletionCommand({});
    if (impl_->completion_acceptance)
      impl_->completion_acceptance->Stop();
    impl_->integration->StopAndJoin();
  }
}

bool ApplicationBrowserHost::accepting() const noexcept {
  return impl_->admission.load(std::memory_order_acquire);
}
}  // namespace mmltk::controller::browser
