#include "detail/workspace_surface_import_channel.h"
#include "common/io/random_fill.h"
#include "common/types/container_utils.h"
#include "common/io/socket_message.h"
#include "presentation_system.h"
#ifndef _GNU_SOURCE
/// Enable Linux peer credentials and extended socket interfaces.
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include "common/io/file_memory.h"
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#include "common/io/noexcept_io.h"
#include "common/io/scoped_fd.h"
import mmltk.common.logging.mmltk_logging;
#include "abi/workspace_frame_signal.h"

namespace mmltk::controller::presentation {
/// Own received and duplicated descriptors through all protocol failure paths.
using mmltk::common::io::ScopedFd;

contracts::DiagnosticWorkspace workspace_source_diagnostic(
    const workspace_surface_import::Record& record) noexcept {
  // CLEANUP-IGNORE: Workspace diagnostic projection has no shared fields or behavior with RF-DETR model preset construction.
  return {.workspace_source_high = record.id_high,
          .workspace_source_low = record.id_low,
          .workspace_allocation = record.allocation_identity,
          .workspace_arena_high = record.arena_high,
          .workspace_arena_low = record.arena_low,
          .workspace_bytes = record.size,
          .workspace_pitch = record.stride,
          .workspace_width = record.width,
          .workspace_height = record.height,
          .direct_sampling = record.direct_sampling != 0U};
}

namespace {
/// Interpret shell rejections using the frozen failure vocabulary.
using workspace_surface_import::FailureCode;
/// Select channel actions from the shared wire discriminator.
using workspace_surface_import::Opcode;
/// Use the canonical packet layout for both socket directions.
using workspace_surface_import::Record;
/// Ancillary byte budget for all allocation handles including optional backing.
constexpr std::size_t kControlBytes =
    CMSG_SPACE(sizeof(int) * workspace_surface_import::kMaximumDescriptorCount);
static_assert(CMSG_SPACE(sizeof(int) * workspace_surface_import::kMaximumDescriptorCount) <=
              kControlBytes);

/// Observe borrowed descriptors through existing stderr diagnostics without extending their
/// lifetime.
void trace_memory_descriptor(const char* event, const Record& record, int peer,
                             int descriptor) noexcept {
  const auto* trace = std::getenv("MMLTK_GUI_TRACE_FILE");
  if (!trace || !*trace)
    return;
  const int saved_errno = errno;
  ucred credentials{};
  socklen_t length = sizeof(credentials);
  const int peer_status = ::getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &credentials, &length);
  const bool peer_known = peer_status == 0 && length == sizeof(credentials);
  struct stat metadata{};
  const int stat_status = ::fstat(descriptor, &metadata);
  const int stat_errno = stat_status == 0 ? 0 : errno;
  char uuid[33]{};
  constexpr char hex[] = "0123456789abcdef";
  for (std::size_t index = 0; index < sizeof(record.device_uuid); ++index) {
    uuid[index * 2] = hex[record.device_uuid[index] >> 4];
    uuid[index * 2 + 1] = hex[record.device_uuid[index] & 15];
  }
  char output[2048];
  const int bytes = std::snprintf(
      output, sizeof(output),
      "{\"event\":\"presentation.workspace.%s\",\"source\":\"%016llx%016llx\",\"surface\":\"%"
      "016llx%016llx\","
      "\"workspace_allocation\":%llu,\"native_process_id\":%ld,\"browser_process_id\":%ld,"
      "\"peer_credentials_known\":%s,\"channel_descriptor\":%d,\"workspace_descriptor\":%d,"
      "\"descriptor_count\":%u,\"memory_descriptor_index\":%zu,\"descriptor_transport\":\"SCM_"
      "RIGHTS\","
      "\"device_uuid\":\"%s\",\"device_incarnation\":%llu,\"memory_size\":%llu,\"row_pitch\":%llu,"
      "\"image_offset\":%llu,\"capacity_width\":%u,\"capacity_height\":%u,\"dedicated\":%u,"
      "\"record_bytes\":%zu,\"fd_stat_status\":%d,\"fd_stat_errno\":%d,"
      "\"fd_dev\":%llu,\"fd_ino\":%llu,\"fd_rdev\":%llu,\"fd_mode\":%u,\"fd_size\":%lld,"
      "\"fd_identity_scope\":\"metadata_only_not_gpu_allocation_identity\"}\n",
      event, static_cast<unsigned long long>(record.id_high),
      static_cast<unsigned long long>(record.id_low),
      static_cast<unsigned long long>(record.arena_high),
      static_cast<unsigned long long>(record.arena_low),
      static_cast<unsigned long long>(record.allocation_identity), static_cast<long>(::getpid()),
      peer_known ? static_cast<long>(credentials.pid) : 0L, peer_known ? "true" : "false", peer,
      descriptor, record.descriptors, workspace_surface_import::kReadyMemoryDescriptor, uuid,
      static_cast<unsigned long long>(record.device_incarnation),
      static_cast<unsigned long long>(record.size), static_cast<unsigned long long>(record.stride),
      static_cast<unsigned long long>(record.offset), record.width, record.height, record.dedicated,
      sizeof(record), stat_status, stat_errno, static_cast<unsigned long long>(metadata.st_dev),
      static_cast<unsigned long long>(metadata.st_ino),
      static_cast<unsigned long long>(metadata.st_rdev),
      static_cast<unsigned int>(metadata.st_mode), static_cast<long long>(metadata.st_size));
  // CLEANUP-IGNORE: Separate low-level diagnostic records preserve ambient errno after a bounded stderr write; record format and ownership differ.
  if (bytes > 0 && static_cast<std::size_t>(bytes) < sizeof(output))
    mmltk::common::io::write_all_noexcept(STDERR_FILENO, {output, static_cast<std::size_t>(bytes)});
  errno = saved_errno;
}

/// Replace the socket path with a listener restricted to the same user or return a failure reason.
[[nodiscard]] bool bind_listener(const int fd, const std::filesystem::path& path,
                                 std::string& error) {
  sockaddr_un address{};
  const std::string native = path.string();
  if (native.empty() || native.size() >= sizeof(address.sun_path)) {
    error = "workspace import socket path is out of range";
    return false;
  }
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, native.data(), native.size());
  ::unlink(native.c_str());
  if (::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
    error = "workspace import socket bind failed";
    return false;
  }
  // The shell runs as the same user; nothing else may connect.
  if (::chmod(native.c_str(), S_IRUSR | S_IWUSR) != 0) {
    error = "workspace import socket permissions could not be restricted";
    return false;
  }
  if (::listen(fd, 1) != 0) {
    error = "workspace import socket listen failed";
    return false;
  }
  return true;
}
}  // namespace

