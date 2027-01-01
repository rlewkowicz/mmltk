#include "settings_system.h"
#include "pch_std.h"
#include <sys/utsname.h>
#include "pch_json.h"
#include "backend/data/compiled/compiled_migration.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/loading/data_loading_options.h"
#include "common/system/dma_setup.h"
#include "common/system/dma_storage.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/settings/settings.h"
#include "controller/contracts/settings/settings_commands.h"
#include "controller/runtime/local_run.h"
#include "frameworks/gpu/cuda/device_inventory.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "frameworks/gpu/memory/dma_facts.h"
#include "frameworks/serialization/reflected_json.h"

namespace mmltk::controller {
namespace {
/// Maps one setup request to its initial progress state and optional host operation.
struct SetupOperation {
  /// Phase visible immediately after admission.
  contracts::SetupPhase initial;
  /// Host DMA operation required by this request, if any.
  std::optional<common::system::DmaAction> host;
};

/// Resolve a worker action and reject commands handled outside the worker.
SetupOperation setup_operation(contracts::SetupAction action) {
  /// Application choices accepted for hardware setup.
  using enum contracts::SetupAction;
  /// Host-side operations associated with installation, restoration and capture.
  using common::system::DmaAction;
  /// Progress states displayed during authorization and verification.
  using contracts::SetupPhase;
  switch (action) {
    case Check:
      return {SetupPhase::Checking, {}};
    case Verify:
      return {SetupPhase::Authorizing, {}};
    case Install:
      return {SetupPhase::Authorizing, DmaAction::install};
    case Restore:
      return {SetupPhase::Authorizing, DmaAction::restore};
    case Capture:
      return {SetupPhase::WaitingForCapture, DmaAction::capture};
    case Inspect:
    case Cancel:
      break;
  }
  throw contracts::InvalidIntentError("Unknown setup operation");
}

/// Copy exception text within the setup detail byte limit.
std::string setup_detail(const std::exception& error) {
  return std::string{std::string_view{error.what()}.substr(0, contracts::kSetupDetailCapacity)};
}
}  // namespace

void SettingsSystem::StopSetup() noexcept {
  std::scoped_lock lock(setup_mutex_);
  setup_closed_ = true;
  cancel_setup_.request_stop();
  setup_thread_.request_stop();
}

void SettingsSystem::JoinSetup() noexcept {
  if (setup_thread_.joinable())
    setup_thread_.join();
}

void SettingsSystem::inspect_local(contracts::SystemInfo& info) const {
  {
    std::scoped_lock lock(mutex_);
    info.source_override = source_transfer_override_;
    info.saved_explore = static_cast<const backend::data::DataLoadingOptions&>(
        state_.settings_state.workflows.explore);
  }
  if (memory_)
    info.devices = memory_->devices();
  info.readers = backend::data::CompiledSourceReader::active_routes(16, info.readers_truncated);
  if (info.devices.size() > frameworks::gpu::kCudaDeviceCapacity)
    throw contracts::FailedError("GPU DMA inventory exceeds capacity");
  info.restart_required = false;
  for (const auto& device : info.devices) {
    if (device.state == frameworks::gpu::DmaState::Revoked) {
      info.live_verified = false;
      info.restart_required = true;
    }
    if (info.live_verified &&
        (device.identity.package != info.package || device.identity.boot != info.boot ||
         device.state != frameworks::gpu::DmaState::CheckPending))
      info.restart_required = true;
  }
  inspect_confirmations(info);
}

void SettingsSystem::inspect_confirmations(contracts::SystemInfo& info) const {
  /// Capture and DMA types used to revalidate retained confirmations.
  using namespace frameworks::gpu;
  if (!usb_ && !desktop_)
    return;
  const auto session = graphics_ ? graphics_() : CaptureGraphics{};
  const auto status = [&](const std::optional<CaptureReceipt>& proof) {
    if (!proof)
      return DmaState::Unavailable;
    const bool current = proof->current(session) &&
                         std::ranges::any_of(info.devices, [&](const DmaCapability& device) {
                           return proof->matches_exporter(device);
                         });
    if (current)
      return DmaState::Qualified;
    if (info.phase == contracts::SetupPhase::Complete &&
        info.action == contracts::SetupAction::Capture && info.nonce == proof->nonce) {
      info.phase = contracts::SetupPhase::Uncertain;
      info.detail =
          "Capture confirmation was withdrawn or replaced. Check setup and verify another Live "
          "run.";
    }
    return DmaState::Revoked;
  };
  info.usb_proof = status(usb_);
  info.desktop_proof = status(desktop_);
}

std::shared_ptr<frameworks::gpu::CaptureQualification> SettingsSystem::BeginCapture() {
  std::scoped_lock lock(setup_mutex_);
  if (!std::exchange(armed_, false)) {
    if (setup_busy_ && info_.action == contracts::SetupAction::Capture)
      throw contracts::BusyError("Capture verification is settling");
    return {};
  }
  if (cancel_setup_.stop_requested() || !qualification_ || !qualification_->current())
    throw contracts::UnavailableError("Presentation changed. Arm capture again.");
  return qualification_;
}

contracts::SystemInfo SettingsSystem::Setup(contracts::SetupRequest request) {
  /// Discriminates immediate inspection and cancellation from scheduled setup work.
  using contracts::SetupAction;
  require_loaded();
  std::scoped_lock lock(setup_mutex_);
  if (setup_closed_)
    throw contracts::UnavailableError("Setup is shutting down");
  if (request.action == SetupAction::Inspect) {
    if (!setup_busy_) {
      inspect_local(info_);
      ++info_.revision;
    }
    return info_;
  }
  if (request.action == SetupAction::Cancel) {
    if (!setup_busy_ || info_.operation != request.operation)
      throw contracts::InvalidIntentError("Setup is no longer active");
    armed_ = false;
    cancel_setup_.request_stop();
    return info_;
  }
  const auto operation = setup_operation(request.action);
  if (setup_busy_)
    throw contracts::BusyError("Another setup operation is active");
  if (!request.revision || request.revision != info_.revision)
    throw contracts::InvalidIntentError("Refresh System Info before setup");
  std::shared_ptr<frameworks::gpu::CaptureQualification> qualification;
  if (operation.host == common::system::DmaAction::capture) {
    if (!memory_ || !graphics_)
      throw contracts::UnavailableError("Native capture is unavailable");
    qualification = std::make_shared<frameworks::gpu::CaptureQualification>(graphics_());
  }
  if (!setup_thread_.joinable())
    setup_thread_ = std::jthread([this](std::stop_token stop) { setup_worker(stop); });
  cancel_setup_ = {};
  contracts::SystemInfo next{};
  next.revision = info_.revision + 1;
  next.operation = info_.operation + 1;
  next.action = request.action;
  next.phase = operation.initial;
  inspect_local(next);
  qualification_ = std::move(qualification);
  armed_ = bool(qualification_);
  info_ = std::move(next);
  setup_busy_ = setup_pending_ = true;
  setup_ready_.notify_one();
  return info_;
}

void SettingsSystem::setup_progress(contracts::SystemInfo& info) {
  {
    std::scoped_lock lock(setup_mutex_);
    if (setup_closed_ || info.operation != info_.operation)
      return;
    setup_busy_ = info.phase == contracts::SetupPhase::Running ||
                  info.phase == contracts::SetupPhase::Authorizing;
    if (!setup_busy_) {
      qualification_.reset();
      armed_ = false;
    }
    info.revision = info_.revision + 1;
    info_ = info;
  }
  direct::PublishLazyNoexcept(events_, [&] { return event_type{SetupChanged{info}}; });
}

void SettingsSystem::setup_worker(std::stop_token stop) {
  /// Selects worker behavior for the admitted hardware request.
  using contracts::SetupAction;
  /// Describes progress and terminal status reported by the worker.
  using contracts::SetupPhase;
  for (;;) {
    contracts::SystemInfo info;
    std::stop_source cancel;
    std::shared_ptr<frameworks::gpu::CaptureQualification> qualification;
    {
      std::unique_lock lock(setup_mutex_);
      if (!setup_ready_.wait(lock, stop, [&] { return setup_pending_; }) || setup_closed_)
        return;
      setup_pending_ = false;
      info = info_;
      cancel = cancel_setup_;
      qualification = qualification_;
    }
    try {
      utsname kernel{};
      if (::uname(&kernel) == 0)
        info.kernel = kernel.release;
      std::ifstream("/sys/module/nvidia/version") >> info.driver;
      try {
        info.volumes = common::system::projected_dma_storage().volumes;
      } catch (const std::exception& error) {
        info.storage_refusal = setup_detail(error);
      }
      try {
        const auto settings = materialization_facts();
        const auto& train = settings.settings.workflows.train;
        const auto directory =
            train.use_compiled_directory_defaults
                ? std::filesystem::path(train.compiled_dataset_dir)
                : std::filesystem::path(train.request.train_compiled_path).parent_path();
        if (!directory.empty() && std::filesystem::is_directory(directory)) {
          /// Compiled-storage generation status consulted during setup verification.
          using backend::data::GenerationState;
          for (const auto& item : backend::data::inspect_tensor_generations(directory)) {
            switch (item.state) {
              case GenerationState::Pending:
                ++info.pending;
                break;
              case GenerationState::Published:
                ++info.published;
                break;
              case GenerationState::Previous:
                ++info.previous;
                break;
              case GenerationState::Damaged:
                ++info.damaged;
                break;
            }
          }
        } else
          info.recovery_refusal = "Compiled output directory unavailable";
      } catch (const std::exception& error) {
        info.recovery_refusal = setup_detail(error);
      }
      const auto action = setup_operation(info.action).host;
      if (!action) {
        std::ifstream("/proc/sys/kernel/random/boot_id") >> info.boot;
        inspect_local(info);
        info.phase = cancel.stop_requested() ? SetupPhase::Cancelled : SetupPhase::Complete;
        setup_progress(info);
        continue;
      }
      const auto session = graphics_ ? graphics_() : frameworks::gpu::CaptureGraphics{};
      if (session.identity.empty())
        throw std::runtime_error("No active presentation session");
      std::stop_callback withdrawn(session.withdrawn,
                                   [cancel]() mutable { cancel.request_stop(); });
      std::optional<frameworks::gpu::DmaIdentity> captured;
      const auto capture = [&] {
        std::array<std::byte, 16384> scratch{};
        const auto result = qualification->result(session.identity);
        captured = result.identity;
        return frameworks::serialization::reflected_json(result, scratch, {scratch.size(), 256})
            .dump();
      };
      if (qualification) {
        qualification->await_stop(cancel.get_token(), std::chrono::minutes(10));
        static_cast<void>(capture());
        info.phase = SetupPhase::Authorizing;
        setup_progress(info);
      }
      const auto reply = common::system::transact_dma_setup(
          {.action = *action,
           .package = {},
           .session = session.identity,
           .selection = std::string(frameworks::gpu::dma_package_selection()),
           .stop = cancel.get_token(),
           .authorized =
               [&] {
                 info.phase = SetupPhase::Running;
                 setup_progress(info);
               },
           .capture = capture});
      const auto& result = reply.at("result");
      info.package = reply.at("package").get<std::string>();
      info.boot = reply.at("boot").get<std::string>();
      info.nonce = reply.at("nonce").get<std::string>();
      info.installed = reply.value("installed", result.value("installed", false));
      info.live_verified = result.value("verified", false);
      info.reboot_required = result.value("reboot_required", false);
      info.running_trial =
          info.live_verified || (info.action == SetupAction::Restore && info.reboot_required);
      info.armed_trial = result.value("armed", false);
      info.restored = info.action == SetupAction::Restore || result.value("restored", false);
      info.application_enrolled =
          reply.value("application_enrolled", result.value("application_enrolled", false));
      if (qualification) {
        try {
          if (!captured || !result.value("qualified", false))
            throw std::runtime_error("Capture confirmation unavailable");
          auto proof = frameworks::gpu::committed_capture(captured->route);
          if (proof.nonce != info.nonce || proof.evidence.identity != *captured ||
              !proof.current(session) || cancel.stop_requested())
            throw std::runtime_error("Capture confirmation no longer matches this request");
          (captured->route == frameworks::gpu::DmaRoute::Usb ? usb_ : desktop_) = std::move(proof);
        } catch (const std::exception& error) {
          throw common::system::DmaSetupUncertain(error.what());
        }
        info.graphics_session = session.identity;
        info.detail =
            "Capture confirmed for this presentation session. Live checks the negotiated mode on "
            "every start.";
      }
      info.phase = SetupPhase::Complete;
      if (cancel.stop_requested() || graphics_().identity != session.identity)
        throw common::system::DmaSetupUncertain(
            "Presentation changed during setup. Check current state.");
      inspect_local(info);
    } catch (const common::system::DmaSetupDenied& error) {
      info.phase = SetupPhase::Denied;
      info.detail = setup_detail(error);
    } catch (const common::system::DmaSetupUncertain& error) {
      info.live_verified = false;
      info.phase = SetupPhase::Uncertain;
      info.detail = setup_detail(error);
    } catch (const std::exception& error) {
      info.phase = cancel.stop_requested() ? SetupPhase::Cancelled : SetupPhase::Failed;
      info.detail = setup_detail(error);
    }
    if (info.phase != SetupPhase::Complete) {
      try {
        inspect_confirmations(info);
      } catch (...) {
        if (usb_)
          info.usb_proof = frameworks::gpu::DmaState::Revoked;
        if (desktop_)
          info.desktop_proof = frameworks::gpu::DmaState::Revoked;
      }
    }
    setup_progress(info);
  }
}
}  // namespace mmltk::controller
