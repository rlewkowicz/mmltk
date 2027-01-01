#pragma once
#include <cstdint>
#include <memory>
#include <optional>
struct gbm_device;

namespace mmltk::backend::media::capture {
struct ScreenFrame;

namespace test_support {
struct MonitorPattern;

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

  std::unique_ptr<Image> allocate(const MonitorPattern&,
                                  std::optional<std::uint64_t> required_modifier);
  void marker(const Image&, const MonitorPattern&, std::uint64_t sequence);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace test_support
}  // namespace mmltk::backend::media::capture