WorkspaceSurfaceImportId WorkspaceSurfaceImportId::generate() {
  WorkspaceSurfaceImportId id;
  do {
    std::array<std::uint64_t, 2U> words{};
    if (common::io::fill_random(std::as_writable_bytes(std::span{words})) !=
        common::io::RandomFillResult::Complete)
      throw std::system_error(errno, std::generic_category(),
                              "workspace import capability generation failed");
    id = {.high = words[0], .low = words[1]};
  } while (!id);
  return id;
}

WorkspaceSurfaceFrameSignal& WorkspaceSurfaceFrameSignal::operator=(
    WorkspaceSurfaceFrameSignal&& other) noexcept {
  // Replacement has the same release order as destruction.
  region_ = std::move(other.region_);
  descriptor_ = std::move(other.descriptor_);
  return *this;
}

WorkspaceSurfaceFrameSignal WorkspaceSurfaceFrameSignal::create() {
  WorkspaceSurfaceFrameSignal result;
  constexpr std::size_t kSignalBytes = detail::kWorkspaceFrameMappingBytes;
  auto descriptor = common::io::create_sized_memfd("mmltk-workspace-frame", kSignalBytes);
  if (!descriptor) {
    const auto [stage, error] = descriptor.error();
    throw std::system_error(error, std::generic_category(),
                            stage == common::io::MemfdFailure::Stage::Create
                                ? "workspace frame signal memfd creation failed"
                                : "workspace frame signal sizing failed");
  }
  result.descriptor_ = std::move(*descriptor);
  auto mapping = common::io::MappedByteRegion::map_shared(result.descriptor(), kSignalBytes);
  if (!mapping)
    throw std::system_error(mapping.error(), std::generic_category(),
                            "workspace frame signal mapping failed");
  result.region_ = std::move(*mapping);
  *result.mapping() = {};
  if (const int error = common::io::seal_memfd_size(result.descriptor()))
    throw std::system_error(error, std::generic_category(),
                            "workspace frame signal sealing failed");
  return result;
}

int WorkspaceSurfaceFrameSignal::descriptor() const noexcept {
  return descriptor_.get();
}

detail::WorkspaceFrameSignal* WorkspaceSurfaceFrameSignal::mapping() const noexcept {
  return static_cast<detail::WorkspaceFrameSignal*>(region_.address());
}

std::string WorkspaceSurfaceImportId::to_string() const {
  if (!*this) {
    return {};
  }
  std::ostringstream stream;
  stream << std::hex << std::setfill('0') << std::setw(16) << high << std::setw(16) << low;
  return stream.str();
}

/// Tracks one browser peer and preserves resource custody across nonblocking socket operations.
struct WorkspaceSurfaceImportChannel::Impl {
  /// Limit the ledger to 256 admissions including retirements awaiting consumption.
  static constexpr std::size_t kLedgerCapacity = 256U;
  /// Bound the immediate outbound queue at 32 records before applying backpressure.
  static constexpr std::size_t kPendingRecordCapacity = 32U;
  /// Distinguishes unobserved disconnection from a connection eligible for replacement.
  enum class PeerEpochState : std::uint8_t {
    /// The listener can admit an expected browser.
    Accepting,
    /// A peer owns the current protocol session.
    Connected,
    /// Disconnection still needs reporting to presentation.
    ClosedPendingObservation,
    /// Disconnection has been consumed or the session failed irreversibly.
    ClosedObserved,
  };
  /// Use the caller-visible withdrawal states inside the admission ledger.
  using Progress = WorkspaceSurfaceWithdrawalProgress;

  /// Tracks one capability until the owner consumes its retirement.
  struct AdmissionRecord {
    /// Validated outbound description retained for matching replies.
    Record request{};
    /// Native lifetime returned with the eventual retirement.
    std::uint64_t generation = 0U;
    /// Selection identity used only to correlate admission diagnostics.
    std::uint64_t selection_generation = 0U;
    /// Observed image version attached to diagnostic records.
    std::uint64_t frame_revision = 0U;
    /// The entire request reached the socket.
    bool written = false;
    /// The shell supplied a response for this admission.
    bool replied = false;
    /// Current release progress, absent while the capability remains active.
    std::optional<Progress> withdrawal{};
    /// The shell detached this destination from its graphics device.
    bool binding_retired = false;
    /// Exact outstanding source read awaiting release and settlement.
    std::optional<WorkspaceReadIdentity> acquired{};
    /// The shell submitted the final ownership transfer for this read.
    bool release_submitted = false;
    /// Most recent transfer number used to reject replayed acquisitions.
    std::uint64_t last_transfer = 0U;

    /// Extract the capability from the retained wire request.
    [[nodiscard]] WorkspaceSurfaceImportId id() const noexcept {
      return {request.id_high, request.id_low};
    }

