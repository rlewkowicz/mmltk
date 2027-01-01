#include "common/types/container_utils.h"
#include "cpu_affinity.h"
#ifndef _GNU_SOURCE
/// Request GNU extensions for dynamically sized CPU masks and per-thread affinity calls.
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cstddef>
#include <new>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace mmltk::common::system {
namespace {
/// Reserve room for at least one CPU and reject requests whose word rounding could overflow.
std::size_t checked_cpu_count(std::size_t requested) {
  if (requested > std::numeric_limits<std::size_t>::max() - (sizeof(unsigned long) * CHAR_BIT - 1U))
    throw std::bad_alloc();
  return std::max<std::size_t>(1, requested);
}

/// Return the token view without leading or trailing whitespace.
std::string_view trim_ascii(std::string_view value) {
  size_t begin = 0;
  while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return value.substr(begin, end - begin);
}

/// Parse one complete nonnegative decimal CPU identifier or throw for missing or malformed input.
int parse_cpu_id(std::string_view token) {
  token = trim_ascii(token);
  if (token.empty()) {
    throw std::runtime_error("cpu affinity token must not be empty");
  }
  int value = -1;
  // CLEANUP-IGNORE: Unrelated CPU and mask parsers form a from_chars range before distinct validation and error policies.
  const char* begin = token.data();
  const char* end = token.data() + token.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc() || ptr != end || value < 0) {
    throw std::runtime_error("invalid cpu affinity token: " + std::string(token));
  }
  return value;
}

/// Estimate initial affinity mask size from configured processors, falling back to CPU_SETSIZE.
size_t configured_cpu_count() {
  const long configured = ::sysconf(_SC_NPROCESSORS_CONF);
  if (configured > 0) {
    return static_cast<size_t>(configured);
  }
  return CPU_SETSIZE;
}
}  // namespace

void CpuAffinity::Deleter::operator()(cpu_set_t* mask) const noexcept {
  CPU_FREE(mask);
}

CpuAffinity::CpuAffinity(std::size_t requested)
    : requested_(checked_cpu_count(requested)),
      bytes_(CPU_ALLOC_SIZE(requested_)),
      mask_(CPU_ALLOC(requested_)) {
  if (!mask_)
    throw std::bad_alloc();
  CPU_ZERO_S(bytes_, mask_.get());
}

CpuAffinity CpuAffinity::capture(std::size_t initial, std::size_t limit, const char* operation) {
  for (auto size = std::max<std::size_t>(1, initial);; size *= 2U) {
    CpuAffinity mask(size);
    const int error = mask.try_capture();
    if (!error)
      return mask;
    if (error != EINVAL || size > limit / 2U)
      throw std::system_error(error, std::generic_category(), operation);
  }
}

int CpuAffinity::try_capture() noexcept {
  return ::sched_getaffinity(0, bytes_, mask_.get()) == 0 ? 0 : errno;
}

void CpuAffinity::recapture() {
  if (const int error = try_capture())
    throw std::system_error(error, std::generic_category(), "capture thread affinity");
}

void CpuAffinity::assign(std::span<const int> cpus) {
  for (const auto cpu : cpus)
    if (cpu < 0 || static_cast<std::size_t>(cpu) >= requested_)
      throw std::invalid_argument("worker affinity CPU is invalid");
  CPU_ZERO_S(bytes_, mask_.get());
  for (const auto cpu : cpus)
    CPU_SET_S(static_cast<std::size_t>(cpu), bytes_, mask_.get());
}

void CpuAffinity::apply() const {
  const int error = ::pthread_setaffinity_np(::pthread_self(), bytes_, mask_.get());
  if (error)
    throw std::system_error(error, std::generic_category(), "set thread affinity");
}

std::size_t CpuAffinity::capacity() const noexcept {
  return bytes_ * CHAR_BIT;
}

std::size_t CpuAffinity::count() const noexcept {
  return static_cast<std::size_t>(CPU_COUNT_S(bytes_, mask_.get()));
}

std::vector<int> CpuAffinity::cpus() const {
  std::vector<int> result;
  result.reserve(count());
  for (std::size_t cpu = 0; cpu < capacity(); ++cpu)
    if (CPU_ISSET_S(cpu, bytes_, mask_.get()))
      result.push_back(static_cast<int>(cpu));
  return result;
}

