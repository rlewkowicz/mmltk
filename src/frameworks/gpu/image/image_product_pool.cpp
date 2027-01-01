#include "image_product_pool.h"
#include "image_failure.h"
#include "image_source_binding.h"
#include "pch_std.h"

namespace mmltk::frameworks::gpu {
/// Share reservation synchronization and availability notifications independently of physical
/// slots.
struct ImageProductPool::Admission final {
  /// Wake waiters and invoke the optional availability callback, suppressing callback exceptions.
  void Available() noexcept {
    Notify();
    const auto retained = sink.load(std::memory_order_acquire);
    if (retained) {
      try {
        (*retained)();
      } catch (...) {
      }
    }
  }

  /// Advance the observation epoch and wake every blocked acquirer.
  void Notify() noexcept {
    epoch.fetch_add(1U, std::memory_order_release);
    epoch.notify_all();
  }

  /// Serialize reservation, selection and retained product counts.
  mutable std::mutex mutex;
  /// Monotonic change signal observed by availability waiters.
  std::atomic<std::uint64_t> epoch{0U};
  /// Replaceable wake callback safe to retain during concurrent notification.
  std::atomic<std::shared_ptr<const std::function<void()>>> sink;
};

/// Combine reusable image storage with its current selection and lease counts.
struct ImageProductPool::Slot final {
  /// Associate a product buffer with pool admission and optional retirement tracking.
  Slot(std::shared_ptr<Admission> gate, DeviceContext context, ImageProductLayout layout,
       std::shared_ptr<ImageProductRetirement> retirement)
      : admission(std::move(gate)), buffer(std::move(context), layout, std::move(retirement)) {}

  /// Require a committed nonzero revision and healthy storage.
  [[nodiscard]] bool Readable() const noexcept {
    return facts.revision != 0U && !buffer.terminal();
  }

  /// Require the selected slot to be readable and free of reservations.
  [[nodiscard]] bool SelectedReadable() const noexcept {
    return selected && !reserved && Readable();
  }

  /// Invalidate prior selection and revision before writing, recording any retained source.
  void BeginWrite(const ImageSourceBinding* source = nullptr) {
    std::scoped_lock lock(admission->mutex);
    selected = false;
    facts.revision = 0U;
    retained_source = source && source->typed();
  }