    /// Distinguish page destinations from producer allocations.
    [[nodiscard]] bool arena() const noexcept { return request.opcode == Opcode::Arena; }

    /// Check whether the drop reached the outbound queue.
    [[nodiscard]] bool submitted() const noexcept { return withdrawal == Progress::Submitted; }

    /// Check whether retirement awaits consumption by presentation.
    [[nodiscard]] bool retired() const noexcept { return withdrawal == Progress::Retired; }
  };

  /// Owns one outbound packet and duplicated handles across blocked writes.
  struct PendingRecord {
    /// Wire payload sent atomically with its ancillary data.
    Record record{};
    /// Handle copies released after transmission or queue cancellation.
    std::array<ScopedFd, workspace_surface_import::kMaximumDescriptorCount> descriptors{};
    /// Valid prefix of the descriptor array for this operation.
    std::size_t descriptor_count = 0U;
  };

  /// Optional sink for allocation and socket observations.
  VisualDiagnosticSink diagnostics{};

  /// Reserve admission and transport storage before accepting a peer.
  explicit Impl(const VisualDiagnosticSink sink) : diagnostics(sink) {
    outcomes.reserve(kLedgerCapacity);
    retirements.reserve(kLedgerCapacity);
    renderer_presentations.reserve(kLedgerCapacity);
    pending.reserve(kPendingRecordCapacity);
    admitted.reserve(kLedgerCapacity);
    pending_withdrawals.reserve(2U * kLedgerCapacity);
  }

  /// Borrow a matching ledger entry including unconsumed retirements, or return null.
  [[nodiscard]] AdmissionRecord* find_admission(const WorkspaceSurfaceImportId id) noexcept {
    return mmltk::common::find_by_member(admitted, id, &AdmissionRecord::id);
  }

  /// Borrow a matching entry unless already retired.
  [[nodiscard]] AdmissionRecord* active_admission(const WorkspaceSurfaceImportId id) noexcept {
    auto* admission = find_admission(id);
    return admission && !admission->retired() ? admission : nullptr;
  }

  /// Queue the exact retirement and reserve its capability until consumption, failing the session
  /// on overflow.
  [[nodiscard]] bool settle_retirement(AdmissionRecord& admission, const char* overflow) {
    if (retirements.size() >= kLedgerCapacity) {
      fail(overflow);
      return false;
    }
    retirements.push_back({admission.id(), admission.generation});
    // Keep the capability occupied until presentation consumes this retirement.
    admission.withdrawal = Progress::Retired;
    return true;
  }

  /// Filesystem address removed on channel close.
  std::filesystem::path path;
  /// Owns the Unix socket accepting the next browser connection.
  ScopedFd listener;
  /// Owns the current browser’s connection when present.
  ScopedFd peer;
  /// Process group permitted to claim the channel, negative when unrestricted.
  pid_t expected_process_group = -1;
  /// Allocation replies waiting to transfer ownership to presentation.
  std::vector<WorkspaceSurfaceImportOutcome> outcomes;
  /// Ring holding ordered acquisition and release receipts for admitted reads.
  std::array<Record, 2U * kLedgerCapacity> source_transitions{};
  /// Position of the next unread source receipt.
  std::size_t next_source_transition = 0U;
  /// Occupied entries in the transition ring.
  std::size_t source_transition_count = 0U;

  /// Append one receipt after the caller checks ring capacity.
  void push_source_transition(const Record& record) {
    source_transitions[(next_source_transition + source_transition_count) %
                       source_transitions.size()] = record;
    ++source_transition_count;
  }

  // CLEANUP-IGNORE: Transport queues track protocol custody, unlike the shell's independently typed system owners.
  /// Last admitted arena used to route source withdrawal across allocation changes.
  WorkspaceSurfaceImportId binding_route{};
  /// Latest binding generation reported by the active peer.
  std::uint64_t graphics_generation{};
  /// The current peer reports a usable graphics binding.
  bool graphics_bound{};
  /// Coalesced mailbox availability notice awaiting consumption.
  std::optional<WorkspaceSurfaceImportId> capacity_wake;
  /// Completed drops that still reserve their capability keys.
  std::vector<WorkspaceSurfaceRetired> retirements;
  /// Tracks occupied page samples until matching completion.
  std::vector<WorkspaceRendererPresentation> renderer_presentations;
  /// Ordered outbound packets retained during socket backpressure.
  std::vector<PendingRecord> pending;
  /// Live capability ledger including retirements awaiting consumption.
  std::vector<AdmissionRecord> admitted;
  /// Deferred drops and source cutoffs awaiting outbound space.
  std::vector<Record> pending_withdrawals;
  /// First unrecoverable transport or framing error.
  std::optional<std::string> terminal;
  /// Connection state controlling admission and one-shot loss reporting.
  PeerEpochState peer_epoch = PeerEpochState::Accepting;

  /// Preserve the first transport failure and close the peer while presentation retains imports
  /// until Firefox settles.
  void fail(std::string reason) {
    if (!terminal.has_value()) {
      terminal = std::move(reason);
    }
    // Transport failure closes this peer and discards queued socket work.
    // Presentation releases its physical imports after Firefox settles.
    peer.reset();
    pending.clear();
    peer_epoch = PeerEpochState::ClosedObserved;
  }

  /// Close the peer and leave one loss notification for the owner.
  void lose_peer() noexcept {
    peer.reset();
    peer_epoch = PeerEpochState::ClosedPendingObservation;
  }

