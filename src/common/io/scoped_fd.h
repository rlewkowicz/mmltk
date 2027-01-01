#pragma once

/// Manage files, mappings, descriptor lifetimes and readiness for native operations.
namespace mmltk::common::io {

/// Close one owned descriptor on scope exit. A negative value represents an empty owner.
/// Move the owner to transfer responsibility or use release() when a callee consumes the raw fd.
class ScopedFd {
public:
  /// Start empty with descriptor -1.
  ScopedFd() = default;

  /// Adopt fd directly. Pass a descriptor that this object can close exclusively.
  explicit ScopedFd(int fd) noexcept;

  /// Close any remaining descriptor once, discarding the close result.
  ~ScopedFd();

  /// Require an explicit descriptor duplication before creating a second owner.
  ScopedFd(const ScopedFd&) = delete;

  /// Prevent two owners from closing the same descriptor through assignment.
  ScopedFd& operator=(const ScopedFd&) = delete;

  /// Take the descriptor from other, leaving other empty.
  ScopedFd(ScopedFd&& other) noexcept;

  /// Close the current descriptor and take ownership from other. Self-assignment has no effect.
  ScopedFd& operator=(ScopedFd&& other) noexcept;

  /// Borrow the descriptor until the next transfer, reset or destruction.
  /// @return The stored value, which is negative when empty.
  [[nodiscard]] int get() const noexcept;

  /// Transfer responsibility for closing the descriptor to the caller.
  /// @return The previous value. The owner subsequently holds -1.
  [[nodiscard]] int release() noexcept;

  /// Close the previous descriptor once and adopt next_fd even if the close fails.
  /// @param next_fd A new owned descriptor or a negative value to clear the owner.
  /// Do not pass the descriptor currently owned by this object.
  void reset(int next_fd = -1) noexcept;

private:
  /// The sole descriptor to close on reset. Zero is a valid descriptor.
  int fd_ = -1;
};
}  // namespace mmltk::common::io
