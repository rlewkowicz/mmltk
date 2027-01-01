#pragma once
#include <algorithm>
#include <cstddef>
#include <span>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace mmltk::common::types {
/// Grow a working array of trivially destructible elements in owned memory or a fixed caller span
/// that never spills onto the heap.
template <class T>
class WorkspaceBuffer final {
  static_assert(std::is_trivially_destructible_v<T>);
  /// Growable storage used until a caller supplies an external workspace.
  std::vector<T> owned_;
  /// Borrowed element storage that must outlive every use while bound.
  std::span<T> supplied_;
  /// Number of active elements at the beginning of the supplied span.
  std::size_t size_ = 0;
  /// Distinguish an explicitly bound empty span from an unallocated growable buffer.
  bool bound_ = false;

public:
  /// Element type used by callers constructing compatible spans and outputs.
  using value_type = T;
  /// Begin empty in growable mode without reserving storage.
  WorkspaceBuffer() = default;

  /// Borrow a new span and reset the active length, throwing if the owned vector already has
  /// capacity.
  void bind(std::span<T> memory) {
    if (owned_.capacity())
      throw std::logic_error("workspace binding requires unallocated storage");
    supplied_ = memory;
    size_ = 0;
    bound_ = true;
  }

  /// Report whether growth is restricted to caller-supplied storage.
  [[nodiscard]] bool bound() const noexcept { return bound_; }

  /// Count active elements, excluding spare capacity in either storage mode.
  [[nodiscard]] std::size_t size() const noexcept { return bound_ ? size_ : owned_.size(); }

  /// Return the element limit before owned reallocation or bound workspace exhaustion.
  [[nodiscard]] std::size_t capacity() const noexcept {
    return bound_ ? supplied_.size() : owned_.capacity();
  }

  /// Test whether there are no active elements, regardless of reserved storage.
  [[nodiscard]] bool empty() const noexcept { return size() == 0; }

  /// Borrow the writable base address until rebinding or reallocation.
  T* data() noexcept { return bound_ ? supplied_.data() : owned_.data(); }

  /// Borrow the read-only base address for the current storage.
  const T* data() const noexcept { return bound_ ? supplied_.data() : owned_.data(); }

  /// Point to the first writable element or the end of an empty range.
  T* begin() noexcept { return data(); }

  /// Begin read-only iteration over the active prefix.
  const T* begin() const noexcept { return data(); }

  /// Point just past the last active element, excluding unused workspace.
  T* end() noexcept { return size() ? data() + size() : data(); }

  /// End read-only iteration at the logical length.
  const T* end() const noexcept { return size() ? data() + size() : data(); }

  /// Borrow a mutable element at an index the caller has checked against size.
  T& operator[](std::size_t i) noexcept { return data()[i]; }

  /// Read an element by reference without an index check.
  const T& operator[](std::size_t i) const noexcept { return data()[i]; }

  /// Borrow the first writable element of a nonempty buffer.
  T& front() noexcept { return *data(); }

  /// Inspect the first active element, requiring a nonempty buffer.
  const T& front() const noexcept { return *data(); }

  /// Borrow the final writable element, requiring at least one active element.
  T& back() noexcept { return data()[size() - 1]; }

  /// Inspect the last element by reference when the active length is nonzero.
  const T& back() const noexcept { return data()[size() - 1]; }

  /// Reserve at least the requested number of elements without changing size, throwing if a fixed
  /// span is too small.
  void reserve(std::size_t count) {
    if (bound_) {
      if (count > capacity())
        throw std::length_error("supplied workspace capacity exceeded");
    } else
      owned_.reserve(count);
  }

  /// Set the active element count and value-initialize newly exposed slots after checking capacity.
  void resize(std::size_t count) {
    reserve(count);
    if (bound_) {
      if (count > size_)
        std::uninitialized_value_construct_n(data() + size_, count - size_);
      size_ = count;
    } else
      owned_.resize(count);
  }

  /// Grow a trivial buffer for immediate overwrite. Write new bound elements before reading them,
  /// while owned storage retains ordinary vector initialization.
  void resize_for_overwrite(std::size_t count)
    requires(std::is_trivially_default_constructible_v<T>)
  {
    reserve(count);
    if (bound_) {
      if (count > size_)
        std::uninitialized_default_construct_n(data() + size_, count - size_);
      size_ = count;
    } else
      owned_.resize(count);
  }

  /// Reset the active length to zero without releasing capacity or detaching the caller's span.
  void clear() noexcept {
    if (bound_)
      size_ = 0;
    else
      owned_.clear();
  }

  /// Append one element, throwing before insertion if no supplied slot remains.
  void push_back(T value) {
    if (bound_) {
      reserve(size_ + 1);
      std::construct_at(data() + size_, value);
      ++size_;
    } else
      owned_.push_back(value);
  }

  /// Construct a value from forwarded arguments and append it under the same capacity limit.
  template <class... Args>
  void emplace_back(Args&&... args) {
    push_back(T(std::forward<Args>(args)...));
  }
};

/// Borrow a growable container or fixed workspace through one output interface for appending and
/// rolling back elements.
template <class T>
class WorkspaceOutput final {
  /// Address of the caller-owned container, which must outlive this adapter.
  void* value_;
  /// Fetch the current writable base address even after an operation reallocates storage.
  T* (*data_)(void*);
  /// Read the underlying container's current element count.
  std::size_t (*size_)(void*);
  /// Query the number of elements supported by the current allocation.
  std::size_t (*capacity_)(void*);
  /// Request storage through the original container's capacity policy.
  void (*reserve_)(void*, std::size_t);
  /// Change the active count through the container, including shrinking after a partial append.
  void (*resize_)(void*, std::size_t);
  /// Forward an element to the concrete container's insertion operation.
  void (*append_)(void*, T);

public:
  /// Bind a compatible mutable container by reference, preserving its storage ownership and failure
  /// behavior.
  template <class V>
    requires(!std::is_same_v<std::remove_cvref_t<V>, WorkspaceOutput>)
  WorkspaceOutput(V& v)
      : value_(&v),
        data_([](void* p) { return static_cast<V*>(p)->data(); }),
        size_([](void* p) { return static_cast<V*>(p)->size(); }),
        capacity_([](void* p) { return static_cast<V*>(p)->capacity(); }),
        reserve_([](void* p, std::size_t n) { static_cast<V*>(p)->reserve(n); }),
        resize_([](void* p, std::size_t n) { static_cast<V*>(p)->resize(n); }),
        append_([](void* p, T x) { static_cast<V*>(p)->push_back(x); }) {}

  /// Return the current number of elements in the borrowed output.
  std::size_t size() const { return size_(value_); }

  /// Return the borrowed container's current capacity in elements.
  std::size_t capacity() const { return capacity_(value_); }

  /// Borrow the last element for mutation, requiring nonempty output.
  T& back() { return data_(value_)[size() - 1]; }

  /// Request capacity for at least the given total element count, propagating any fixed-limit
  /// failure.
  void reserve(std::size_t n) { reserve_(value_, n); }

  /// Set the underlying length, allowing callers to restore a previous count on rollback.
  void resize(std::size_t n) { resize_(value_, n); }

  /// Append one value and propagate growth or capacity errors from the destination.
  void push_back(T value) { append_(value_, value); }
};
}  // namespace mmltk::common::types