  /// Check peer credentials against the expected group when filtering browser restarts.
  [[nodiscard]] bool peer_is_expected(const int fd) const {
    if (expected_process_group < 0) {
      return true;
    }
    ucred credentials{};
    socklen_t length = sizeof(credentials);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length) != 0) {
      return false;
    }
    return ::getpgid(credentials.pid) == expected_process_group;
  }

  /// Reserve a valid admission with nonzero generation, terminating the channel on duplicate keys
  /// or a full ledger. The record declares the descriptor count for the shell to verify against the
  /// single ancillary array.
  [[nodiscard]] bool admit(Record record, const std::uint64_t generation,
                           const std::span<const int> descriptors,
                           const std::uint64_t selection_generation = 0U,
                           const std::uint64_t frame_revision = 0U) {
    const WorkspaceSurfaceImportId id{record.id_high, record.id_low};
    record.descriptors = static_cast<std::uint32_t>(descriptors.size());
    if (!id || generation == 0U || !workspace_surface_import::valid(record))
      return false;
    if (find_admission(id) || admitted.size() >= kLedgerCapacity) {
      fail("workspace capability admission is duplicate or exceeds capacity");
      return false;
    }
    auto& admission =
        admitted.emplace_back(AdmissionRecord{.request = record,
                                              .generation = generation,
                                              .selection_generation = selection_generation,
                                              .frame_revision = frame_revision});
    EmitAdmission(admission, VisualDiagnosticOperation::PresentationAdmissionEnqueued);
    if (send(record, descriptors))
      return true;
    admitted.pop_back();
    return false;
  }

  /// Queue one packet with duplicated handles in canonical order and try immediate transmission.
  [[nodiscard]] bool send(const Record& record, const std::span<const int> descriptors) {
    if (peer.get() < 0 || descriptors.size() != workspace_surface_import::descriptor_count(
                                                    record.opcode, record.source_epoch != 0)) {
      return false;
    }
    if (pending.size() >= kPendingRecordCapacity) {
      return false;
    }
    PendingRecord outbound{.record = record, .descriptor_count = descriptors.size()};
    outbound.record.descriptors = static_cast<std::uint32_t>(descriptors.size());
    for (std::size_t index = 0U; index < descriptors.size(); ++index) {
      int duplicate = -1;
      do {
        duplicate = ::fcntl(descriptors[index], F_DUPFD_CLOEXEC, 0);
      } while (duplicate < 0 && errno == EINTR);
      if (duplicate < 0) {
        fail("workspace import descriptor duplication failed");
        return false;
      }
      outbound.descriptors[index] = ScopedFd{duplicate};
    }
    pending.push_back(std::move(outbound));
    flush();
    return !terminal.has_value();
  }

  /// Correlate queueing or successful writes with the admission’s allocation and source facts.
  void EmitAdmission(const AdmissionRecord& admission, const VisualDiagnosticOperation operation) {
    diagnostics.Emit([&] {
      const auto id = admission.id();
      return VisualDiagnosticFact{
        .system = contracts::DiagnosticOwner::Presentation,
        .operation = admission.arena()
                         ? operation
                         : (operation == VisualDiagnosticOperation::PresentationAdmissionEnqueued
                                ? VisualDiagnosticOperation::PresentationSourceAdmissionEnqueued
                                : VisualDiagnosticOperation::PresentationSourceAdmissionWritten),
        .generation = admission.generation,
        .context = {
          .capacity_width = admission.request.width,
          .capacity_height = admission.request.height,
          .surface_high = id.high,
          .surface_low = id.low,
          .selection_generation = admission.selection_generation,
          .frame_revision = admission.frame_revision,
          .condition = static_cast<std::uint64_t>(PresentationCapabilityCondition::Admitted),
          .outcome = 1U,
          .allocation = {.allocation_generation = admission.generation},
          .workspace = admission.arena() ? contracts::DiagnosticWorkspace{}
                                         : workspace_source_diagnostic(admission.request)}};
    });
  }

  /// Send each packet with one descriptor array, retaining blocked writes and distinguishing
  /// disconnects from protocol failures.
  void flush() {
    while (peer.get() >= 0 && !pending.empty()) {
      PendingRecord& outbound = pending.front();
      iovec buffer{.iov_base = &outbound.record, .iov_len = sizeof(outbound.record)};
      std::array<int, workspace_surface_import::kMaximumDescriptorCount> descriptor_values{};
      for (std::size_t index = 0U; index < outbound.descriptor_count; ++index) {
        descriptor_values[index] = outbound.descriptors[index].get();
      }
      std::array<std::byte, kControlBytes> control{};
      msghdr message{};
      message.msg_iov = &buffer;
      message.msg_iovlen = 1;
      if (outbound.descriptor_count != 0U) {
        const std::size_t payload_bytes = sizeof(int) * outbound.descriptor_count;
        message.msg_control = control.data();
        message.msg_controllen = CMSG_SPACE(payload_bytes);
        cmsghdr* const header = CMSG_FIRSTHDR(&message);
        if (header == nullptr) {
          fail("workspace import control message could not be formed");
          return;
        }
        mmltk::common::io::write_socket_descriptors(
            *header, std::span{descriptor_values}.first(outbound.descriptor_count));
      }
      const ssize_t sent = ::sendmsg(peer.get(), &message, MSG_NOSIGNAL);
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return;
      }
      if (sent < 0 && (errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN ||
                       errno == ESHUTDOWN || errno == ECONNABORTED)) {
        lose_peer();
        return;
      }
      if (sent != static_cast<ssize_t>(sizeof(outbound.record))) {
        fail("workspace import channel write failed");
        return;
      }
      if (outbound.record.opcode == Opcode::Allocate || outbound.record.opcode == Opcode::Arena) {
        const WorkspaceSurfaceImportId id{
          .high = outbound.record.id_high,
          .low = outbound.record.id_low,
        };
        auto* admission = active_admission(id);
        if (!admission || admission->written) {
          fail("workspace capability admission is duplicate or exceeds capacity");
          return;
        }
        admission->written = true;
        EmitAdmission(*admission, VisualDiagnosticOperation::PresentationAdmissionWritten);
      }
      pending.erase(pending.begin());
    }
  }

  /// Suppress obsolete outcomes and capacity notices after accepting a physical drop.
  void submit_drop(AdmissionRecord& admission) {
    const auto id = admission.id();
    std::erase_if(outcomes,
                  [id](const WorkspaceSurfaceImportOutcome& outcome) { return outcome.id == id; });
    if (capacity_wake == id)
      capacity_wake.reset();
    admission.withdrawal = Progress::Submitted;
  }

  /// Submit immediately or retain in order and report insufficient capacity explicitly.
  Progress enqueue_withdrawal(Record record, AdmissionRecord* drop = nullptr) {
    if (pending_withdrawals.empty() && send(record, {})) {
      if (drop)
        submit_drop(*drop);
      return Progress::Submitted;
    }
    if (terminal || peer.get() < 0)
      return Progress::Invalid;
    if (pending_withdrawals.size() >= 2U * kLedgerCapacity)
      return Progress::Capacity;
    pending_withdrawals.push_back(record);
    if (drop)
      drop->withdrawal = Progress::Retained;
    return Progress::Retained;
  }

  /// Move deferred withdrawals to the socket queue in order while space permits.
  void promote_withdrawals() {
    while (!pending_withdrawals.empty() && pending.size() < kPendingRecordCapacity &&
           !terminal.has_value()) {
      const auto& record = pending_withdrawals.front();
      if (!send(record, {}))
        return;
      if (record.opcode == Opcode::Drop) {
        auto* admission = active_admission({record.id_high, record.id_low});
        if (!admission || admission->withdrawal != Progress::Retained) {
          fail("workspace import channel received an invalid retirement terminal");
          return;
        }
        submit_drop(*admission);
      }
      pending_withdrawals.erase(pending_withdrawals.begin());
    }
  }

  /// Read available packets, validate framing and custody transitions, and queue matching receipts.
  void drain() {
    while (peer.get() >= 0) {
      Record record{};
      iovec buffer{.iov_base = &record, .iov_len = sizeof(record)};
      std::array<std::byte, kControlBytes> control{};
      msghdr message{};
      message.msg_iov = &buffer;
      message.msg_iovlen = 1;
      message.msg_control = control.data();
      message.msg_controllen = control.size();
      const ssize_t read = ::recvmsg(peer.get(), &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
      if (read < 0) {
        if (errno == EINTR) {
          continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          return;
        }
        if (errno == ECONNRESET || errno == ENOTCONN || errno == ESHUTDOWN ||
            errno == ECONNABORTED) {
          lose_peer();
          return;
        }
        fail("workspace import channel read failed");
        return;
      }
      if (read == 0) {
        lose_peer();
        return;
      }
      std::array<ScopedFd, workspace_surface_import::kMaximumDescriptorCount> descriptors{};
      std::size_t descriptor_count = 0U;
      bool ancillary_valid = true;
      for (cmsghdr* header = CMSG_FIRSTHDR(&message); header != nullptr;
           header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS) {
          ancillary_valid = false;
          continue;
        }
        if (header->cmsg_len < CMSG_LEN(0U)) {
          ancillary_valid = false;
          continue;
        }
        const std::size_t bytes = header->cmsg_len - CMSG_LEN(0U);
        if (bytes % sizeof(int) != 0U) {
          ancillary_valid = false;
        }
        const std::size_t count = bytes / sizeof(int);
        const auto* values = reinterpret_cast<const int*>(CMSG_DATA(header));
        for (std::size_t index = 0U; index < count; ++index) {
          if (descriptor_count >= descriptors.size()) {
            ::close(values[index]);
          } else {
            descriptors[descriptor_count++] = ScopedFd{values[index]};
          }
        }
      }
      if (read != static_cast<ssize_t>(sizeof(record)) ||
          (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 || !ancillary_valid ||
          !workspace_surface_import::valid(record) || descriptor_count != record.descriptors) {
        fail("workspace import channel framing is invalid");
        return;
      }
      const WorkspaceSurfaceImportId id{.high = record.id_high, .low = record.id_low};
      if (record.opcode == Opcode::BindingChanged) {
        const bool bound = record.code == 1U;
        if ((bound && record.id_low <= graphics_generation) ||
            (!bound && (!graphics_bound || record.id_low != graphics_generation))) {
          fail("workspace graphics binding transition is stale or duplicate");
          return;
        }
        graphics_generation = record.id_low;
        graphics_bound = bound;
        continue;
      }
      auto* admission = active_admission(id);
      if (admission && !admission->written) {
        fail("workspace import channel received an unknown or duplicate outcome");
        return;
      }
      if (record.opcode == Opcode::BindingRetired) {
        if (!admission || !admission->arena() || admission->binding_retired ||
            source_transition_count == source_transitions.size()) {
          fail("workspace binding retirement is unknown or exceeds capacity");
          return;
        }
        admission->binding_retired = true;
        push_source_transition(record);
        continue;
      }
      if (record.opcode == Opcode::Acquired) {
        if (!admission || admission->arena() || !admission->replied ||
            source_transition_count == source_transitions.size() || admission->acquired ||
            record.offset <= admission->last_transfer) {
          fail("workspace acquisition is unknown, duplicate, or exceeds capacity");
          return;
        }
        admission->acquired = WorkspaceReadIdentity::decode(record);
        admission->last_transfer = record.offset;
        push_source_transition(record);
        continue;
      }
      if (record.opcode == Opcode::ReleaseSubmitted) {
        if (!admission || !admission->acquired || admission->release_submitted ||
            source_transition_count == source_transitions.size()) {
          fail(
              "workspace release submission is unknown, premature, duplicate, or exceeds capacity");
          return;
        }
        if (*admission->acquired != WorkspaceReadIdentity::decode(record)) {
          fail("workspace release submission does not match the exact acquisition");
          return;
        }
        admission->release_submitted = true;
        push_source_transition(record);
        continue;
      }
      if (record.opcode == Opcode::Retired) {
        constexpr auto invalid = "workspace import channel received an invalid retirement terminal";
        if (!admission || !admission->submitted() || !admission->replied || admission->acquired ||
            (admission->arena() &&
             std::ranges::any_of(renderer_presentations, [id](const auto& presentation) {
               return presentation.resource == id;
             }))) {
          fail(invalid);
          return;
        }
        if (!settle_retirement(*admission, invalid))
          return;
        continue;
      }
      if (record.opcode == Opcode::Available || record.opcode == Opcode::Presented ||
          record.opcode == Opcode::Completed) {
        // Withdrawal retains the admission until Retired. Progress
        // already queued ahead of Drop still reconciles against the
        // exact sample ledger during that interval.
        if (!admission || !admission->arena() || !admission->replied) {
          fail("workspace import channel received renderer progress for an inactive capability");
          return;
        }
        const WorkspaceRendererPresentation presentation{
          .resource = id,
          .generation = admission->generation,
          .layer = static_cast<WorkspacePresentationLayer>((record.code - 1U) / 2U),
          .slot = (record.code - 1U) % 2U,
          .content = {.session = record.stride, .sequence = record.size},
          .presentation_revision = record.presentation_revision,
        };
        if (record.opcode == Opcode::Presented) {
          if (renderer_presentations.size() >= kLedgerCapacity ||
              std::ranges::find(renderer_presentations, presentation) !=
                  renderer_presentations.end()) {
            fail("workspace renderer presentation ledger rejected a duplicate or overflow");
            return;
          }
          renderer_presentations.push_back(presentation);
          continue;
        }
        if (record.opcode == Opcode::Completed) {
          const auto active = std::ranges::find(renderer_presentations, presentation);
          if (active == renderer_presentations.end()) {
            fail("workspace renderer completed an unknown presentation");
            return;
          }
          if (active != renderer_presentations.end() - 1) {
            *active = renderer_presentations.back();
          }
          renderer_presentations.pop_back();
          if (!admission->submitted())
            capacity_wake = id;
          continue;
        }
        if (admission->submitted()) {
          continue;
        }
        capacity_wake = id;
        continue;
      }
      if (!admission || admission->replied) {
        fail("workspace import channel received an unknown or duplicate outcome");
        return;
      }
      if ((record.opcode == Opcode::Ready && admission->arena()) ||
          (record.opcode == Opcode::ArenaReady && !admission->arena())) {
        fail("workspace import channel received an outcome for the wrong capability role");
        return;
      }
      if (record.opcode == Opcode::Ready) {
        auto expected = admission->request;
        expected.opcode = Opcode::Ready;
        expected.descriptors = workspace_surface_import::kReadyDescriptorCount;
        if (record != expected) {
          fail("workspace allocation reply changed its immutable request layout");
          return;
        }
      }
      if (record.opcode == Opcode::Failed &&
          static_cast<FailureCode>(record.code) == FailureCode::Layout) {
        const std::uint64_t row_bytes = static_cast<std::uint64_t>(admission->request.width) * 4U;
        constexpr std::uint64_t kMaximumObjectBytes =
            static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max());
        const bool layout_is_bounded =
            admission->request.height != 0U && record.stride >= row_bytes &&
            record.stride <= std::numeric_limits<std::size_t>::max() / admission->request.height &&
            record.size >= record.stride * admission->request.height &&
            record.size <= std::numeric_limits<std::size_t>::max() &&
            record.size <= kMaximumObjectBytes;
        if (!layout_is_bounded) {
          fail("workspace import channel received an invalid or overflowing layout requirement");
          return;
        }
      }
      if (record.opcode != Opcode::Ready && record.opcode != Opcode::ArenaReady &&
          record.opcode != Opcode::Failed) {
        fail("workspace import channel received an opcode outside the import outcome boundary");
        return;
      }
      admission->replied = true;
      if (admission->submitted()) {
        // Ready may already be queued ahead of Drop. Validate it and
        // close anything it carried here; retain the tombstone so any
        // availability queued after that outcome but ahead of Drop is
        // also discarded. A withdrawn capability must never re-enter
        // the display system or reset recovery state.
        if (record.opcode == Opcode::Failed &&
            !settle_retirement(
                *admission, "workspace import retirement outcomes exceeded their bounded ledger"))
          return;
        continue;
      }
      if (outcomes.size() >= kLedgerCapacity) {
        fail("workspace import outcomes exceeded their bounded ledger");
        return;
      }
      auto& outcome = outcomes.emplace_back();
      outcome.id = id;
      if (record.opcode == Opcode::Failed) {
        outcome.failure = static_cast<FailureCode>(record.code);
        outcome.required_stride = record.stride;
        outcome.required_size = record.size;
        continue;
      }
      outcome.imported = true;
      outcome.layout = record;
      if (record.opcode == Opcode::Ready) {
        trace_memory_descriptor(
            "descriptor_received", record, peer.get(),
            descriptors[workspace_surface_import::kReadyMemoryDescriptor].get());
        outcome.memory_descriptor =
            std::move(descriptors[workspace_surface_import::kReadyMemoryDescriptor]);
        outcome.timeline_descriptor =
            std::move(descriptors[workspace_surface_import::kReadyTimelineDescriptor]);
      }
    }
  }
};

