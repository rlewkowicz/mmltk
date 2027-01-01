#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include "controller/services/file_dialog/file_dialog_system.h"
#include "controller/services/file_dialog/file_dialog_types.h"

namespace mmltk::controller::test_support {
// Wait on actual worker publications, including terminal failures, without
// polling the filesystem or assuming event/reply delivery order.
class FileDialogFixture final {
  std::mutex mutex_;
  std::condition_variable changed_;
  std::optional<FileDialogSnapshot> observed_;

public:
  bool throw_after_first_event = false;
  FileDialogSystem dialog;

  FileDialogFixture(SettingsSystem& settings, const std::filesystem::path& launch)
      : dialog(settings, launch, [this](auto event) {
          std::scoped_lock lock(mutex_);
          observed_ = std::visit([](auto& value) { return std::move(value.snapshot); }, event);
          changed_.notify_all();
          if (std::exchange(throw_after_first_event, false))
            throw std::runtime_error("observer failure");
        }) {}

  FileDialogSnapshot Wait(std::uint64_t generation, std::uint64_t after = 0,
                          bool terminal = false) {
    std::unique_lock lock(mutex_);
    if (!changed_.wait_for(lock, std::chrono::seconds(5), [&] {
          return observed_ && observed_->generation == generation && observed_->revision > after &&
                 (!terminal || !observed_->active);
        }))
      throw std::runtime_error("Timed out waiting for file picker");
    return *observed_;
  }

  FileDialogSnapshot Open(const services::FileDialogTarget& target) {
    return Wait(dialog.Open({target}).generation);
  }

  FileDialogSnapshot Act(const FileDialogSnapshot& page, services::FileDialogAction action,
                         std::string path = {}) {
    const auto accepted = dialog.Browse({page.generation, page.revision, action, std::move(path)});
    return Wait(accepted.generation, accepted.revision);
  }

  FileDialogSnapshot Cancel(const FileDialogSnapshot& page) {
    const auto stopping = dialog.Stop({page.generation});
    return Wait(stopping.generation, page.revision, true);
  }
};
}  // namespace mmltk::controller::test_support
