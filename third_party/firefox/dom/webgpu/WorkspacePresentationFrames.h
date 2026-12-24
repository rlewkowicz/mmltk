/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_webgpu_WorkspacePresentationFrames_h
#define mozilla_webgpu_WorkspacePresentationFrames_h

#include <stdint.h>
#include <array>
#include <optional>
#include <utility>

namespace mozilla::webgpu {

// Canvas submissions are candidates. Only a returned compositor receipt is
// evidence that an observation was made or that its texture key has expired.
class WorkspacePresentationFrames final {
 public:
  struct Frame {
    uint64_t texture{}, session{}, revision{}, peer{};
    uint32_t surface{};
    uint64_t publication{};
  };
  struct Observation {
    Frame frame;
    bool expired;
  };

  void Remember(Frame aFrame) {
    if (aFrame.peer != mLast.peer || aFrame.session != mLast.session ||
        aFrame.surface != mLast.surface || !mFirstTexture) {
      mFirstTexture = aFrame.texture;
    }
    mSlots[aFrame.texture % mSlots.size()] = {aFrame, 0};
    mLast = aFrame;
  }

  std::optional<Observation> Observe(uint64_t aTexture, uint64_t aStamp) {
    if (!aTexture || !mFirstTexture) return std::nullopt;
    auto& slot = mSlots[aTexture % mSlots.size()];
    if (slot.frame.texture == aTexture) {
      if (aStamp && aStamp == slot.lastPresented) return std::nullopt;
      if (aStamp) slot.lastPresented = aStamp;
      return Observation{slot.frame, false};
    }
    if (aTexture < mFirstTexture || aTexture > mLast.texture) return std::nullopt;
    auto expired = mLast;
    expired.texture = aTexture;
    expired.publication = 0;
    return Observation{expired, true};
  }

  Frame Retire() {
    mSlots.fill({});
    mFirstTexture = 0;
    return std::exchange(mLast, Frame{});
  }

 private:
  struct Slot {
    Frame frame{};
    uint64_t lastPresented{};
  };
  std::array<Slot, 128> mSlots{};
  Frame mLast{};
  uint64_t mFirstTexture{};
};

}  // namespace mozilla::webgpu

#endif