WorkspaceSurfaceImportChannel::WorkspaceSurfaceImportChannel(
    const std::filesystem::path& socket_path, const VisualDiagnosticSink diagnostics)
    : impl_(std::make_unique<Impl>(diagnostics)) {
  impl_->path = socket_path;
  impl_->listener = ScopedFd{::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
  if (impl_->listener.get() < 0) {
    throw std::system_error(errno, std::generic_category(),
                            "workspace import socket could not be created");
  }
  std::string error;
  if (!bind_listener(impl_->listener.get(), socket_path, error)) {
    throw std::system_error(errno, std::generic_category(), error);
  }
}

WorkspaceSurfaceImportChannel::~WorkspaceSurfaceImportChannel() {
  close();
}

void WorkspaceSurfaceImportChannel::close() noexcept {
  if (!impl_)
    return;
  reset_peer();
  impl_->listener.reset();
  if (!impl_->path.empty()) {
    ::unlink(impl_->path.c_str());
    impl_->path.clear();
  }
}

const std::filesystem::path& WorkspaceSurfaceImportChannel::socket_path() const noexcept {
  return impl_->path;
}

int WorkspaceSurfaceImportChannel::poll_fd() const noexcept {
  return impl_->peer.get() >= 0 ? impl_->peer.get() : impl_->listener.get();
}

bool WorkspaceSurfaceImportChannel::connected() const noexcept {
  return impl_->peer_epoch == Impl::PeerEpochState::Connected && impl_->peer.get() >= 0 &&
         !impl_->terminal.has_value();
}

std::uint64_t WorkspaceSurfaceImportChannel::binding_generation() const noexcept {
  return connected() && impl_->graphics_bound ? impl_->graphics_generation : 0U;
}

bool WorkspaceSurfaceImportChannel::wants_write() const noexcept {
  return connected() && (!impl_->pending.empty() || !impl_->pending_withdrawals.empty());
}

bool WorkspaceSurfaceImportChannel::claimable(const WorkspaceSurfaceImportId id) const noexcept {
  if (!connected())
    return false;
  const auto* admission = impl_->active_admission(id);
  return admission && admission->written && !admission->withdrawal;
}

bool WorkspaceSurfaceImportChannel::consume_peer_loss() noexcept {
  if (impl_->peer_epoch != Impl::PeerEpochState::ClosedPendingObservation)
    return false;
  impl_->peer_epoch = Impl::PeerEpochState::ClosedObserved;
  return true;
}

void WorkspaceSurfaceImportChannel::set_expected_process_group(const pid_t process_group) {
  // Naming a new process group is the host saying a replacement browser is
  // coming. Protocol terminals remain irreversible.
  impl_->expected_process_group = process_group;
}

void WorkspaceSurfaceImportChannel::reset_peer() noexcept {
  impl_->peer.reset();
  impl_->peer_epoch = Impl::PeerEpochState::Accepting;
  impl_->outcomes.clear();
  impl_->next_source_transition = 0U;
  impl_->source_transition_count = 0U;
  impl_->capacity_wake.reset();
  impl_->binding_route = {};
  impl_->graphics_generation = 0U;
  impl_->graphics_bound = false;
  impl_->retirements.clear();
  impl_->renderer_presentations.clear();
  impl_->pending.clear();
  impl_->admitted.clear();
  impl_->pending_withdrawals.clear();
}

bool WorkspaceSurfaceImportChannel::admit_arena(const WorkspaceSurfaceImportId id,
                                                const std::uint64_t generation,
                                                const std::uint32_t width,
                                                const std::uint32_t height,
                                                const std::uint64_t selection_generation,
                                                const std::uint64_t frame_revision) {
  if (!connected() || !impl_->admit(Record{.opcode = Opcode::Arena,
                                           .id_high = id.high,
                                           .id_low = id.low,
                                           .width = width,
                                           .height = height},
                                    generation, {}, selection_generation, frame_revision))
    return false;
  impl_->binding_route = id;
  return true;
}

bool WorkspaceSurfaceImportChannel::admit_source(Record record, const std::uint64_t generation,
                                                 const int frame_edge, const int frame_signal,
                                                 const int access_signal,
                                                 const std::uint64_t selection_generation,
                                                 const std::uint64_t frame_revision, int source) {
  if (!connected() || frame_edge < 0 || frame_signal < 0 || access_signal < 0)
    return false;
  record.opcode = Opcode::Allocate;
  if ((record.source_epoch != 0) != (source >= 0))
    return false;
  std::array<int, workspace_surface_import::kMaximumDescriptorCount> descriptors{};
  descriptors[workspace_surface_import::kAllocateFrameEdgeDescriptor] = frame_edge;
  descriptors[workspace_surface_import::kAllocateFrameSignalDescriptor] = frame_signal;
  descriptors[workspace_surface_import::kAllocateAccessDescriptor] = access_signal;
  descriptors[workspace_surface_import::kAllocateSourceDescriptor] = source;
  const auto count = workspace_surface_import::descriptor_count(record.opcode, source >= 0);
  return impl_->admit(record, generation, std::span{descriptors}.first(count), selection_generation,
                      frame_revision);
}

bool WorkspaceSurfaceImportChannel::read_settled(const WorkspaceReadIdentity read) {
  if (!connected() || !read.valid())
    return false;
  const auto& [id, sample, transfer_sequence] = read;
  const auto& [content, revision] = sample;
  auto* admission = impl_->active_admission(id);
  if (!admission || admission->arena() || !admission->replied || admission->acquired != read ||
      !admission->release_submitted)
    return false;
  for (std::size_t index = 0U; index != impl_->source_transition_count; ++index) {
    const auto& pending = impl_->source_transitions[(impl_->next_source_transition + index) %
                                                    impl_->source_transitions.size()];
    if (pending.id_high == id.high && pending.id_low == id.low)
      return false;
  }
  if (!impl_->send(Record{.opcode = Opcode::ReadSettled,
                          .id_high = id.high,
                          .id_low = id.low,
                          .stride = content.session,
                          .size = content.sequence,
                          .presentation_revision = revision,
                          .offset = transfer_sequence},
                   {}))
    return false;
  admission->acquired.reset();
  admission->release_submitted = false;
  return true;
}

bool WorkspaceSurfaceImportChannel::withdraw_visible(PresentationSourceIdentity source,
                                                     std::uint64_t withdrawn_product_revision) {
  const auto route = impl_->binding_route;
  const Record record{.opcode = Opcode::WithdrawVisible,
                      .id_high = route.high,
                      .id_low = route.low,
                      .stride = presentation_source_session(source.kind),
                      .code = source.instance,
                      .withdrawn_product_revision = withdrawn_product_revision};
  if (!source.valid() || !workspace_surface_import::valid(record))
    return false;
  const auto coalesce = [&](Record& prior) {
    if (prior.opcode != Opcode::WithdrawVisible || prior.stride != record.stride ||
        prior.code != record.code)
      return false;
    prior.withdrawn_product_revision =
        std::max(prior.withdrawn_product_revision, withdrawn_product_revision);
    return true;
  };
  for (auto& waiting : impl_->pending_withdrawals)
    if (coalesce(waiting))
      return true;
  for (auto& waiting : impl_->pending)
    if (coalesce(waiting.record))
      return true;
  if (!connected()) {
    // An arriving graphics peer receives the cutoff before its first offer.
    if (impl_->peer_epoch != Impl::PeerEpochState::Accepting)
      return !impl_->terminal;
    if (impl_->pending_withdrawals.size() >= Impl::kLedgerCapacity)
      return false;
    impl_->pending_withdrawals.push_back(record);
    return true;
  }
  const auto progress = impl_->enqueue_withdrawal(record);
  return progress == WorkspaceSurfaceWithdrawalProgress::Submitted ||
         progress == WorkspaceSurfaceWithdrawalProgress::Retained;
}

WorkspaceSurfaceWithdrawal WorkspaceSurfaceImportChannel::withdraw(
    const WorkspaceSurfaceImportId id) {
  if (!connected() || !id)
    return {.progress = WorkspaceSurfaceWithdrawalProgress::Invalid, .id = id};
  auto* admission = impl_->find_admission(id);
  if (!admission)
    return {.progress = Impl::Progress::Invalid, .id = id};
  if (admission->retired())
    return {.progress = Impl::Progress::Retired, .id = id};
  const auto progress =
      admission->withdrawal
          ? Impl::Progress::Pending
          : impl_->enqueue_withdrawal(
                {.opcode = Opcode::Drop, .id_high = id.high, .id_low = id.low}, admission);
  return {.progress = progress, .id = id, .generation = admission->generation};
}

void WorkspaceSurfaceImportChannel::pump() {
  if (impl_->terminal.has_value()) {
    return;
  }
  if (impl_->peer_epoch == Impl::PeerEpochState::ClosedPendingObservation ||
      impl_->peer_epoch == Impl::PeerEpochState::ClosedObserved)
    return;
  if (impl_->peer_epoch == Impl::PeerEpochState::Accepting) {
    int accepted = -1;
    do {
      accepted = ::accept4(impl_->listener.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    } while (accepted < 0 && errno == EINTR);
    if (accepted < 0) {
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        impl_->fail("workspace import channel accept failed");
      }
      return;
    }
    ScopedFd candidate{accepted};
    if (!impl_->peer_is_expected(candidate.get())) {
      mmltk::common::logging::warn([](auto& logger) {
        logger.warn("workspace import connection refused: unexpected peer process group");
      });
      return;
    }
    impl_->peer = std::move(candidate);
    impl_->peer_epoch = Impl::PeerEpochState::Connected;
  }
  // Observe peer lifetime before touching retained outbound work.
  impl_->drain();
  if (impl_->peer_epoch != Impl::PeerEpochState::Connected)
    return;
  impl_->flush();
  if (impl_->peer_epoch != Impl::PeerEpochState::Connected)
    return;
  impl_->promote_withdrawals();
  if (impl_->peer_epoch != Impl::PeerEpochState::Connected)
    return;
  impl_->drain();
}

std::optional<WorkspaceSurfaceImportOutcome> WorkspaceSurfaceImportChannel::take_outcome() {
  if (impl_->outcomes.empty()) {
    return std::nullopt;
  }
  WorkspaceSurfaceImportOutcome outcome = std::move(impl_->outcomes.front());
  impl_->outcomes.erase(impl_->outcomes.begin());
  return outcome;
}

std::optional<Record> WorkspaceSurfaceImportChannel::take_source_transition() {
  if (impl_->source_transition_count == 0U)
    return std::nullopt;
  auto record = impl_->source_transitions[impl_->next_source_transition];
  impl_->next_source_transition =
      (impl_->next_source_transition + 1U) % impl_->source_transitions.size();
  --impl_->source_transition_count;
  return record;
}

std::optional<WorkspaceSurfaceImportId> WorkspaceSurfaceImportChannel::take_capacity_wake() {
  return std::exchange(impl_->capacity_wake, std::nullopt);
}

std::optional<WorkspaceSurfaceRetired> WorkspaceSurfaceImportChannel::take_retirement() {
  if (impl_->retirements.empty())
    return std::nullopt;
  WorkspaceSurfaceRetired retired = impl_->retirements.front();
  impl_->retirements.erase(impl_->retirements.begin());
  const auto admission = std::ranges::find(impl_->admitted, retired.id, &Impl::AdmissionRecord::id);
  impl_->admitted.erase(admission);
  return retired;
}

std::optional<std::string> WorkspaceSurfaceImportChannel::terminal_error() const {
  return impl_->terminal;
}
}  // namespace mmltk::controller::presentation