  /// Shared identity used to reject foreign products and coordinate reuse.
  std::shared_ptr<Admission> admission;
  /// Physical storage, plane leases and workspace attachment for this slot.
  ImageProductBuffer buffer;
  /// Capacity and revision recorded at commit.
  Facts facts;
  /// Last verified transparent overlay retained for reuse.
  ImagePlaneView transparent_semantic{};
  /// Number of completed product references preventing ordinary reuse.
  std::size_t products = 0U;
  /// Exclude competing writers and weak upgrades while a candidate owns this slot.
  bool reserved = false;
  /// Mark the pool's current completed output.
  bool selected = false;
  /// Identify source-backed content eligible for retirement after readers depart.
  bool retained_source = false;
};

ImageProductPool::Availability::Availability(std::shared_ptr<Admission> admission) noexcept
    : admission_(std::move(admission)), epoch_(admission_->epoch.load(std::memory_order_acquire)) {
}

bool ImageProductPool::Availability::Wait(std::stop_token stop) const {
  if (!admission_)
    return false;
  std::stop_callback stopped(stop, [gate = admission_] { gate->Notify(); });
  if (!stop.stop_requested())
    admission_->epoch.wait(epoch_, std::memory_order_acquire);
  return !stop.stop_requested();
}

void ImageProductPool::Availability::Notify() const noexcept {
  if (admission_)
    admission_->Notify();
}

ImageProductPool::Availability ImageProductPool::ObserveAvailability() const noexcept {
  return Availability{admission_};
}

ImageStorageFootprint ImageProductPool::StorageFootprint() const noexcept {
  ImageStorageFootprint result;
  for (const auto& slot : slots_) {
    const auto physical = slot->buffer.StorageFootprint();
    result.device_bytes += physical.device_bytes;
    result.preimage_reserved_bytes += physical.preimage_reserved_bytes;
    result.patch_resident_bytes += physical.patch_resident_bytes;
    result.pinned_bytes += physical.pinned_bytes;
  }
  return result;
}

ImageProductPool::Product::Product(std::shared_ptr<Slot> slot, std::uint64_t revision) noexcept
    : slot_(std::move(slot)), revision_(revision) {
}

ImageProductPool::Product::Product() noexcept = default;

ImageProductPool::Product::~Product() {
  Release();
}

ImageProductPool::Product::Product(const Product& other)
    : slot_(other.slot_), revision_(other.revision_) {
  Retain();
}

ImageProductPool::Product& ImageProductPool::Product::operator=(const Product& other) {
  if (this == &other)
    return *this;
  Product copy(other);
  *this = std::move(copy);
  return *this;
}

ImageProductPool::Product::Product(Product&& other) noexcept
    : slot_(std::move(other.slot_)), revision_(std::exchange(other.revision_, 0U)) {
}

ImageProductPool::Product& ImageProductPool::Product::operator=(Product&& other) noexcept {
  // CLEANUP-IGNORE: This is a partial move-assignment prefix for distinct candidate and completed-product lifetimes and release contracts.
  if (this == &other)
    return *this;
  Release();
  slot_ = std::move(other.slot_);
  revision_ = std::exchange(other.revision_, 0U);
  return *this;
}

bool ImageProductPool::Product::valid() const noexcept {
  if (!slot_ || revision_ == 0U)
    return false;
  std::scoped_lock lock(slot_->admission->mutex);
  return slot_->Readable() && slot_->facts.revision == revision_;
}

std::uint64_t ImageProductPool::Product::revision() const noexcept {
  return valid() ? revision_ : 0U;
}

ImageProductPool::Observation ImageProductPool::Product::Observe() const noexcept {
  return Observation{*this};
}

ImageProductPool::Product ImageProductPool::Observation::Lock() const {
  auto slot = slot_.lock();
  if (!slot)
    return {};
  std::scoped_lock lock(slot->admission->mutex);
  if (slot->reserved || !slot->Readable() || slot->facts.revision != revision_)
    return {};
  ++slot->products;
  return {std::move(slot), revision_};
}

BorrowedImageProductReadView ImageProductPool::Product::Borrow() const {
  if (!valid())
    return {};
  return slot_->buffer.Borrow();
}

std::unique_lock<std::mutex> ImageProductPool::Product::LockWorkspace() const {
  if (!slot_ || revision_ == 0U)
    return {};
  std::unique_lock lock(slot_->admission->mutex, std::try_to_lock);
  if (!lock.owns_lock() || !slot_->Readable() || slot_->reserved ||
      slot_->facts.revision != revision_)
    return {};
  return lock;
}

BorrowedImageWorkspace ImageProductPool::Product::BorrowWorkspace() const {
  auto lock = LockWorkspace();
  if (!lock.owns_lock())
    return {};
  lock.unlock();
  auto result = slot_->buffer.BorrowWorkspace();
  return result.revision() == revision_ ? std::move(result) : BorrowedImageWorkspace{};
}

ImageWorkspaceObservation ImageProductPool::Product::ObserveWorkspace() const {
  const auto lock = LockWorkspace();
  if (!lock.owns_lock())
    return {};
  return slot_->buffer.ObserveWorkspace();
}

ImageWorkspaceObservation ImageProductPool::ObserveWorkspace() const {
  std::scoped_lock lock(admission_->mutex);
  for (const auto& slot : slots_)
    if (slot->SelectedReadable())
      return slot->buffer.ObserveWorkspace();
  return {};
}

void ImageProductPool::Product::Retain() {
  if (!slot_)
    return;
  std::scoped_lock lock(slot_->admission->mutex);
  ++slot_->products;
}

void ImageProductPool::Product::Release() noexcept {
  if (!slot_)
    return;
  auto slot = std::move(slot_);
  {
    std::scoped_lock lock(slot->admission->mutex);
    --slot->products;
  }
  revision_ = 0U;
  slot->admission->Available();
}

ImageProductPool::Candidate::Candidate(std::shared_ptr<Slot> slot, Product baseline,
                                       ImagePlanePreservation preservation) noexcept
    : slot_(std::move(slot)), baseline_(std::move(baseline)), preservation_(preservation) {
}

ImageProductPool::Candidate::~Candidate() {
  Release();
}

ImageProductPool::Candidate::Candidate(Candidate&& other) noexcept
    : slot_(std::move(other.slot_)),
      baseline_(std::move(other.baseline_)),
      source_(std::move(other.source_)),
      settled_(std::exchange(other.settled_, false)),
      // CLEANUP-IGNORE: Candidate preservation and revision complete reservation transfer; Product has no rollback baseline.
      preservation_(other.preservation_),
      revision_(std::exchange(other.revision_, 0U)) {
}

// CLEANUP-IGNORE: Candidate move assignment transfers reservation and rollback state; Product move assignment
// transfers a retained completion and has different release semantics.
ImageProductPool::Candidate& ImageProductPool::Candidate::operator=(Candidate&& other) noexcept {
  // CLEANUP-IGNORE: This is a partial move-assignment prefix for distinct candidate and completed-product lifetimes and release contracts.
  if (this == &other)
    return *this;
  Release();
  slot_ = std::move(other.slot_);
  baseline_ = std::move(other.baseline_);
  source_ = std::move(other.source_);
  settled_ = std::exchange(other.settled_, false);
  preservation_ = other.preservation_;
  revision_ = std::exchange(other.revision_, 0U);
  return *this;
}

bool ImageProductPool::Candidate::valid() const noexcept {
  return slot_ != nullptr;
}

std::uint64_t ImageProductPool::Candidate::revision() const noexcept {
  return revision_;
}

std::array<ImageAllocation, 2U> ImageProductPool::Candidate::allocations() const {
  return slot_ ? slot_->buffer.Allocations() : std::array<ImageAllocation, 2U>{};
}

ImagePlaneView ImageProductPool::Candidate::transparent_semantic() const noexcept {
  return slot_ ? slot_->transparent_semantic : ImagePlaneView{};
}

std::exception_ptr ImageProductPool::Candidate::refusal() const noexcept {
  return slot_ ? slot_->buffer.EditRefusal() : std::exception_ptr{};
}

bool ImageProductPool::Candidate::pending() const {
  if (!slot_)
    return false;
  if (slot_->buffer.EditPending())
    return true;
  const auto workspace = slot_->buffer.ObserveWorkspace().workspace;
  return workspace && workspace->FinalizationPending();
}

void ImageProductPool::Candidate::BindSource(ImageSourceBinding source) {
  if (!slot_ || revision_ || source_.typed() || !source.valid())
    throw std::invalid_argument("invalid retained image source reservation");
  source_ = std::move(source);
}

void ImageProductPool::Candidate::ObserveRelease(ImageReadObserver observer) noexcept {
  source_.release_observer = std::move(observer);
}

void ImageProductPool::Candidate::RememberTransparentSemantic(ImagePlaneView plane) {
  if (!revision_ || !plane.valid() || plane.descriptor.kind != ImagePlaneKind::Semantic ||
      !plane.allocation.identity || plane.allocation != allocations()[1])
    throw std::logic_error("transparent semantic plane does not belong to the completed candidate");
  slot_->buffer.MarkTransparent(revision_);
  slot_->transparent_semantic = plane;
}

ImageWorkspaceObservation ImageProductPool::Candidate::ObserveWorkspace() const {
  return slot_ ? slot_->buffer.ObserveWorkspace() : ImageWorkspaceObservation{};
}

void ImageProductPool::Candidate::Release() noexcept {
  if (!slot_)
    return;
  auto slot = std::move(slot_);
  slot->buffer.CancelWorkspaceWrite();
  if (revision_)
    slot->buffer.RetireEdit();
  if (settled_ || slot->buffer.EditPending())
    slot->buffer.DiscardSource();
  source_ = {};
  {
    std::scoped_lock lock(slot->admission->mutex);
    slot->reserved = false;
  }
  baseline_ = {};
  revision_ = 0U;
  slot->admission->Available();
}

ImageProductPool::ImageProductPool(DeviceContext context, ImageProductLayout layout,
                                   std::size_t count,
                                   std::shared_ptr<ImageProductRetirement> retirement)
    : admission_(std::make_shared<Admission>()) {
  if (count == 0U)
    throw std::invalid_argument("image product pool is empty");
  slots_.reserve(count);
  const auto wake =
      std::make_shared<const std::function<void()>>([gate = std::weak_ptr{admission_}] {
        if (const auto retained = gate.lock())
          retained->Available();
      });
  for (std::size_t index = 0U; index != count; ++index) {
    auto slot = std::make_shared<Slot>(admission_, context, layout, retirement);
    slot->buffer.SetAvailabilitySink(wake);
    slots_.push_back(std::move(slot));
  }
}

ImageProductPool::~ImageProductPool() {
  SetAvailabilitySink({});
  admission_->Notify();
}

ImageProductPool::Candidate ImageProductPool::Acquire(std::stop_token stop, Product baseline,
                                                      ImagePlanePreservation preservation) {
  ValidateBaseline(baseline);
  while (!stop.stop_requested()) {
    // Observe before the drain: a terminal callback can arrive during
    // either the completion check or reservation. Its epoch change must
    // survive until Wait, and settlement must run outside admission locks.
    const auto available = ObserveAvailability();
    CompleteWorkspaces();
    auto candidate = TryAcquire(baseline, preservation);
    if (candidate.valid())
      return candidate;
    if (!available.Wait(stop))
      return {};
  }
  return {};
}

void ImageProductPool::ValidateBaseline(const Product& baseline) const {
  if (baseline.slot_ && (baseline.slot_->admission != admission_ || !baseline.valid()))
    throw std::invalid_argument("image product baseline is invalid or foreign");
}

ImageProductPool::Candidate ImageProductPool::TryAcquire(Product& baseline,
                                                         ImagePlanePreservation preservation) {
  ValidateBaseline(baseline);
  std::scoped_lock lock(admission_->mutex);
  // Prefer exchanging the current and overflow roles. When the current image
  // is externally held, an unobserved overflow may instead be replaced in
  // place. Neither policy changes a retained Product or a counted GPU read.
  for (const bool replace_selected : {false, true}) {
    for (const auto& slot : slots_) {
      if (slot->buffer.terminal())
        throw std::runtime_error("image product storage is quarantined");
      if (slot->selected != replace_selected)
        continue;
      const bool owns_baseline = baseline.slot_ == slot;
      const auto owned_baseline = static_cast<std::size_t>(owns_baseline);
      if (slot->reserved || slot->products != owned_baseline ||
          (slot->selected && !owns_baseline && slots_.size() != 1U))
        continue;
      if (!slot->buffer.writable())
        continue;
      if (!slot->buffer.ReserveWorkspaceWrite())
        continue;
      slot->reserved = true;
      return Candidate{slot, std::move(baseline), preservation};
    }
  }
  return {};
}

void ImageProductPool::ValidateCandidate(const Candidate& candidate, const std::uint64_t revision,
                                         const char* message) const {
  if (!candidate.slot_ || candidate.slot_->admission != admission_ || candidate.revision_ != 0U ||
      revision == 0U)
    throw std::invalid_argument(message);
}

ImageProductPool::Slot& ImageProductPool::PreparePublication(
    Candidate& candidate, std::uint32_t width, std::uint32_t height,
    const ImageProductBuffer::ProductSubmit& submit) {
  if (width == 0U || height == 0U || !submit)
    throw std::invalid_argument("image product submit is empty");
  auto& slot = *candidate.slot_;
  slot.transparent_semantic = {};
  return slot;
}

void ImageProductPool::Publish(ImageStream& stream, Candidate& candidate, std::uint32_t width,
                               std::uint32_t height, std::uint64_t revision,
                               ImageProductBuffer::ProductSubmit submit) {
  ValidateCandidate(candidate, revision, "image product candidate is invalid");
  auto& slot = PreparePublication(candidate, width, height, submit);
  const bool same_slot = candidate.baseline_.slot_ == candidate.slot_;
  bool initialized = false;
  if (candidate.baseline_.slot_) {
    if (!candidate.baseline_.valid())
      throw std::invalid_argument("image product baseline is unavailable");
    auto baseline = candidate.baseline_.Borrow();
    if (!baseline.valid())
      throw std::invalid_argument("image product baseline is unavailable");
    const auto descriptor = baseline.plane(0U).plane().descriptor;
    initialized =
        descriptor.width == width && descriptor.height == height &&
        baseline.plane_count() == (slot.buffer.layout() == ImageProductLayout::Clean ? 1U : 2U);
    if (initialized && !same_slot)
      static_cast<void>(slot.buffer.CopyFromAs(stream, std::move(baseline), {}, 0U, false,
                                               candidate.preservation_));
  }
  slot.BeginWrite();
  try {
    slot.buffer.PublishAs(stream, width, height, revision, !initialized, std::move(submit));
    stream.Synchronize();
  } catch (...) {
    stream.RethrowAfterSettlement(std::current_exception());
  }
  candidate.revision_ = revision;
}

void ImageProductPool::PublishRetained(ImageStream& stream, Candidate& candidate,
                                       const std::uint32_t width, const std::uint32_t height,
                                       const std::uint64_t revision,
                                       ImageProductBuffer::ProductSubmit submit,
                                       ImageSubmission submission) {
  ValidateCandidate(candidate, revision, "retained image candidate is invalid");
  auto& slot = PreparePublication(candidate, width, height, submit);
  if (slot.buffer.terminal() || !slot.buffer.writable())
    throw std::runtime_error("retained image candidate is unavailable");
  slot.BeginWrite(&candidate.source_);
  try {
    slot.buffer.PublishAs(stream, width, height, revision, false, std::move(submit),
                          std::move(candidate.source_));
    if (submission == ImageSubmission::Complete) {
      stream.Synchronize();
      candidate.settled_ = true;
    }
  } catch (...) {
    const auto failure = std::current_exception();
    const auto settled = stream.Settle();
    candidate.settled_ = settled.completion_reached;
    if (!settled.completion_reached || settled.failure)
      stream.RethrowAfterSettlement(failure);
    std::rethrow_exception(failure);
  }
  candidate.revision_ = revision;
}

namespace {
/// Diagnostic for a source missing planes required by the receiver.
constexpr auto kMissingReceiverPlane = "source image product lacks a receiver plane";
}  // namespace

void ImageProductPool::ValidateCopySource(const BorrowedImageProductReadView& source,
                                          std::uint64_t revision) const {
  if (revision == 0U)
    throw std::invalid_argument("image product revision is invalid");
  const auto planes = slots_.front()->buffer.layout() == ImageProductLayout::Clean ? 1U : 2U;
  if (!source.valid() || source.plane_count() < planes)
    throw std::invalid_argument(kMissingReceiverPlane);
  for (const auto& slot : slots_)
    if (slot->buffer.Owns(source))
      throw std::invalid_argument("an image product cannot copy from its own pool");
}

std::array<ImageCopyPath, 2U> ImageProductPool::CopyFrom(ImageStream& stream,
                                                         BorrowedImageProductReadView source,
                                                         std::uint64_t revision) {
  ValidateCopySource(source, revision);
  auto candidate = Acquire();
  // A second reader can quarantine the source during acquisition. The
  // reservation still preserves the selected slot until BeginWrite.
  if (!source.valid())
    throw std::invalid_argument(kMissingReceiverPlane);
  auto paths = CopyValidated(stream, candidate, std::move(source), revision);
  candidate.slot_->buffer.FinalizeWorkspace();
  static_cast<void>(Commit(std::move(candidate)));
  return paths;
}

std::array<ImageCopyPath, 2U> ImageProductPool::CopyFrom(ImageStream& stream, Candidate& candidate,
                                                         BorrowedImageProductReadView source,
                                                         std::uint64_t revision) {
  ValidateCandidate(candidate, revision, "image copy candidate is invalid");
  ValidateCopySource(source, revision);
  return CopyValidated(stream, candidate, std::move(source), revision);
}

std::array<ImageCopyPath, 2U> ImageProductPool::CopyValidated(ImageStream& stream,
                                                              Candidate& candidate,
                                                              BorrowedImageProductReadView source,
                                                              const std::uint64_t revision) {
  auto& slot = *candidate.slot_;
  slot.transparent_semantic = {};
  slot.BeginWrite();
  auto paths = slot.buffer.CopyFromAs(stream, std::move(source), {}, revision);
  candidate.revision_ = revision;
  return paths;
}

bool ImageProductPool::DetachDisplay(ImageStream& stream,
                                     const std::shared_ptr<ImageWorkspace>& workspace) {
  for (const auto& slot : slots_)
    if (!slot->buffer.DetachWorkspace(stream, workspace))
      return false;
  return true;
}

bool ImageProductPool::PrepareDisplay(ImageStream& stream, std::uint64_t revision,
                                      const std::shared_ptr<ImageWorkspace>& workspace,
                                      ImageWorkspaceFinalize finalize) {
  const auto product = Selected();
  if (!product.valid() || product.revision() != revision)
    return false;
  for (const auto& slot : slots_) {
    if (slot == product.slot_ && slot->buffer.ObserveWorkspace().workspace == workspace)
      continue;
    if (!slot->buffer.DetachWorkspace(stream, workspace))
      return false;
  }
  if (const auto prior = product.slot_->buffer.ObserveWorkspace().workspace;
      prior && prior != workspace)
    if (!product.slot_->buffer.DetachWorkspace(stream, prior))
      return false;
  return PrepareWorkspace(product, workspace, std::move(finalize));
}

bool ImageProductPool::PrepareWorkspace(const Product& product,
                                        std::shared_ptr<ImageWorkspace> workspace,
                                        ImageWorkspaceFinalize finalize) {
  ValidateBaseline(product);
  if (!product.valid())
    throw std::invalid_argument("workspace product is unavailable");
  product.slot_->buffer.CompleteWorkspace();
  const auto current = product.slot_->buffer.ObserveWorkspace();
  if (current.workspace == workspace) {
    product.slot_->buffer.FinalizeWorkspace();
    return workspace->Contains({current.product_owner, current.product_revision});
  }
  if (!product.slot_->buffer.ConfigureWorkspace(std::move(workspace), std::move(finalize)))
    return false;
  product.slot_->buffer.FinalizeWorkspace();
  const auto completed = product.slot_->buffer.ObserveWorkspace();
  return completed.workspace &&
         completed.workspace->Contains({completed.product_owner, completed.product_revision});
}

BorrowedImageWorkspace ImageProductPool::BorrowWorkspace() const {
  std::unique_lock lock(admission_->mutex, std::try_to_lock);
  if (!lock.owns_lock())
    return {};
  for (const auto& slot : slots_)
    if (slot->SelectedReadable())
      return slot->buffer.BorrowWorkspace();
  return {};
}

void ImageProductPool::FinalizeWorkspace(Candidate& candidate, ImageWorkspaceCoverage coverage) {
  if (!candidate.slot_ || candidate.slot_->admission != admission_ || candidate.revision_ == 0U)
    throw std::invalid_argument("workspace candidate has no completed raw product");
  candidate.slot_->buffer.FinalizeWorkspace(coverage, true);
}

void ImageProductPool::CompleteWorkspaces() {
  std::exception_ptr failure;
  for (const auto& slot : slots_) {
    try {
      slot->buffer.CompleteWorkspace();
      ImageWorkspaceObservation observed;
      {
        std::scoped_lock lock(admission_->mutex);
        if (!slot->retained_source || slot->selected || slot->reserved || slot->products ||
            !slot->Readable() || !slot->buffer.writable())
          continue;
        observed = slot->buffer.ObserveWorkspace();
        if (!observed.source_pool || observed.product_revision != slot->facts.revision)
          continue;
        // Exactly as for a replacement candidate, exclude weak upgrades until
        // custody is detached. The workspace owns any outstanding display read.
        slot->reserved = true;
        slot->facts.revision = 0;
      }
      slot->buffer.RetireEdit();
      if (observed.workspace)
        observed.workspace->RetireSample({observed.product_owner, observed.product_revision});
      slot->buffer.DiscardSource();
      {
        std::scoped_lock lock(admission_->mutex);
        slot->reserved = false;
        slot->retained_source = false;
      }
      admission_->Available();
    } catch (...) {
      failure = combine_image_failures(failure, std::current_exception());
    }
  }
  if (failure)
    std::rethrow_exception(failure);
}

void ImageProductPool::CancelEdits() noexcept {
  for (const auto& slot : slots_)
    slot->buffer.RetireEdit();
}

ImageStreamSettlement ImageProductPool::SettleWorkspaces() noexcept {
  ImageStreamSettlement result{.completion_reached = true};
  for (const auto& slot : slots_) {
    const auto settled = slot->buffer.SettleWorkspace();
    result.Join(settled);
  }
  return result;
}

void ImageProductPool::ReleaseForRetirement() noexcept {
  for (const auto& slot : slots_) {
    slot->buffer.RetireEdit();
    slot->buffer.DeferReleaseToReaders();
  }
  slots_.clear();
}

ImageProductPool::Product ImageProductPool::Commit(Candidate&& candidate) {
  if (!candidate.slot_ || candidate.slot_->admission != admission_ || candidate.revision_ == 0U)
    throw std::invalid_argument("image product candidate is incomplete");
  auto& buffer = candidate.slot_->buffer;
  if (auto refusal = candidate.refusal())
    std::rethrow_exception(refusal);
  if (buffer.EditPending())
    throw std::logic_error("image edit is not complete");
  if (buffer.terminal())
    throw std::invalid_argument("image product candidate is quarantined");
  const Facts facts{candidate.revision_, buffer.capacity_width(), buffer.capacity_height(),
                    buffer.staging_capacity_bytes()};
  Product completed;
  {
    std::scoped_lock lock(admission_->mutex);
    candidate.slot_->facts = facts;
    for (const auto& slot : slots_)
      slot->selected = slot == candidate.slot_;
    candidate.slot_->reserved = false;
    candidate.slot_->buffer.CancelWorkspaceWrite();
    ++candidate.slot_->products;
    completed = Product{candidate.slot_, candidate.revision_};
  }
  for (const auto& prior : slots_)
    if (prior != candidate.slot_)
      prior->buffer.RetireEdit();
  candidate.slot_.reset();
  candidate.baseline_ = {};
  candidate.revision_ = 0U;
  admission_->Available();
  return completed;
}

void ImageProductPool::Select(const Product& product) {
  if (!product.slot_ || product.slot_->admission != admission_ || !product.valid())
    throw std::invalid_argument("completed image product is invalid or foreign");
  {
    std::scoped_lock lock(admission_->mutex);
    if (!product.slot_->Readable() || product.slot_->facts.revision != product.revision_)
      throw std::invalid_argument("completed image product is unavailable");
    for (const auto& slot : slots_)
      slot->selected = slot == product.slot_;
  }
  for (const auto& prior : slots_)
    if (prior != product.slot_)
      prior->buffer.RetireEdit();
  admission_->Available();
}

ImageProductPool::Product ImageProductPool::Selected() const {
  std::scoped_lock lock(admission_->mutex);
  for (const auto& slot : slots_) {
    if (!slot->SelectedReadable())
      continue;
    ++slot->products;
    return Product{slot, slot->facts.revision};
  }
  return {};
}

ImageProductPool::Facts ImageProductPool::SelectedFacts() const {
  std::scoped_lock lock(admission_->mutex);
  for (const auto& slot : slots_)
    if (slot->SelectedReadable())
      return slot->facts;
  return {};
}

BorrowedImageProductReadView ImageProductPool::Borrow() const {
  return Selected().Borrow();
}

void ImageProductPool::SetAvailabilitySink(std::function<void()> sink) {
  auto retained = sink ? std::make_shared<const std::function<void()>>(std::move(sink)) : nullptr;
  admission_->sink.store(std::move(retained), std::memory_order_release);
}

std::size_t ImageProductPool::size() const noexcept {
  return slots_.size();
}
}  // namespace mmltk::frameworks::gpu
