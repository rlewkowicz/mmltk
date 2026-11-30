#pragma once
#include "src/backend/media/capture/screen_capture_session.h"
#include "src/backend/media/capture/tests/support/screen_capture_fixture.h"
#include <memory>
struct gbm_device;
namespace mmltk::backend::media::capture::test_support {
class ScreenProducerGpu final {
public:
 explicit ScreenProducerGpu(gbm_device*);
 ~ScreenProducerGpu();
 class Image final {
 public:
  ~Image();
  const ScreenFrame& layout() const;
 private:
  friend class ScreenProducerGpu;
  struct Storage;
  explicit Image(std::unique_ptr<Storage>);
  std::unique_ptr<Storage> storage_;
 };
 std::unique_ptr<Image> allocate(const MonitorPattern&, std::optional<std::uint64_t> required_modifier);
 void marker(const Image&, const MonitorPattern&, std::uint64_t sequence);
private:
 struct Impl;
 std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::capture::test_support
