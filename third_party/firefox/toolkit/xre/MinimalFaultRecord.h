/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_MinimalFaultRecord_h
#define mozilla_MinimalFaultRecord_h

#include <stddef.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace mozilla::minimal_fault {

class FaultText final {
 public:
  void Text(const char* aText) {
    while (*aText && mSize < sizeof(mBytes)) mBytes[mSize++] = *aText++;
  }
  void Number(uint64_t aValue, unsigned aBase = 10) {
    char digits[32];
    size_t count = 0;
    do {
      digits[count++] = "0123456789abcdef"[aValue % aBase];
      aValue /= aBase;
    } while (aValue && count < sizeof(digits));
    while (count && mSize < sizeof(mBytes)) mBytes[mSize++] = digits[--count];
  }
  void Signed(int aValue) {
    if (aValue < 0) Text("-");
    Number(aValue < 0 ? -int64_t(aValue) : aValue);
  }
  void Address(const char* aName, uintptr_t aValue) {
    Text(aName);
    Text("\"0x");
    Number(aValue, 16);
    Text("\"");
  }
  bool Write(int aFd) const {
    size_t written = 0;
    // Raw Linux I/O avoids Firefox's ordinary file-observation machinery.
    for (unsigned attempt = 0; written < mSize && attempt < 4; ++attempt) {
      long result = syscall(SYS_write, aFd, mBytes + written, mSize - written);
      if (result <= 0) return false;
      written += result;
    }
    return written == mSize;
  }
  void JsonByte(unsigned char aByte) {
    if (aByte == '"' || aByte == '\\') {
      Text("\\");
    } else if (aByte < 32 || aByte >= 127) {
      Text("\\u00");
      char hex[] = {"0123456789abcdef"[aByte >> 4],
                    "0123456789abcdef"[aByte & 15], 0};
      Text(hex);
      return;
    }
    char value[] = {char(aByte), 0};
    Text(value);
  }

 private:
  char mBytes[1536];
  size_t mSize = 0;
};

// /proc/self/maps starts each line with a pair of hexadecimal addresses. Keep
// the matching line independently of the general map prefix. All storage and
// syscall counts are bounded even for an unusually large address space.
class InstructionMapping final {
 public:
  explicit InstructionMapping(uintptr_t aAddress) : mAddress(aAddress) {}
  void Observe(unsigned char aByte) {
    if (mFound) return;
    if (aByte != '\n') {
      if (mLength < sizeof(mLine)) mLine[mLength++] = aByte;
      return;
    }
    size_t offset = 0;
    uintptr_t start = 0, end = 0;
    mFound = ParseAddress(offset, '-', start) && ParseAddress(offset, ' ', end) &&
             start <= mAddress && mAddress < end;
    if (!mFound) mLength = 0;
  }
  bool Found() const { return mFound; }
  void Encode(FaultText& aFooter) const {
    if (!mFound) {
      aFooter.Text("null");
      return;
    }
    aFooter.Text("\"");
    for (size_t i = 0; i < mLength; ++i) aFooter.JsonByte(mLine[i]);
    aFooter.Text("\"");
  }
 private:
  bool ParseAddress(size_t& aOffset, unsigned char aEnd, uintptr_t& aValue) const {
    const size_t first = aOffset;
    while (aOffset < mLength && mLine[aOffset] != aEnd) {
      const unsigned c = mLine[aOffset++];
      if (c >= '0' && c <= '9') aValue = aValue * 16 + c - '0';
      else if (c >= 'a' && c <= 'f') aValue = aValue * 16 + c - 'a' + 10;
      else return false;
    }
    return aOffset > first && aOffset < mLength && mLine[aOffset++] == aEnd;
  }
  uintptr_t mAddress;
  unsigned char mLine[224]; // Even fully escaped, this fits in the footer.
  size_t mLength = 0;
  bool mFound = false;
};

inline bool WriteMapFooter(int output, int maps, uintptr_t instruction,
                           size_t prefix = 64 * 1024) {
  InstructionMapping mapping(instruction);
  size_t scanned = 0;
  bool ended = false;
  for (unsigned read = 0; maps >= 0 && read < 8192; ++read) {
    unsigned char bytes[1024];
    const long count = syscall(SYS_read, maps, bytes, sizeof(bytes));
    if (count <= 0) {
      ended = count == 0 && scanned <= prefix;
      break;
    }
    for (long i = 0; i < count; ++i) mapping.Observe(bytes[i]);
    for (size_t offset = 0; offset < size_t(count) && scanned + offset < prefix;) {
      FaultText encoded;
      // Up to six JSON bytes per input byte.
      for (size_t n = 0; n < 256 && offset < size_t(count) && scanned + offset < prefix; ++n)
        encoded.JsonByte(bytes[offset++]);
      if (!encoded.Write(output)) return false;
    }
    scanned += count;
    if (scanned > prefix && (mapping.Found() || !instruction)) break;
  }
  FaultText footer;
  footer.Text(ended ? "\",\"memory_map_complete\":true" : "\",\"memory_map_complete\":false");
  footer.Text(",\"instruction_mapping\":");
  mapping.Encode(footer);
  footer.Text("}\n");
  return footer.Write(output);
}

}  // namespace mozilla::minimal_fault

#endif  // mozilla_MinimalFaultRecord_h