bool CpuAffinity::operator==(const CpuAffinity& other) const noexcept {
  return bytes_ == other.bytes_ && CPU_EQUAL_S(bytes_, mask_.get(), other.mask_.get());
}

std::vector<int> allowed_cpu_set() {
  auto cpus = CpuAffinity::capture(configured_cpu_count(), std::numeric_limits<std::size_t>::max(),
                                   "sched_getaffinity failed")
                  .cpus();
  if (cpus.empty())
    throw std::runtime_error("current affinity mask does not allow any CPUs");
  return cpus;
}

std::vector<int> parse_cpu_list(const std::string& spec) {
  std::vector<int> cpus;
  const std::string_view spec_view{spec};
  size_t cursor = 0;
  while (cursor <= spec_view.size()) {
    size_t next = spec.find(',', cursor);
    if (next == std::string::npos) {
      next = spec_view.size();
    }
    std::string_view token = spec_view.substr(cursor, next - cursor);
    token = trim_ascii(token);
    if (!token.empty()) {
      const size_t dash = token.find('-');
      if (dash == std::string::npos) {
        cpus.push_back(parse_cpu_id(token));
      } else {
        const int begin = parse_cpu_id(token.substr(0, dash));
        const int end = parse_cpu_id(token.substr(dash + 1));
        if (begin > end) {
          throw std::runtime_error("cpu affinity range start exceeds end: " + std::string(token));
        }
        for (int cpu = begin;; ++cpu) {
          cpus.push_back(cpu);
          if (cpu == end)
            break;
        }
      }
    }
    if (next == spec.size()) {
      break;
    }
    cursor = next + 1;
  }
  mmltk::common::sort_unique(cpus);
  if (cpus.empty()) {
    throw std::runtime_error("cpu affinity list must not be empty");
  }
  return cpus;
}

std::vector<int> resolve_cpu_affinity(const std::string& spec) {
  std::vector<int> allowed = allowed_cpu_set();
  if (spec.empty()) {
    return allowed;
  }
  std::vector<int> requested = parse_cpu_list(spec);
  for (const int cpu : requested) {
    if (!std::binary_search(allowed.begin(), allowed.end(), cpu)) {
      throw std::runtime_error("cpu " + std::to_string(cpu) +
                               " is outside the current allowed cpuset " +
                               format_cpu_list(allowed));
    }
  }
  return requested;
}

std::string format_cpu_list(const std::vector<int>& cpus) {
  if (cpus.empty()) {
    return "";
  }
  std::string formatted;
  size_t index = 0;
  while (index < cpus.size()) {
    const int first = cpus[index];
    int last = first;
    while (index + 1 < cpus.size() && cpus[index + 1] == last + 1) {
      ++index;
      last = cpus[index];
    }
    if (!formatted.empty()) {
      formatted.push_back(',');
    }
    formatted += std::to_string(first);
    if (first != last) {
      formatted.push_back('-');
      formatted += std::to_string(last);
    }
    ++index;
  }
  return formatted;
}

void pin_thread_to_cpu(const std::vector<int>& cpus, size_t worker_index) {
  std::vector<int> fallback;
  const std::vector<int>& targets = cpus.empty() ? (fallback = allowed_cpu_set(), fallback) : cpus;
  if (targets.empty()) {
    throw std::runtime_error("pin_thread_to_cpu requires at least one CPU");
  }
  set_thread_affinity({targets[worker_index % targets.size()]});
}

void set_thread_affinity(const std::vector<int>& cpus) {
  if (cpus.empty() || std::ranges::any_of(cpus, [](int cpu) { return cpu < 0; }))
    throw std::invalid_argument("thread affinity requires valid CPUs");
  CpuAffinity mask(static_cast<std::size_t>(*std::ranges::max_element(cpus)) + 1U);
  mask.assign(cpus);
  mask.apply();
  const auto expected = mask.cpus();
  if (allowed_cpu_set() != expected)
    throw std::runtime_error("effective thread affinity differs from request");
}

void set_thread_name(const std::string& name) {
  if (name.empty()) {
    return;
  }
  std::array<char, 16> buffer{};
  const size_t count = std::min(name.size(), buffer.size() - 1);
  std::copy_n(name.data(), count, buffer.data());
  const int rc = ::pthread_setname_np(::pthread_self(), buffer.data());
  if (rc != 0) {
    throw std::system_error(rc, std::generic_category(), "pthread_setname_np failed");
  }
}
}  // namespace mmltk::common::system
