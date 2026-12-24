/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_layers_WorkspacePresentationTexture_h
#define mozilla_layers_WorkspacePresentationTexture_h

#include <stdint.h>

namespace mozilla::layers {

struct WorkspacePresentationTexture {
  int32_t mProcessId{};
  uint64_t mTextureId{};

  constexpr explicit operator bool() const {
    return mProcessId > 0 && mTextureId != 0;
  }
  constexpr bool operator==(const WorkspacePresentationTexture&) const = default;

  // A retained DMA-BUF can confirm its existing mark. A different candidate
  // clears that association and needs an unmatched receipt if marked.
  [[nodiscard]] constexpr WorkspacePresentationTexture AssociateExternalBuffer(
      bool aBufferChanged, WorkspacePresentationTexture aCandidate) {
    if (aBufferChanged) {
      *this = aCandidate;
    } else if (*this != aCandidate) {
      *this = {};
      return aCandidate;
    }
    return {};
  }
};

}  // namespace mozilla::layers

#endif
