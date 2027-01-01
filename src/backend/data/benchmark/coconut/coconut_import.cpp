#include "acquisition/detail/benchmark_cache.h"
#include "pipeline/detail/benchmark_trace.h"
#include "detail/coconut_native_image.h"
#include "annotations/coconut_annotation_identity.h"
#include "compile_json_number.h"
#include "storage/staged_artifact.h"
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "compile_workspace.h"
#include "detail/coconut_input.h"
#include "annotations/benchmark_labels.h"
#include "annotations/benchmark_json.h"
#include "detail/coconut_json.h"
#include "inventory/coconut_physical.h"
#include "annotations/coconut_annotations.h"
#include "common/types/cancellation_observation.h"
#include "detail/coconut_catalog.h"
#include "detail/coconut_import.h"
#include "detail/coconut_staging.h"
#include "storage/file_work_queue.h"
#include "pipeline/detail/benchmark_pipeline.h"
#include "annotations/coconut_mask_recovery.h"
#include "inventory/coconut_inventory_io.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
#include "frameworks/serialization/json_scalar.h"
#include "pch_std.h"
#include "acquisition/detail/benchmark_archive.h"
/// Identifies scheduler changes that may unblock staged native output.
using mmltk::backend::data::detail::CompileChange;

namespace mmltk::backend::data::benchmark_internal {
/// Carries workspace and descriptor reservations across import stages.
using detail::CompileAllowance;
/// Schedules normalization, recovery and bounded metadata processing.
using detail::CompileExecution;
/// Expresses task demand for parser, decoder and output admission.
using detail::CompileResources;
/// Separates normalization and recovery continuations from metadata work.
using detail::CompileTaskKind;

namespace {
/// Observes cancellation while discovering and consuming annotation records.
using Cancellation = common::concurrency::CancellationObservation;

/// Rejects malformed release input with a COCONut-specific diagnostic.
[[noreturn]] void invalid(std::string_view detail) {
  throw CoconutInputError("COCONut: " + std::string(detail));
}
}  // namespace

namespace {
/// Provides the generation-bound member cursor used to join masks with records.
using Archive = BenchmarkArchive;
/// Projects declared JSON fields into reusable parser storage.
namespace reflection = mmltk::frameworks::reflection;
/// Derives a scalar representation that can borrow parsed string data.
template <class T>
struct JsonBorrowedScalar;

/// Transforms a scalar variant while preserving every non-string alternative.
template <class... T>
struct JsonBorrowedScalar<std::variant<T...>> {
  /// Replaces owning strings with views tied to the current parser document.
  using type =
      std::variant<std::conditional_t<std::same_as<T, std::string>, std::string_view, T>...>;
};

/// Distinguishes missing fields, scalar values and present values of an unexpected shape.
struct JsonAtom {
  /// Records whether the document contained this field even when its value was null.
  bool present = false;
  /// Holds a supported scalar, borrowing text until parser reuse.
  std::optional<typename JsonBorrowedScalar<CoconutJsonScalar>::type> value;

  /// Forgets presence and the active scalar before the next field is read.
  void reset() {
    present = false;
    value.reset();
  }

  /// Reports zero additional storage because text is borrowed.
  [[nodiscard]] std::uint64_t retained_bytes() const noexcept { return 0; }

  /// Tests field presence independently of the scalar's truth value.
  explicit operator bool() const noexcept { return present; }

  /// Borrows the requested alternative or returns null when missing or differently typed.
  template <class T>
  const T* get() const noexcept {
    return value ? std::get_if<T>(&*value) : nullptr;
  }

  /// Reports an explicitly supplied JSON null.
  bool is_null() const noexcept { return get<std::nullptr_t>() != nullptr; }

  /// Reports whether the stored scalar is a JSON boolean.
  bool is_bool() const noexcept { return get<bool>() != nullptr; }

  /// Returns a boolean scalar and rejects other types.
  bool boolean() const {
    if (const auto* result = get<bool>())
      return *result;
    invalid("flag must be boolean or integer");
  }

  /// Accepts unsigned or nonnegative signed integers and rejects other JSON numbers.
  std::uint64_t unsigned_integer() const {
    if (const auto* result = get<std::uint64_t>())
      return *result;
    if (const auto* result = get<std::int64_t>(); result && *result >= 0)
      return static_cast<std::uint64_t>(*result);
    invalid("integral field must decode from a nonnegative integer JSON number");
  }

  /// Converts integer and floating alternatives to double and rejects nonnumeric values.
  double number() const {
    if (const auto* result = get<double>())
      return *result;
    if (const auto* result = get<std::uint64_t>())
      return static_cast<double>(*result);
    if (const auto* result = get<std::int64_t>())
      return static_cast<double>(*result);
    invalid("JSON field must be numeric");
  }

  /// Borrows decoded text for this parser iteration and rejects non-string fields.
  std::string_view text() const {
    if (const auto* result = get<std::string_view>())
      return *result;
    invalid("JSON field must be text");
  }
};

/// Accounts only for the consumed field's retained storage even when parsing unwinds.
template <class T>
struct JsonStorageAccounting {
  /// Borrows the field whose allocation may change during parsing.
  T& storage;
  /// Borrows the parent object's running retained byte count.
  std::uint64_t& total;
  /// Records the field's contribution in bytes before parsing.
  std::uint64_t before;

  /// Captures the initial field capacity and the parent total to update.
  JsonStorageAccounting(T& value, std::uint64_t& bytes)
      : storage(value), total(bytes), before(value.retained_bytes()) {}

  /// Replaces the prior capacity contribution on every scope exit.
  ~JsonStorageAccounting() { total = total - before + storage.retained_bytes(); }
};

/// Retains reusable element slots while tracking the current JSON array's shape and length.
template <class T>
struct JsonArray {
  /// Distinguishes an absent field from one presented with an invalid shape.
  bool present = false;
  /// Indicates that the supplied field was an array.
  bool valid = false;
  /// Keeps reusable slots including inactive elements from larger prior rows.
  std::vector<T> values;
  /// Counts encountered elements including excess elements skipped after the retention limit.
  std::size_t length = 0;
  /// Tracks allocated storage inside retained elements, including inactive slots.
  std::uint64_t nested_bytes = 0;

  /// Clears logical length and shape flags while preserving retained storage.
  void reset() {
    present = valid = false;
    length = 0;
  }

  /// Borrows the current prefix after the caller has verified the length fits retained slots.
  [[nodiscard]] auto active() const { return std::span(values).first(length); }

  /// Totals allocated element capacity and nested storage in bytes.
  [[nodiscard]] std::uint64_t retained_bytes() const noexcept {
    return values.capacity() * sizeof(T) + nested_bytes;
  }

  /// Resets and returns the next reusable slot, growing the vector only when necessary.
  T& next() {
    if (length == values.size())
      values.emplace_back();
    auto& value = values[length++];
    value.reset();
    return value;
  }
};
template <class Shape>
class JsonObject;

/// Selects reusable parser storage from the declared wire value type.
template <class Value>
struct JsonStorage {
  /// Represents structured fields with their reflected object storage.
  using type = JsonObject<Value>;
};

/// Specializes scalar fields to preserve presence and borrowed text.
template <>
struct JsonStorage<CoconutJsonScalar> {
  /// Stores a single scalar without allocating a document tree.
  using type = JsonAtom;
};

/// Specializes vector fields to retain reusable element slots.
template <class Value>
struct JsonStorage<std::vector<Value>> {
  /// Recursively selects parser storage for each array element.
  using type = JsonArray<typename JsonStorage<Value>::type>;
};
/// Derives an ordered tuple of parser slots from declared fields.
template <class Fields>
struct JsonMemberTuple;

/// Projects materialized member declarations to their corresponding storage types.
template <class Bases, class... Declaration>
struct JsonMemberTuple<reflection::MaterializedFieldPolicyProduct<Bases, Declaration...>> {
  /// Keeps one reusable tuple element per declared member in declaration order.
  using type = std::tuple<typename JsonStorage<typename Declaration::member_type>::type...>;
};

/// Stores known row or segment fields without retaining unknown values or reflecting parser state.
template <class Shape>
class JsonObject {
  static_assert(std::same_as<Shape, CoconutJsonRow> || std::same_as<Shape, CoconutJsonSegment>);
  /// Identifies member names and positions for the selected wire shape.
  using Fields = std::remove_cvref_t<decltype(reflection::field_declarations<Shape>())>;
  /// Owns per-field reusable storage separate from object admission state.
  typename JsonMemberTuple<Fields>::type fields_;
  /// Tracks cumulative nested field capacity in bytes.
  std::uint64_t retained_ = 0;

public:
  /// Marks whether the input value actually had object shape.
  bool object = false;

  /// Returns the maintained nested allocation total without scanning inactive slots.
  [[nodiscard]] std::uint64_t retained_bytes() const noexcept { return retained_; }

  /// Clears object and member presence while preserving high-water allocations.
  void reset() {
    object = false;
    Fields::Visit(
        [&]<class Declaration, std::size_t Index>() { std::get<Index>(fields_).reset(); });
  }

  /// Borrows the storage selected by a reflected member pointer.
  template <auto Member>
  const auto& get() const {
    return std::get<reflection::member_index<Member>(reflection::field_declarations<Shape>())>(
        fields_);
  }

  /// Visits the first declared field matching the decoded key while accounting for capacity
  /// changes.
  template <class Visitor>
  void select(std::string_view key, Visitor&& visitor) {
    bool selected = false;
    Fields::Visit([&]<class Declaration, std::size_t Index>() {
      if (!selected && key == reflection::field_declarations<Shape>()[Index].member_name) {
        auto& field = std::get<Index>(fields_);
        JsonStorageAccounting accounting(field, retained_);
        visitor(field);
        selected = true;
      }
    });
  }
};

/// Provides parser storage for a single panoptic segment.
using JsonSegment = JsonObject<CoconutJsonSegment>;
/// Provides parser storage for envelope rows and their nested segments.
using JsonRow = JsonObject<CoconutJsonRow>;

/// Combines one lane's on-demand parser, reusable row and published storage cost.
struct JsonParser {
  /// Owns the parser whose decoded text remains valid only during the current iteration.
  simdjson::ondemand::parser parser;
  /// Retains reusable field capacities across bounded row callbacks.
  JsonRow row;
  /// Publishes an estimated retained byte count to the scheduler.
  std::atomic<std::uint64_t> retained{0};

  /// Reads the last published parser and nested storage estimate in bytes.
  [[nodiscard]] std::uint64_t retained_bytes() const noexcept {
    return retained.load(std::memory_order_relaxed);
  }

  /// Refreshes the estimate from row allocations and parser capacity.
  void account() noexcept {
    retained.store(row.retained_bytes() + parser.capacity() * 32ULL, std::memory_order_relaxed);
  }

  /// Releases parser and row buffers and clears the reported cost.
  void retire() noexcept {
    row = {};
    parser = simdjson::ondemand::parser{};
    retained.store(0, std::memory_order_relaxed);
  }
};

/// Tracks per-row traversal and segment retention limits during JSON decoding.
struct JsonConsumption {
  /// Counts structural and scalar events when admission limits apply.
  std::size_t events = 0;
  /// Bounds the permitted event count for this input row.
  std::size_t maximum;
  /// Limits nesting to depth 16, decoded strings to 4,096 bytes and traversal to the row event
  /// budget.
  bool limited;
  /// Caps the segment objects retained while traversing the complete array.
  std::size_t segment_limit;

  /// Rejects limited input exceeding depth sixteen or the configured event budget.
  void event(std::size_t depth) {
    if (!limited)
      return;
    if (depth > 16)
      invalid("annotation JSON nesting exceeds admission");
    if (++events > maximum)
      invalid("panoptic row exceeds segment admission");
  }
};

/// Traverses all JSON values while projecting only selected fields and counting excess array
/// elements without retaining them.
void consume_json_value(simdjson::ondemand::value value, JsonConsumption& admission,
                        std::size_t depth, JsonAtom* atom = nullptr, JsonRow* row = nullptr,
                        JsonSegment* segment = nullptr, JsonArray<JsonSegment>* segments = nullptr,
                        JsonArray<JsonAtom>* coordinates = nullptr) {
  admission.event(depth);
  if (atom) {
    atom->present = true;
    atom->value.reset();
  }
  if (segments) {
    segments->present = true;
    segments->valid = false;
    segments->length = 0;
  }
  if (coordinates) {
    coordinates->present = true;
    coordinates->valid = false;
    coordinates->length = 0;
  }
  const auto type = value.type().value();
  if (type == simdjson::ondemand::json_type::object) {
    if (row)
      row->object = true;
    if (segment)
      segment->object = true;
    for (auto field : value.get_object().value()) {
      admission.event(depth + 1);
      const auto key = field.unescaped_key().value();
      bool selected = false;
      const auto select = [&]<class T>(T& target) {
        selected = true;
        if constexpr (std::same_as<T, JsonAtom>)
          consume_json_value(field.value(), admission, depth + 1, &target);
        else if constexpr (std::same_as<T, JsonArray<JsonSegment>>)
          consume_json_value(field.value(), admission, depth + 1, nullptr, nullptr, nullptr,
                             &target);
        else if constexpr (std::same_as<T, JsonArray<JsonAtom>>)
          consume_json_value(field.value(), admission, depth + 1, nullptr, nullptr, nullptr,
                             nullptr, &target);
      };
      if (row)
        row->select(key, select);
      else if (segment)
        segment->select(key, select);
      if (!selected)
        consume_json_value(field.value(), admission, depth + 1);
    }
    admission.event(depth);
  } else if (type == simdjson::ondemand::json_type::array) {
    if (segments)
      segments->valid = true;
    if (coordinates)
      coordinates->valid = true;
    for (auto child : value.get_array().value()) {
      if (segments) {
        if (segments->length < admission.segment_limit) {
          auto& target = segments->next();
          JsonStorageAccounting accounting(target, segments->nested_bytes);
          consume_json_value(child.value(), admission, depth + 1, nullptr, nullptr, &target);
        } else {
          ++segments->length;
          consume_json_value(child.value(), admission, depth + 1);
        }
      } else if (coordinates) {
        if (coordinates->length < 4) {
          auto& target = coordinates->next();
          consume_json_value(child.value(), admission, depth + 1, &target);
        } else {
          ++coordinates->length;
          consume_json_value(child.value(), admission, depth + 1);
        }
      } else
        consume_json_value(child.value(), admission, depth + 1);
    }
    admission.event(depth);
  } else if (type == simdjson::ondemand::json_type::string) {
    const auto text = value.get_string().value();
    if (admission.limited && text.size() > 4096)
      invalid("panoptic text exceeds admission");
    if (atom)
      atom->value = text;
  } else if (type == simdjson::ondemand::json_type::number) {
    detail::consume_compile_json_number(
        value,
        [&](auto number) {
          if (atom)
            atom->value = number;
        },
        [](const char* error) { invalid(error); });
  } else if (type == simdjson::ondemand::json_type::boolean) {
    const auto boolean = value.get_bool().value();
    if (atom)
      atom->value = boolean;
  } else {
    if (!value.is_null().value())
      invalid("invalid JSON value");
    if (atom)
      atom->value = nullptr;
  }
}

/// Accepts booleans or integers zero and one and treats a missing optional flag as false.
bool flag(const JsonAtom& field, bool required = false) {
  if (!field) {
    if (required)
      invalid("missing required flag");
    return false;
  }
  if (field.is_bool())
    return field.boolean();
  const auto value = field.unsigned_integer();
  if (value > 1)
    invalid("invalid flag");
  return value != 0;
}

/// Requires a segment array within the count limit and records invalid entries, including IDs
/// outside 1 through 16,777,215, as rejected thing segments.
void segments_from_json(const JsonArray<JsonSegment>& input, CoconutRecord& record,
                        const CoconutImportLimits& limits) {
  if (!input.present || !input.valid || input.length > limits.max_segments)
    invalid("segment list exceeds admission");
  record.segments.reserve(input.length);
  for (const auto& value : input.active()) {
    CoconutSegment segment;
    try {
      if (!value.object)
        invalid("segment must be an object");
      const auto id = value.get<&CoconutJsonSegment::id>().unsigned_integer();
      if (id == 0 || id > 0xffffffU)
        invalid("segment ID exceeds RGB24");
      segment.id = static_cast<std::uint32_t>(id);
      segment.category_id = value.get<&CoconutJsonSegment::category_id>().unsigned_integer();
      segment.isthing = flag(value.get<&CoconutJsonSegment::isthing>(), true);
      segment.crowd = flag(value.get<&CoconutJsonSegment::iscrowd>());
      segment.ignore = flag(value.get<&CoconutJsonSegment::ignore>());
      if (value.get<&CoconutJsonSegment::area>() &&
          !value.get<&CoconutJsonSegment::area>().is_null()) {
        segment.area = value.get<&CoconutJsonSegment::area>().number();
        if (!std::isfinite(*segment.area) || *segment.area < 0)
          invalid("invalid supplied segment area");
      }
      if (value.get<&CoconutJsonSegment::bbox>().present) {
        if (!value.get<&CoconutJsonSegment::bbox>().valid ||
            value.get<&CoconutJsonSegment::bbox>().length != 4)
          invalid("invalid supplied COCO bbox");
        segment.bbox.emplace();
        for (std::size_t i = 0; i < 4; ++i)
          (*segment.bbox)[i] = value.get<&CoconutJsonSegment::bbox>().values[i].number();
      }
    } catch (const CoconutInputError&) {
      segment.valid = false;
      segment.isthing = true;
    }
    record.segments.push_back(std::move(segment));
  }
}

/// Retains one normalized image and immutable support while its physical or original dependencies
/// settle.
struct PendingNativeImage {
  /// Owns the source row needed for a later recovery attempt.
  CoconutRecord record;
  /// Locates the retained annotation row receiving this image.
  std::size_t position = 0;
  /// Identifies the current physical member against which recovery is attempted.
  CoconutPhysicalImage physical;
  /// Carries admitted mask width and height in pixels.
  dataset::MaskDimensions dimensions;
  /// Preserves an undeclared segment ID encountered while decoding support.
  std::uint32_t unlisted_segment = 0;
  /// Retains immutable decoded mask data across independent recovery admissions.
  CoconutNativeSupport support;
  /// Shares the provisional or recovered native result with label consumers.
  std::shared_ptr<const CoconutNativeImage> product;
  /// Binds published labels to the active source generation.
  BenchmarkSourcePublication publication;
  /// Identifies the provisional label claim to retire when superseded.
  std::string provisional_dependency;
  /// Records the physical membership revision observed for the row.
  std::uint64_t physical_generation = 0;
  /// Records the original COCO generation used by recovery.
  std::uint64_t original_generation = 0;
  /// Owns the next physical change subscription until the row retires.
  CoconutPhysicalMembership::Registration physical_change;
  /// Keys shared original readiness by physical namespace and generation.
  using OriginalWait = std::pair<CoconutImageNamespace, std::uint64_t>;
  /// Tracks the generation notification group currently watching this row.
  std::optional<OriginalWait> original_wait;
  /// Describes exclusive queue, inspection or worker ownership of deferred recovery.
  enum class Readiness {
    /// Queues the row for another dependency check.
    Ready,
    /// Reserves the row for inspection and remembers any racing notification.
    Checking,
    /// Waits for a dependency change before entering the ready queue.
    Parked,
    /// Keeps the row with its active recovery task until settlement.
    Working,
    /// Removes the row from future notification and retry handling.
    Retired
  };
  /// Tracks the current recovery queue state under the signal lock.
  Readiness readiness = Readiness::Parked;
  /// Records a dependency notification received during inspection.
  bool notified = false;
  /// Indicates that recovery has produced a result awaiting physical confirmation.
  bool recovered = false;
  /// Prevents rechecking a retained image from incrementing progress twice.
  bool counted = false;
  /// Links queued rows directly without allocating a separate readiness record.
  std::shared_ptr<PendingNativeImage> next_ready;
};

/// Coordinates source-row admission, parallel mask normalization and generation-aware recovery
/// through sealed components.
class Importer final {
  /// Bounds each normalization or recovery completion window to 64 outstanding jobs.
  static constexpr std::size_t native_window = 64;

  /// Keeps reusable mask workspace and one image's settlement state together.
  struct Worker {
    /// Owns decoder, support and recovery scratch for a single active job.
    CoconutNativeWorkspace native;
    /// Retains destination requests and copy state until immutable staging finishes.
    CoconutNativeOutput output;
    /// Holds a finished native image awaiting retention and label delivery.
    std::shared_ptr<const CoconutNativeImage> complete;
    /// Holds an image whose support must survive a deferred recovery decision.
    std::shared_ptr<PendingNativeImage> pending;
    /// Binds completed label work to its source publication.
    BenchmarkSourcePublication publication;
    /// Identifies the annotation slot to update when the job settles.
    std::size_t position = 0;
    /// Marks a result already retained by the annotation record.
    bool saved = false;
    /// Marks an image reconstructed from a reusable component.
    bool reused = false;

    /// Initializes per-worker limits, cancellation and any shared recovery inputs.
    explicit Worker(const CoconutImportRequest& request)
        : native(request.limits, request.cancellation) {
      native.recovery(request.recovery);
    }

    /// Drops pending and completed products before releasing the supplied workspace.
    ~Worker() {
      complete.reset();
      pending.reset();
      native.release_supplied();
    }
  };

  /// Retains all asynchronous state from native normalization or recovery through the final mapped
  /// copy.
  struct NativeJob {
    /// Identifies whether controller, file service or CPU continuation can advance this job.
    enum class State {
      /// Indicates that initial semantic work has not yet posted its result.
      Working,
      /// Requests a destination range and any descriptor needed for physical preparation.
      Prepare,
      /// Waits for an accepted file operation to finish preparing storage.
      Preparing,
      /// Requests CPU admission for the mapped output copy.
      Copy,
      /// Waits for the submitted copy continuation to settle.
      Copying,
      /// Allows cleanup and completion delivery with any captured error.
      Done
    };
    /// Owns the source annotation through asynchronous normalization.
    CoconutRecord record;
    /// Retains staged or borrowed input bytes and any associated lifetime controls.
    CoconutAnnotationInput input;
    /// Keeps the charged scratch region alive across the mapped copy.
    CompileAllowance arena;
    /// Holds handle capacity until physical output preparation returns.
    CompileAllowance descriptor;
    /// Exclusively owns mutable normalization and output state while the job is active.
    std::unique_ptr<Worker> worker;
    /// Routes both initial work and its continuation to the appropriate scheduler class.
    CompileTaskKind kind;
    /// Delivers success or failure after all scratch and input leases retire.
    CompileExecution::CompletionSource completion;
    /// Retains scheduler capacity for copying a prepared output without a second initial admission.
    CompileExecution::Continuation continuation;
    /// Tracks the next transition under the output lock.
    State state = State::Working;
    /// Preserves an asynchronous exception until controller settlement.
    std::exception_ptr error;

    /// Creates a completion source and selects the scheduler category for this job.
    NativeJob(CompileExecution& execution, CompileTaskKind task_kind)
        : kind(task_kind), completion(&execution) {}
  };

  /// Records a new output state or terminal error and signals readiness for another admission pass.
  /// Readiness only retries admission. File services perform physical work and CPU lanes copy
  /// mapped data.
  void post_output(const std::shared_ptr<NativeJob>& job, NativeJob::State state,
                   std::exception_ptr error) {
    {
      const std::lock_guard lock(outputs_mutex_);
      job->state = error ? NativeJob::State::Done : state;
      job->error = error;
    }
    output_readiness_->notify();
  }

  /// Retries bounded file and CPU submissions while retaining blocked requests, then releases all
  /// borrowed storage before settling completion.
  void pump_outputs(CompileExecution::Readiness& subscription) {
    auto& execution = request_.execution->execution();
    std::array<std::shared_ptr<NativeJob>, 2 * native_window> finished;
    std::size_t count = 0;
    {
      const std::lock_guard lock(outputs_mutex_);
      subscription.interests(CompileChange::Resources | CompileChange::Records);
      for (auto& entry : outputs_) {
        if (!entry)
          continue;
        const auto job = entry;
        if (job->state == NativeJob::State::Working || job->state == NativeJob::State::Preparing ||
            job->state == NativeJob::State::Copying)
          continue;
        CompileExecution::Readiness::Attempt attempt(&subscription);
        try {
          if (job->state != NativeJob::State::Done) {
            if (auto error = execution.interruption())
              std::rethrow_exception(error);
          }
          if (job->state == NativeJob::State::Prepare) {
            if (request_.records->staging->try_claim(job->worker->output.request()))
              job->state = NativeJob::State::Copy;
            else {
              if (!job->descriptor) {
                auto descriptor =
                    execution.try_reserve({.descriptors = 1}, request_.parent_allowance);
                if (!descriptor)
                  continue;
                job->descriptor = std::move(*descriptor);
              }
              auto operation = request_.execution->files().try_submit(
                  {.completed =
                       [this, job](std::exception_ptr error) {
                         post_output(job, NativeJob::State::Copy, error);
                       },
                   .work =
                       [this, job] {
                         request_.records->staging->prepare(job->worker->output.request(),
                                                            job->descriptor);
                       }});
              if (!operation)
                continue;  // Full retains this exact request and allowance.
              job->state = NativeJob::State::Preparing;
              attempt.commit();
            }
          }
          if (job->state == NativeJob::State::Copy) {
            // Every accepted physical operation has returned and closed its handle.
            job->descriptor = {};
            auto copy = job->continuation.try_submit(
                {.kind = job->kind,
                 .work =
                     [this, job](std::size_t, const CompileAllowance&) {
                       auto& worker = *job->worker;
                       worker.output.fill(request_.cancellation);
                       if (worker.pending)
                         native_staged(*worker.pending->product, job->kind, worker.output);
                       else if (worker.complete)
                         native_staged(*worker.complete, job->kind, worker.output);
                       worker.output = {};
                       worker.native.release_supplied();
                     },
                 .allowance = job->arena,
                 .finite_consumer = true,
                 .retain_workspace = false,
                 .completed =
                     [this, job](std::exception_ptr error) {
                       post_output(job, NativeJob::State::Done, error);
                     }});
            if (!copy)
              continue;
            job->state = NativeJob::State::Copying;
            attempt.commit();
          }
        } catch (...) {
          job->error = std::current_exception();
          job->state = NativeJob::State::Done;
        }
        if (job->state == NativeJob::State::Done)
          finished[count++] = std::move(entry);
      }
      CompileChange interests = CompileChange::None;
      for (const auto& entry : outputs_) {
        if (!entry)
          continue;
        if (entry->state == NativeJob::State::Prepare)
          interests |= CompileChange::Resources | CompileChange::Records;
        // Completion callbacks publish Copy before their retained scheduler record
        // becomes Continuation; its later Records return is still indispensable.
        if (entry->state == NativeJob::State::Copy)
          interests |= CompileChange::Records;
      }
      subscription.interests(interests);
    }
    for (const auto& job : std::span(finished).first(count)) {
      // No accepted operation or copy can still touch these PMR objects. Destroy
      // every view before returning its arena, and before controller observers.
      job->worker->output = {};
      job->worker->native.release_supplied();
      job->arena = {};
      job->descriptor = {};
      job->input = {};
      job->continuation = {};
      job->completion.settle(job->error);
    }
  }

  /// Reserves actual scratch before a scheduler record, retiring the source projection if necessary
  /// to let a pending copy complete.
  CompileExecution::Completion submit_native(const std::shared_ptr<NativeJob>& job,
                                             std::uint64_t bytes,
                                             std::function<void(const CompileAllowance&)> work,
                                             bool produces_output = true) {
    // Acquire actual scratch on the input/recovery controller before consuming a
    // scheduler record. Byte-waiting first steps must not fill that bounded queue
    // and strand the copy continuation which returns their only fitting arena.
    auto& execution = request_.execution->execution();
    const CompileResources resources{.bytes = bytes,
                                     .supplied_workspace = true,
                                     .completion_workspace = true,
                                     .workspace_class = detail::work_class(job->kind)};
    auto arena = execution.try_reserve(resources, request_.parent_allowance);
    // Immutable input has already been staged. A source cursor that cannot lend
    // its complete next draw must release its decoder before admission can wait.
    if (!arena && job->input.retire_projection)
      job->input.retire_projection();
    job->input.retire_projection = {};
    job->arena =
        arena ? std::move(*arena) : execution.reserve(resources, request_.parent_allowance);
    {
      const std::lock_guard lock(outputs_mutex_);
      auto free = std::ranges::find_if(outputs_, [](const auto& value) { return !value; });
      if (free == outputs_.end())
        throw std::logic_error("COCONut native window exceeded prepared output records");
      *free = job;
    }
    try {
      (void)request_.execution->execution().submit(
          {.kind = job->kind,
           .resources = {.bytes = bytes, .supplied_workspace = true},
           .work =
               [job, &execution, work = std::move(work), produces_output](
                   std::size_t, const CompileAllowance& allowance) {
                 job->arena = allowance;
                 job->worker->native.prepare_support(allowance.workspace());
                 work(allowance);
                 if (produces_output)
                   job->continuation = execution.retain_current(job->kind);
               },
           .allowance = job->arena,
           .finite_consumer = true,
           .retain_workspace = false,
           .completed =
               [this, job, produces_output](std::exception_ptr error) {
                 post_output(job,
                             produces_output ? NativeJob::State::Prepare : NativeJob::State::Done,
                             error);
               }});
    } catch (...) {
      post_output(job, NativeJob::State::Done, std::current_exception());
    }
    return job->completion.completion();
  }

  /// Registers settlement in the bounded completion window and joins accepted work if registration
  /// itself fails.
  template <class Settlement>
  static void track_native(BenchmarkCompletionWindow& window,
                           const CompileExecution::Completion& completion,
                           Settlement&& settlement) {
    try {
      window.push(completion, std::forward<Settlement>(settlement));
    } catch (...) {
      // Even allocation failure while registering controller settlement must join
      // a job whose file operation or mapped copy has already been accepted.
      const auto error = std::current_exception();
      try {
        completion.wait();
      } catch (...) {
      }
      std::rethrow_exception(error);
    }
  }

public:
  /// Borrows a request with pinned identity and physical membership, installs scheduler readiness
  /// and starts progress at zero.
  explicit Importer(const CoconutImportRequest& request)
      : request_(request),
        archive_worker_(request),
        assembly_workspace_(request.limits, request.cancellation),
        normalizations_(native_window,
                        request.execution ? &request.execution->execution() : nullptr) {
    if (request.execution)
      output_readiness_ = std::make_unique<CompileExecution::Readiness>(
          request.execution->execution(), CompileChange::None,
          [this](CompileExecution::Readiness& subscription, auto changes) {
            if (changes.retry ||
                includes(changes.causes, CompileChange::Records | CompileChange::Local |
                                             CompileChange::Interruption))
              pump_outputs(subscription);
          });
    if (request.input_identity.empty())
      invalid("missing pinned input identity");
    if (!request.physical_membership)
      invalid("missing physical membership admission");
    assembly_workspace_.recovery(request.recovery);
    if (request_.progress)
      request_.progress(0);
  }

  /// Drains normalization, stops recovery and removes readiness callbacks before releasing borrowed
  /// state.
  ~Importer() {
    try {
      normalizations_.drain();
    } catch (...) {
    }
    stop_recovery();
    output_readiness_.reset();
  }

  /// Waits for all admitted normalization jobs and runs controller settlement.
  void drain_normalization() { normalizations_.drain(); }

  /// Stops and joins recovery, then withdraws parked subscriptions before releasing immutable
  /// support.
  void stop_recovery() {
    if (recovery_controller_.joinable()) {
      recovery_controller_.request_stop();
      recovery_signal_->notify();
      recovery_controller_.join();
    }
    // Accepted recovery work has joined. Withdraw parked registrations before
    // releasing their support, even when a provider never settles its generation.
    for (;;) {
      std::shared_ptr<PendingNativeImage> row;
      {
        const std::lock_guard lock(groups_mutex_);
        if (pending_.empty())
          break;
        row = pending_.begin()->second;
      }
      retire_pending(row);
    }
    recovery_signal_->clear();
  }

  /// Releases archive decoder scratch when input custody must be suspended.
  void retire_scratch() noexcept { archive_worker_.native.retire(); }

  /// Resolves or probes physical membership, reporting local rejection when permitted by partial
  /// admission or the invalid-identity policy.
  std::optional<CoconutPhysicalImage> identify(const CoconutRecord& record, bool wait = false,
                                               bool report = false) {
    const auto reject = [&](std::string_view reason) {
      if (report && request_.rejected_object) {
        const auto sources = coconut_release_sources(request_.edition);
        const CoconutPhysicalImage available{record.namespace_hint.value_or(sources.front()),
                                             record.image_id, 0, record.file_name,
                                             request_.input_identity};
        request_.rejected_object(available, record, {}, reason, 0);
      }
    };
    try {
      return wait ? request_.physical_membership->resolve(request_.edition, record)
                  : request_.physical_membership->identify(request_.edition, record);
    } catch (const CoconutInputError& error) {
      if (!request_.accept_partial && !request_.reject_invalid_identities)
        throw;
      reject(error.what());
    } catch (const BenchmarkArchiveError& error) {
      if (!request_.accept_partial && !request_.reject_invalid_identities)
        throw;
      reject(error.what());
    } catch (const CoconutPhysicalMembershipError& error) {
      if (!request_.accept_partial && !request_.reject_invalid_identities)
        throw;
      reject(error.what());
    }
    return std::nullopt;
  }

  /// Checks PNG dimensions and adds the physical member name to input errors.
  dataset::MaskDimensions admit_png(CoconutNativeWorkspace& workspace, const CoconutRecord& record,
                                    std::span<const std::uint8_t> png,
                                    const CoconutPhysicalImage& physical) {
    try {
      return workspace.admit_png(record, png);
    } catch (const CoconutInputError& error) {
      throw CoconutInputError(physical.member + ": " + error.what());
    }
  }

  /// Applies the final source-order permutation to previously admitted inventory rows.
  void canonical_ordinals(std::vector<std::size_t> ordinals) {
    source_ordinals_ = std::move(ordinals);
    for (auto& [source, component] : components_) {
      (void)source;
      for (auto& image : component.inventory)
        image.source_ordinal = source_ordinals_.at(image.source_ordinal);
    }
  }

  /// Requests immutable staging when dependent Parquet work would exceed the protected completion
  /// workspace.
  bool stage_parquet_input(const CoconutRecord& record, std::span<const std::uint8_t> png) {
    if (!request_.execution || png.empty())
      return false;
    // Concurrent source windows may occupy every ordinary context. Retain an
    // Arrow batch only when its descendants fit the protected completion arena;
    // otherwise transfer immutable input before asking for an ordinary arena.
    const auto& completion = request_.execution->execution().workspace_plan().completion;
    constexpr auto annotation_class =
        static_cast<std::size_t>(detail::CompileWorkClass::Annotations);
    const auto capacity = annotation_class < completion.size() ? completion[annotation_class] : 0;
    try {
      if (reusable_native(record))
        return false;
      if (const auto physical = identify(record)) {
        std::size_t position = 0;
        if (const auto* reused = reusable_image(*physical, position))
          return assembly_workspace_.reuse_workspace_bytes(record, reused->index(), position) >
                 capacity;
      }
      const auto dimensions = assembly_workspace_.admit_png(record, png);
      const auto bytes =
          common::math::checked_add(assembly_workspace_.decoder_workspace_bytes(png),
                                    assembly_workspace_.support_workspace_bytes(
                                        record, std::uint64_t{dimensions.width} * dimensions.height,
                                        record.segments.size(), !request_.originals),
                                    "COCONut actual normalizer overflow");
      return bytes > capacity;
    } catch (const CoconutInputError&) {
      return false;
    }
  }

  /// Retains completed products and publishes labels or queues pending recovery and publishes
  /// provisional labels.
  void settle_worker(Worker& worker) {
    trace_benchmark_event(request_.trace, "benchmark.coconut.normalize_settled", [&] {
      const auto snapshot = request_.execution ? request_.execution->execution().snapshot()
                                               : detail::CompileExecutionSnapshot{};
      return nlohmann::json{{"source_ordinal", worker.position},
                            {"standalone_capacity", worker.native.retained_bytes()},
                            {"recovery_pending", bool(worker.pending)},
                            {"normal_locked", snapshot.normal_locked},
                            {"leased", snapshot.leased},
                            {"exceptional", snapshot.exceptional}};
    });
    if (worker.pending) {
      auto native = std::move(worker.pending);
      const auto& provisional = native->product;
      native->provisional_dependency = provisional->input_identity() + ".provisional";
      publish_labels(provisional, native->publication, true);
      defer_native(std::move(native));
    }
    if (worker.complete) {
      auto complete = std::move(worker.complete);
      if (!worker.saved && !worker.reused)
        settle_report(*complete);
      if (!worker.saved)
        retain_image(worker.position, complete);
      else
        complete_row();
      publish_labels(complete, worker.publication);
    }
  }

  /// Handles membership observations separately from mask work and admits bounded asynchronous jobs
  /// when a pipeline is supplied.
  void consume_group(std::size_t group, const CoconutRecord& record,
                     const CoconutAnnotationInput& input, std::size_t position = SIZE_MAX) {
    (void)group;
    if (position == SIZE_MAX)
      position = record.source_ordinal;
    if (input.membership) {
      if (request_.preparation_progress) {
        const std::lock_guard lock(progress_mutex_);
        ++parsed_rows_;
        if (parsed_rows_ == 1 || parsed_rows_ % kProgressQuantum == 0)
          request_.preparation_progress(CoconutPreparationStage::Annotations, parsed_rows_);
      }
      (void)identify(record);
      if (!request_.metadata_only)
        return;
    }
    if (!request_.execution || request_.metadata_only) {
      consume(record, input.png, {}, nullptr, position);
      return;
    }
    normalizations_.make_room();
    auto job =
        std::make_shared<NativeJob>(request_.execution->execution(), CompileTaskKind::Normalize);
    job->record = record;
    job->input = input;
    if (idle_.empty())
      job->worker = std::make_unique<Worker>(request_);
    else {
      job->worker = std::move(idle_.back());
      idle_.pop_back();
    }
    job->worker->position = position;
    auto& workspace = job->worker->native;
    if (request_.originals)
      workspace.originals({});
    std::size_t decode = 0;
    std::uint64_t support = 0;
    const auto physical = identify(record);
    std::size_t reused_position = 0;
    const auto* reused = physical ? reusable_image(*physical, reused_position) : nullptr;
    if (reusable_native(record,
                        position)) { /* Its immutable product already owns every output range. */
    } else if (reused)
      support = workspace.reuse_workspace_bytes(record, reused->index(), reused_position);
    else if (!input.png.empty()) {
      try {
        const auto dimensions = workspace.admit_png(record, input.png);
        decode = workspace.decoder_workspace_bytes(input.png);
        support = workspace.support_workspace_bytes(
            record, std::uint64_t{dimensions.width} * dimensions.height, record.segments.size(),
            !request_.originals);
      } catch (
          const CoconutInputError&) { /* The ordinary row policy reports malformed PNG input. */
      }
    }
    const auto bytes = common::math::checked_add(std::uint64_t{decode}, support,
                                                 "COCONut actual row workspace overflow");
    MMLTK_BENCHMARK_TRACE(request_.trace, "benchmark.coconut.normalize_request",
                          {"image_id", record.image_id}, {"source_ordinal", record.source_ordinal},
                          {"png_bytes", input.png.size()},
                          {"input_backing_bytes", input.live_bytes}, {"decoder_bytes", decode},
                          {"support_bytes", support}, {"workspace_bytes", bytes});
    job->input.admitted = {};
    auto completion =
        submit_native(job, bytes, [this, job, position](const CompileAllowance& allowance) {
          consume(job->record, job->input.png, allowance, job->worker.get(), position);
        });
    track_native(normalizations_, completion, [this, job](std::exception_ptr failure) {
      if (failure) {
        job->worker->complete.reset();
        job->worker->pending.reset();
        job->worker->native.release_supplied();
        std::rethrow_exception(failure);
      }
      settle_worker(*job->worker);
      idle_.push_back(std::move(job->worker));
    });
    if (input.admitted)
      input.admitted(completion);
  }

  /// Collects completed normalization jobs without draining every outstanding submission.
  void settle_normalizations() { normalizations_.reap(); }

  /// Drains normalization work and clears the completed groups' offered identity set.
  void collect_groups() {
    normalizations_.drain();
    offered_.clear();
  }

  /// Requires a complete retained image with matching physical member, annotation identity and
  /// settled original generation and digest.
  bool reusable_native(const CoconutRecord& record, std::size_t position = SIZE_MAX) {
    const auto admitted = identify(record);
    if (!admitted)
      return false;
    const auto& physical = *admitted;
    const auto& row =
        request_.records->row(position == SIZE_MAX ? record.source_ordinal : position);
    if (!row.complete() || !row.native())
      return false;
    auto original = original_input(physical.source);
    if (!original.terminal)
      return false;
    const auto& saved = row.native();
    const auto& lineage = saved->lineage().component;
    const auto identity = original.originals ? original.originals->identity(physical.source)
                          : request_.recovery
                              ? request_.recovery->original_identity(physical.source)
                              : std::string_view{};
    return lineage.annotation_input_identity == request_.input_identity &&
           saved->inventory().physical == physical &&
           lineage.original_generation == original.generation &&
           lineage.original_annotation_identity == identity;
  }

  /// Resolves an offered row and preserves permitted rejection results, propagating required mask
  /// failures outside partial admission.
  void consume(const CoconutRecord& record, std::span<const std::uint8_t> png,
               CompileAllowance allowance = {}, Worker* selected = nullptr,
               std::size_t position = SIZE_MAX, dataset::MaskDimensions dimensions = {}) {
    const auto admitted = identify(record, false, true);
    if (!admitted) {
      {
        const std::lock_guard lock(groups_mutex_);
        ++rows_;
      }
      retain_image(position == SIZE_MAX ? record.source_ordinal : position, {});
      return;
    }
    const auto& physical = *admitted;
    try {
      consume_image(record, physical, png, std::move(allowance), selected, position, dimensions);
    } catch (const CoconutInputError& error) {
      const bool required = !record.width || !record.height ||
                            std::ranges::any_of(record.segments, [](const auto& segment) {
                              return segment.isthing || !segment.valid;
                            });
      if (required && !request_.accept_partial)
        throw;
      if (position == SIZE_MAX)
        position = record.source_ordinal;
      if (request_.rejected_object)
        request_.rejected_object(physical, record, {}, error.what(), 0);
      auto product =
          CoconutNativeImage::rejected(record, physical, lineage_for(physical.source, nullptr, 0));
      {
        const std::lock_guard lock(groups_mutex_);
        ++rows_;
      }
      retain_image(position, std::move(product));
    }
  }

  /// Adds matching image and inventory records with empty label extents and original source
  /// position.
  static void append_image_identity(CoconutComponentBuilder& component,
                                    const CoconutPhysicalImage& physical,
                                    const CoconutRecord& record) {
    component.index.images.push_back(
        {physical.image_id, 0, 0, record.width, record.height, physical.shard, 0});
    component.inventory.push_back({physical, record.image_id, record.source_ordinal});
  }

  /// Reuses or decodes an image and defers original-mask recovery when its dependencies or extra
  /// workspace are unavailable.
  void consume_image(const CoconutRecord& record, const CoconutPhysicalImage& physical,
                     std::span<const std::uint8_t> png, CompileAllowance allowance,
                     Worker* selected, std::size_t position, dataset::MaskDimensions dimensions) {
    if (position == SIZE_MAX)
      position = record.source_ordinal;
    auto& worker = selected ? *selected : archive_worker_;
    auto& workspace = worker.native;
    if (request_.membership_ready && request_.originals && !request_.metadata_only) {
      const std::lock_guard lock(groups_mutex_);
      auto& component = components_[physical.source];
      component.edition = request_.edition;
      component.source = physical.source;
      component.annotation_input_identity = component.input_identity = request_.input_identity;
      component.index.source = coconut_index_source(physical.source);
      component.index.split = coconut_component_split(request_.edition, physical.source);
      append_image_identity(component, physical, record);
    }
    const bool normalize =
        !request_.metadata_only && std::ranges::find(request_.retained_sources, physical.source) ==
                                       request_.retained_sources.end();
    const auto original = normalize && request_.originals && physical.archive_identity == "pending"
                              ? CoconutOriginalReadiness{{}, false, 0}
                          : normalize ? original_input(physical.source)
                                      : CoconutOriginalReadiness{{}, true, 0};
    bool deferred = !original.terminal;
    if (request_.originals)
      workspace.originals(original.originals);
    const auto lineage = lineage_for(physical.source, workspace.recovery(), original.generation);
    std::shared_ptr<const CoconutNativeImage> saved;
    {
      const std::lock_guard lock(groups_mutex_);
      const auto& candidate = request_.records->row(position).native();
      if (normalize && !deferred && candidate && candidate->inventory().physical == physical &&
          candidate->lineage().component.annotation_input_identity == request_.input_identity &&
          candidate->lineage().component.original_generation == original.generation &&
          candidate->lineage().component.original_annotation_identity ==
              lineage->component.original_annotation_identity)
        saved = candidate;
    }
    std::size_t reused_position = 0;
    const auto* reused = normalize && !saved ? reusable_image(physical, reused_position) : nullptr;
    const auto publication =
        normalize ? request_.physical_membership->label_publication(request_.edition, physical)
                  : BenchmarkSourcePublication{};
    if (normalize && !saved && !reused && png.empty())
      throw CoconutInputError("missing required panoptic mask");
    std::size_t decode_bytes = 0;
    const auto inspect = [&](std::size_t) {
      if (!dimensions.width)
        dimensions = admit_png(workspace, record, png, physical);
      decode_bytes = workspace.decoder_workspace_bytes(png);
    };
    if (normalize && !reused && !saved) {
      if (request_.execution && !request_.execution->execution().on_lane())
        request_.execution->execution().run(CompileTaskKind::Projection, {}, inspect, allowance);
      else
        inspect(0);
    }
    if (reused)
      dimensions = {reused->index().images()[reused_position].width,
                    reused->index().images()[reused_position].height};
    auto upcoming = normalize && !saved
                        ? workspace.support_workspace_bytes(
                              record, std::uint64_t{dimensions.width} * dimensions.height,
                              record.segments.size(), !deferred)
                        : 0;
    const auto available =
        allowance && decode_bytes <= allowance.bytes() ? allowance.bytes() - decode_bytes : 0;
    // Originals may become ready after the actual PNG task was admitted. Keep
    // its support immutable and admit recovery independently if that new demand
    // cannot fit in the already supplied support range.
    if (!deferred && workspace.recovery() && allowance && upcoming > available)
      deferred = true;
    std::shared_ptr<const CoconutNativeImage> complete = saved;
    const auto work = [&](std::size_t) {
      throw_if_benchmark_cancelled(request_.cancellation);
      {
        const std::lock_guard lock(groups_mutex_);
        if (!offered_.insert(std::pair{physical.source, physical.image_id}).second)
          invalid("duplicate offered physical member: " + physical.member);
      }
      try {
        if (!normalize) {
          if (request_.metadata_only &&
              std::ranges::find(request_.retained_sources, physical.source) ==
                  request_.retained_sources.end()) {
            const std::lock_guard lock(groups_mutex_);
            auto& component = components_[physical.source];
            static_cast<CoconutComponentMetadata&>(component) = lineage->component;
            static_cast<NormalizedAnnotationMetadata&>(component.index) = lineage->index;
            append_image_identity(component, physical, record);
            if (component.recovery_policy)
              component.recovery.push_back({physical.image_id, 0, {}});
          }
        } else if (!saved) {
          if (reused)
            complete = workspace.reuse(
                record, physical, reused->index(), reused_position,
                reused->inventory_image(reused_position),
                reused->recovery_policy() ? &reused->recovery_image(reused_position) : nullptr,
                lineage, reused->image_input_identity(reused_position),
                reused->required_labels_valid(reused_position), &worker.output);
          else {
            workspace.decode(record, png, dimensions,
                             request_.execution
                                 ? request_.execution->execution().current_allowance().workspace()
                                 : std::span<std::byte>{});
            if (deferred) {
              auto native = std::make_shared<PendingNativeImage>();
              native->record = record;
              native->position = position;
              native->physical = physical;
              native->dimensions = dimensions;
              native->publication = publication;
              native->unlisted_segment = workspace.unlisted_segment();
              workspace.originals({});
              native->product =
                  workspace.finish(record, physical, dimensions, lineage, {}, &worker.output);
              worker.output.retain_support(workspace.support(record.segments.size()),
                                           native->support);
              worker.pending = std::move(native);
            } else
              complete = workspace.finish(record, physical, dimensions, lineage,
                                          request_.rejected_object, &worker.output);
          }
        }
      } catch (const CoconutInputError& error) {
        throw CoconutInputError(physical.member + ": " + error.what());
      }
      const std::lock_guard lock(groups_mutex_);
      ++rows_;
    };
    try {
      if (request_.execution && !request_.execution->execution().on_lane())
        request_.execution->execution().run(CompileTaskKind::Metadata, {}, work, allowance);
      else
        work(request_.execution ? request_.execution->execution().current_lane() : 0);
    } catch (...) {
      workspace.retire();
      throw;
    }
    worker.complete = std::move(complete);
    worker.publication = publication;
    worker.position = position;
    worker.saved = bool(saved);
    worker.reused = reused != nullptr;
    if (!normalize)
      complete_row();
    if (!request_.execution || !request_.execution->execution().on_lane()) {
      request_.records->staging->prepare(
          worker.output.request(), request_.execution ? &request_.execution->execution() : nullptr,
          request_.execution ? &request_.execution->files() : nullptr, request_.parent_allowance);
      worker.output.fill(request_.cancellation);
      if (worker.pending)
        native_staged(*worker.pending->product, CompileTaskKind::Normalize, worker.output);
      else if (worker.complete)
        native_staged(*worker.complete, CompileTaskKind::Normalize, worker.output);
      worker.output = {};
      settle_worker(worker);
    }
  }

  /// Drains normalization, checks full-release counts and joins recovery before returning
  /// components and retiring transient staging.
  std::vector<CoconutComponent> finish(bool partial = false) {
    BenchmarkCostSpan drain(request_.trace, BenchmarkCostKind::RecoveryDrain, [&] {
      const std::lock_guard lock(groups_mutex_);
      return nlohmann::json{{"edition", request_.edition},
                            {"rows", rows_},
                            {"input_identity", request_.input_identity}};
    });
    normalizations_.drain();
    if (partial && rows_ == 0 &&
        std::ranges::none_of(request_.records->rows(),
                             [](const auto& row) { return bool(row.native()); }))
      return {};
    if (partial && !request_.records->groups.empty())
      request_.records->rebase_parquet_segments();
    if (!partial && rows_ == 0)
      invalid("selected release contains no offered image rows");
    if (!partial && request_.expected_rows != 0 && rows_ != request_.expected_rows)
      invalid("offered row count does not match the selected release");
    if (request_.preparation_progress && request_.records->size() != 1 &&
        request_.records->size() % kProgressQuantum != 0)
      request_.preparation_progress(CoconutPreparationStage::Annotations, request_.records->size());
    const bool early_membership =
        request_.membership_ready && !request_.metadata_only && recovery_controller_.joinable();
    if (!request_.metadata_only) {
      request_.records->archive.reset();
      request_.records->document_complete =
          request_.records->document_complete || bool(request_.records->parquet);
      request_.records->parquet.reset();
      if (request_.input_finished)
        request_.input_finished();
    }
    if (early_membership)
      request_.membership_ready(assemble(true));
    {
      const std::lock_guard lock(progress_mutex_);
      {
        const std::lock_guard facts_lock(groups_mutex_);
        input_done_ = true;
      }
      // Serialize the last row and source closure so exactly one reports the
      // final partial quantum before recovery's physical eligibility join.
      if (completed_rows_ == rows_ && completed_rows_ != 1 &&
          completed_rows_ % kProgressQuantum != 0)
        report_rows();
    }
    recovery_signal_->notify();
    if (recovery_controller_.joinable())
      recovery_controller_.join();
    if (recovery_failure_)
      std::rethrow_exception(recovery_failure_);
    drain.finish();
    throw_if_benchmark_cancelled(request_.cancellation);
    auto result = assemble(request_.metadata_only);
    if (request_.membership_ready && !request_.metadata_only && !early_membership) {
      std::vector<CoconutComponent> membership;
      membership.reserve(result.size());
      for (const auto& component : result)
        membership.push_back(component.membership());
      request_.membership_ready(std::move(membership));
    }
    if (!request_.metadata_only)
      request_.records->retire_native();
    request_.records->staging->retire();
    return result;
  }

  /// Resolves final physical membership and assembles per-namespace rows, rejecting incompatible
  /// original generations.
  std::vector<CoconutComponent> assemble(bool metadata_only) {
    if (!metadata_only) {
      request_.parent_allowance.release_unused_continuation();
      BenchmarkCostSpan wait(request_.trace, BenchmarkCostKind::PhysicalWait, [&] {
        return nlohmann::json{{"edition", request_.edition},
                              {"rows", request_.records->size()},
                              {"input_identity", request_.input_identity}};
      });
      MMLTK_BENCHMARK_TRACE(request_.trace, "benchmark.annotations.physical_join_wait",
                            {"edition", request_.edition}, {"rows", request_.records->size()});
      request_.physical_membership->wait_sources(request_.edition);
      wait.finish();
      MMLTK_BENCHMARK_TRACE(request_.trace, "benchmark.annotations.physical_join_ready",
                            {"edition", request_.edition}, {"rows", request_.records->size()});
      for (std::size_t position = 0; position < request_.records->size(); ++position) {
        const auto& row = request_.records->row(position);
        if (!row.native())
          continue;
        if (!row.native()->image().width || !row.native()->image().height) {
          request_.records->native(position, {});
          continue;
        }
        const auto physical = identify(row.record(), true, true);
        if (physical) {
          const auto& lineage = row.native()->lineage().component;
          if (lineage.recovery_policy && lineage.source != physical->source)
            throw CoconutOriginalChanged(lineage.source);
          request_.records->native(position, CoconutNativeImage::bind(row.native(), *physical));
        } else {
          if (request_.execution) {
            const auto& previous = row.native()->inventory().physical;
            const auto root = request_.physical_membership->identity_root(previous.source);
            request_.execution->retire_labels(root, previous.image_id,
                                              row.native()->input_identity());
            request_.execution->retire_labels(root, previous.image_id,
                                              row.native()->input_identity() + ".provisional");
          }
          request_.records->native(position, {});
        }
      }
    }
    std::uint64_t image_count = 0, recovery_join_boxes = 0;
    BenchmarkCostSpan gather_cost(request_.trace, BenchmarkCostKind::ComponentGather, [&] {
      return nlohmann::json{{"edition", request_.edition},
                            {"rows_revisited", request_.records->size()},
                            {"images", image_count},
                            {"metadata_only", metadata_only},
                            {"input_identity", request_.input_identity}};
    });
    for (const auto& row : request_.records->rows())
      if (const auto& native = row.native();
          !metadata_only && native &&
          std::ranges::find(request_.retained_sources, native->lineage().component.source) ==
              request_.retained_sources.end()) {
        ++image_count;
        if (native->lineage().component.recovery_policy)
          recovery_join_boxes =
              std::max(recovery_join_boxes, std::uint64_t{native->boxes().size()});
      }
    if (metadata_only)
      for (const auto& [source, component] : components_) {
        (void)source;
        image_count += component.inventory.size();
      }
    // Layout references retain their credit through final assembly and intervening
    // inventory I/O; only finite CPU work enters the shared lane.
    auto merge_allowance =
        request_.execution
            ? request_.execution->execution().reserve(
                  coconut_component_assembly_resources(image_count, recovery_join_boxes),
                  request_.parent_allowance)
            : CompileAllowance{};
    std::map<CoconutImageNamespace, std::vector<CoconutComponentImage>> images;
    std::map<CoconutImageNamespace, AnnotationRejectCounts> rejected;
    const auto gather = [&](CoconutComponentImage chunk, const AnnotationRejectCounts& counts) {
      const auto source = chunk.component->source;
      images[source].push_back(chunk);
      rejected[source].accumulate(counts, "COCONut rejection count overflow");
    };
    const auto gather_images = [&](std::size_t) {
      if (!metadata_only)
        for (const auto& row : request_.records->rows()) {
          const auto& native = row.native();
          if (!native ||
              std::ranges::find(request_.retained_sources, native->lineage().component.source) !=
                  request_.retained_sources.end())
            continue;
          if (row.segment_ordinal() < native->segment_begin())
            invalid("native chunk ordinal exceeds its canonical row");
          gather({&native->lineage().component, &native->lineage().index, &native->image(),
                  native->boxes(), native->runs(), &native->inventory(), &native->recovery(),
                  row.segment_ordinal() - native->segment_begin(), &native->input_identity(),
                  native->required_labels_valid(), row.segment_ordinal_complete(),
                  native->admission()},
                 native->rejected());
        }
      if (metadata_only)
        for (auto& [source, component] : components_) {
          (void)source;
          for (std::size_t i = 0; i < component.inventory.size(); ++i)
            gather({&component,
                    &component.index,
                    &component.index.images[i],
                    {},
                    {},
                    &component.inventory[i],
                    component.recovery_policy ? &component.recovery[i] : nullptr,
                    0},
                   {});
        }
    };
    if (request_.execution)
      request_.execution->execution().run(CompileTaskKind::Metadata, {}, gather_images,
                                          merge_allowance);
    else
      gather_images(0);
    std::vector<CoconutComponent> result;
    for (auto& [source, rows] : images) {
      throw_if_benchmark_cancelled(request_.cancellation);
      if (!metadata_only && request_.originals &&
          (source == CoconutImageNamespace::CocoTrain ||
           source == CoconutImageNamespace::CocoValidation)) {
        auto original = request_.originals(source, true, {});
        original_owner_ = std::move(original.originals);
        assembly_workspace_.originals(original_owner_);
      }
      auto header = *rows.front().component;
      if (!metadata_only && request_.originals &&
          (source == CoconutImageNamespace::CocoTrain ||
           source == CoconutImageNamespace::CocoValidation)) {
        const auto original = request_.originals(source, true, {});
        header =
            lineage_for(source, assembly_workspace_.recovery(), original.generation)->component;
        for (const auto& row : rows)
          if (row.component->original_generation != header.original_generation ||
              row.component->original_annotation_identity != header.original_annotation_identity)
            throw CoconutOriginalChanged(source);
      }
      std::optional<std::uint64_t> source_extent;
      if ((request_.records->parquet || request_.records->document_complete) &&
          std::ranges::all_of(request_.records->rows(),
                              [](const auto& row) { return row.complete(); })) {
        source_extent = 0;
        for (const auto& row : request_.records->rows())
          *source_extent =
              common::math::checked_add(*source_extent, std::uint64_t{row.record().segments.size()},
                                        "COCONut source segment extent overflow");
      }
      auto component = assemble_coconut_component(
          header, rows, rejected[source], metadata_only, request_.records->size(), source_extent,
          source_ordinals_,
          request_.records->identity == request_.input_identity
              ? std::span<const CoconutComponent>(request_.records->inventories)
              : std::span<const CoconutComponent>{},
          *request_.physical_membership, metadata_only ? nullptr : assembly_workspace_.recovery(),
          request_.inventory_directory, request_.cancellation,
          request_.execution ? &request_.execution->storage() : nullptr, request_.execution,
          merge_allowance, request_.accept_partial || request_.reject_invalid_identities,
          [&](const CoconutInventoryImage& image, std::string_view reason) {
            if (request_.rejected_object) {
              CoconutRecord available;
              available.image_id = image.release_image_id;
              available.file_name = image.physical.member;
              request_.rejected_object(image.physical, available, {}, reason, 0);
            }
          },
          request_.trace);
      if (!component)
        continue;
      if (request_.records && metadata_only)
        request_.records->inventories.push_back(*component);
      result.push_back(std::move(*component));
    }
    throw_if_benchmark_cancelled(request_.cancellation);
    return result;
  }

private:
  /// Reports row progress in groups of 64 after the first row and at final closure.
  static constexpr std::uint64_t kProgressQuantum = 64;

  /// Probes the current COCO original snapshot or returns settled absence for unsupported inputs.
  CoconutOriginalReadiness original_input(CoconutImageNamespace source) const {
    if (request_.originals && (source == CoconutImageNamespace::CocoTrain ||
                               source == CoconutImageNamespace::CocoValidation))
      return request_.originals(source, false, {});
    return {{}, true, 0};
  }

  /// Shares per-namespace provenance keyed by the current original generation and annotation
  /// digest.
  std::shared_ptr<const CoconutNativeLineage> lineage_for(CoconutImageNamespace source,
                                                          const CoconutMaskRecovery* recovery,
                                                          std::uint64_t generation) {
    const auto original = recovery ? recovery->original_identity(source) : std::string_view{};
    const std::lock_guard lock(groups_mutex_);
    auto& lineage = lineages_[source];
    if (!lineage || lineage->component.original_generation != generation ||
        lineage->component.original_annotation_identity != original) {
      auto next = std::make_shared<CoconutNativeLineage>();
      auto& component = next->component;
      component.edition = request_.edition;
      component.source = source;
      component.annotation_input_identity = component.input_identity = request_.input_identity;
      component.original_generation = generation;
      component.original_annotation_identity = original;
      if (!original.empty())
        component.recovery_policy = kCoconutRecoveryPolicy;
      next->index.source = coconut_index_source(source);
      next->index.split = coconut_component_split(request_.edition, source);
      lineage = std::move(next);
    }
    return lineage;
  }

  /// Finds an exact physical image in reusable component views and returns its view-relative
  /// position.
  const CoconutComponent* reusable_image(const CoconutPhysicalImage& physical,
                                         std::size_t& position) const {
    for (const auto& component : request_.reusable_images) {
      if (component.source() != physical.source)
        continue;
      const auto images = component.index().images();
      const auto found = std::ranges::lower_bound(images, physical.image_id, {},
                                                  &NormalizedImage::source_image_id);
      if (found == images.end() || (*found).source_image_id != physical.image_id)
        continue;
      position = static_cast<std::size_t>(found - images.begin());
      if (component.inventory_image(position).physical == physical)
        return &component;
    }
    return nullptr;
  }

  /// Installs the native row under the group lock and advances completion progress.
  void retain_image(std::size_t position, std::shared_ptr<const CoconutNativeImage> product) {
    {
      const std::lock_guard lock(groups_mutex_);
      request_.records->native(position, std::move(product));
    }
    complete_row();
  }

  /// Publishes completed row totals and membership progress during metadata-only imports.
  void report_rows() {
    if (request_.progress)
      request_.progress(completed_rows_);
    if (request_.metadata_only && request_.preparation_progress)
      request_.preparation_progress(CoconutPreparationStage::Membership, completed_rows_);
  }

  /// Counts one settled row and reports the first, each complete quantum and the final partial
  /// group.
  void complete_row() {
    const std::lock_guard lock(progress_mutex_);
    ++completed_rows_;
    if (completed_rows_ != 1 && completed_rows_ % kProgressQuantum != 0) {
      const std::lock_guard facts_lock(groups_mutex_);
      if (!input_done_ || completed_rows_ != rows_)
        return;
    }
    report_rows();
  }

  /// Reports staged native output costs for the responsible scheduler category.
  void native_staged(const CoconutNativeImage& image, CompileTaskKind kind,
                     const CoconutNativeOutput& output) const {
    trace_benchmark_event(request_.trace, "benchmark.coconut.native_staged", [&] {
      const auto snapshot = request_.execution ? request_.execution->execution().snapshot()
                                               : detail::CompileExecutionSnapshot{};
      return nlohmann::json{{"image_id", image.inventory().physical.image_id},
                            {"kind", kind},
                            {"admitted_runs", image.admission() ? image.runs().size() : 0},
                            {"boxes", image.boxes().size()},
                            {"runs", image.runs().size()},
                            {"normal_locked", snapshot.normal_locked},
                            {"leased", snapshot.leased},
                            {"exceptional", snapshot.exceptional},
                            {"staged_bytes", output.staged_bytes()},
                            {"copied_bytes", output.copied_bytes()}};
    });
  }

  /// Flushes local degenerate-box diagnostics only for unrecovered images, leaving recovery
  /// omissions to the recipe.
  void settle_report(const CoconutNativeImage& image) {
    // Recovery omissions are reported later by the recipe. Metadata, retained
    // products and healthy rows must not flush another producer's report bytes.
    if (image.rejected().degenerate_boxes && !image.lineage().component.recovery_policy &&
        request_.image_terminal)
      request_.image_terminal();
  }

  /// Publishes retained label input with generation, dependency and precedence appropriate to
  /// provisional or final output.
  void publish_labels(std::shared_ptr<const CoconutNativeImage> image,
                      const BenchmarkSourcePublication& publication, bool provisional = false) {
    if (!request_.execution)
      return;
    const auto& physical = image->inventory().physical;
    const auto& lineage = image->lineage().component;
    request_.execution->labels_ready(
        publication, physical.image_id, CoconutNativeImage::labels(image),
        provisional ? image->input_identity() + ".provisional" : image->input_identity(),
        lineage.original_generation,
        provisional                                ? 0U
        : lineage.edition == CoconutEdition::Large ? 2U
                                                   : 1U);
  }

  /// Registers a deferred row and starts the recovery controller on demand, propagating any earlier
  /// controller failure.
  void defer_native(std::shared_ptr<PendingNativeImage> native) {
    const std::lock_guard lock(groups_mutex_);
    if (recovery_failure_)
      std::rethrow_exception(recovery_failure_);
    pending_.emplace(native->position, native);
    recovery_signal_->enqueue(native);
    if (!recovery_controller_.joinable())
      recovery_controller_ = std::jthread([this](std::stop_token stop) {
        try {
          recover_pending(stop);
        } catch (...) {
          const std::lock_guard failure_lock(groups_mutex_);
          recovery_failure_ = std::current_exception();
        }
        recovery_signal_->notify();
      });
    recovery_signal_->notify();
  }

  /// Rechecks physical and original readiness around asynchronous recovery and retains immutable
  /// support through any necessary retries.
  void recover_pending(std::stop_token stop) {
    const auto signal = recovery_signal_;
    const std::stop_callback stopping(stop, [signal] { signal->notify(); });
    std::unique_ptr<CompileExecution::Readiness> interrupted;
    if (request_.execution)
      interrupted = std::make_unique<CompileExecution::Readiness>(
          request_.execution->execution(), CompileChange::Interruption,
          [signal](CompileExecution::Readiness&, auto change) {
            if (includes(change.causes, CompileChange::Interruption))
              signal->notify();
          });
    std::vector<std::unique_ptr<Worker>> idle_recovery;
    BenchmarkCompletionWindow ready(
        native_window, request_.execution ? &request_.execution->execution() : nullptr);
    for (;;) {
      const auto observed = signal->revision.load(std::memory_order_acquire);
      ready.reap();
      if (stop.stop_requested()) {
        ready.drain();
        return;
      }
      if (request_.execution)
        if (auto error = request_.execution->execution().interruption())
          std::rethrow_exception(error);
      throw_if_benchmark_cancelled(request_.cancellation);
      std::array<std::shared_ptr<PendingNativeImage>, native_window> pending;
      std::size_t count = 0;
      bool done = false, empty = false;
      {
        const std::lock_guard lock(groups_mutex_);
        done = input_done_;
        empty = pending_.empty();
      }
      while (count < pending.size()) {
        auto next = signal->take();
        if (!next)
          break;
        pending[count++] = std::move(next);
      }
      if (empty && done) {
        ready.drain();
        const std::lock_guard lock(groups_mutex_);
        if (pending_.empty())
          return;
        continue;
      }
      bool progressed = false;
      for (const auto& native : std::span(pending).first(count)) {
        MMLTK_BENCHMARK_TRACE(request_.trace, "benchmark.coconut.recovery_observed",
                              {"image_id", native->record.image_id},
                              {"source_ordinal", native->position});
        const auto physical =
            request_.physical_membership->readiness(request_.edition, native->record);
        const auto source = physical.image ? physical.image->source : native->physical.source;
        auto original = original_input(source);
        // Physical custody is per row, including a terminal image awaiting its
        // originals. The snapshot already owns its next-change registration.
        if ((!physical.terminal || !original.terminal) &&
            (!native->physical_change || native->physical_change.ready())) {
          native->physical_change = physical.changed;
          native->physical_change.subscribe([weak_signal = std::weak_ptr(signal),
                                             weak = std::weak_ptr(native)](std::exception_ptr) {
            if (auto ready_signal = weak_signal.lock())
              if (auto row = weak.lock())
                ready_signal->enqueue(row);
          });
        }
        signal->observe_original(native, source, original);
        const bool recovered_identity =
            native->recovered && physical.image && *physical.image == native->physical;
        if (recovered_identity && original.generation != native->original_generation)
          throw CoconutOriginalChanged(source);
        if (recovered_identity && physical.terminal && original.terminal) {
          settle_report(*native->product);
          retire_pending(native);
          continue;
        }
        if ((!physical.image && !physical.terminal) || !original.terminal || recovered_identity) {
          MMLTK_BENCHMARK_TRACE(request_.trace, "benchmark.coconut.recovery_parked",
                                {"image_id", native->record.image_id}, {"source", source},
                                {"physical_generation", physical.generation},
                                {"original_generation", original.generation},
                                {"physical_ready", bool(physical.image)},
                                {"original_ready", original.terminal});
          signal->park(native);
          continue;
        }
        signal->working(native);
        progressed = true;
        if (native->recovered) {
          if (request_.execution)
            request_.execution->retire_labels(
                request_.physical_membership->identity_root(native->physical.source),
                native->physical.image_id, native->product->input_identity());
          native->product.reset();
          native->recovered = false;
        }
        if (!physical.image) {
          (void)identify(native->record, true, true);
          if (request_.execution)
            request_.execution->retire_labels(
                request_.physical_membership->identity_root(native->physical.source),
                native->physical.image_id, native->provisional_dependency);
          retain_pending(native, {});
          retire_pending(native);
          continue;
        }
        native->physical = *physical.image;
        native->physical_generation = physical.generation;
        native->original_generation = original.generation;
        native->publication =
            request_.physical_membership->label_publication(request_.edition, native->physical);
        ready.make_room();
        auto worker = idle_recovery.empty() ? std::make_unique<Worker>(request_)
                                            : std::move(idle_recovery.back());
        if (!idle_recovery.empty())
          idle_recovery.pop_back();
        worker->native.originals(original.originals);
        const bool unchanged = native->product && native->product->can_finalize_unchanged();
        const auto pixels = std::uint64_t{native->dimensions.width} * native->dimensions.height;
        const auto bytes = unchanged ? 0
                                     : worker->native.support_workspace_bytes(
                                           native->record, pixels, native->record.segments.size());
        MMLTK_BENCHMARK_TRACE(request_.trace, "benchmark.coconut.recovery_ready",
                              {"image_id", native->record.image_id}, {"source", source},
                              {"physical_generation", physical.generation},
                              {"original_generation", original.generation},
                              {"support_bytes", bytes});
        const auto recover = [this, native, original, unchanged](Worker& target) {
          throw_if_benchmark_cancelled(request_.cancellation);
          auto& workspace = target.native;
          const auto lineage =
              lineage_for(native->physical.source, workspace.recovery(), original.generation);
          if (unchanged)
            native->product = CoconutNativeImage::bind(native->product, native->physical, lineage);
          else {
            workspace.borrow_support(native->record, native->support, native->dimensions,
                                     native->unlisted_segment);
            native->product = workspace.finish(native->record, native->physical, native->dimensions,
                                               lineage, request_.rejected_object, &target.output);
          }
          target.complete = native->product;
          trace_benchmark_event(request_.trace, "benchmark.coconut.native_finalized", [&] {
            return benchmark_observation_fields(
                CoconutNativeObservation{native->physical.image_id, native->product->boxes().size(),
                                         native->product->runs().size(),
                                         native->product->recovery().objects.size(), unchanged});
          });
        };
        const auto settle = [this, native, original](std::exception_ptr failure) {
          if (failure) {
            native->product.reset();
            std::rethrow_exception(failure);
          }
          const auto current = original_input(native->physical.source);
          if (current.generation != original.generation)
            throw CoconutOriginalChanged(native->physical.source);
          const auto current_physical =
              request_.physical_membership->readiness(request_.edition, native->record);
          if (!current_physical.image || *current_physical.image != native->physical) {
            // The immutable PNG support remains valid while its physical join is
            // withdrawn. Re-arm that record without retaining the finished arena.
            native->product.reset();
            recovery_signal_->retry(native);
            return;
          }
          retain_pending(native, native->product);
          publish_labels(native->product, native->publication);
          native->recovered = true;
          if (current_physical.terminal) {
            settle_report(*native->product);
            retire_pending(native);
          } else {
            // Recovery's result is usable now, but its immutable input support and
            // subscription remain until physical eligibility admits that identity.
            // Rechecking through the ready queue closes changes during CPU work.
            recovery_signal_->retry(native);
          }
          MMLTK_BENCHMARK_TRACE(request_.trace, "benchmark.coconut.recovery_settled",
                                {"image_id", native->record.image_id},
                                {"source", native->physical.source},
                                {"physical_terminal", current_physical.terminal});
        };
        if (request_.execution) {
          auto job = std::make_shared<NativeJob>(request_.execution->execution(),
                                                 CompileTaskKind::Recovery);
          job->worker = std::move(worker);
          auto completion = submit_native(
              job, bytes, [recover, job](const CompileAllowance&) { recover(*job->worker); },
              !unchanged);
          track_native(ready, completion, [&, job, settle](std::exception_ptr failure) {
            settle(failure);
            job->worker->complete.reset();
            idle_recovery.push_back(std::move(job->worker));
          });
          completion.subscribe([signal](std::exception_ptr) { signal->notify(); });
        } else {
          recover(*worker);
          if (!unchanged) {
            request_.records->staging->prepare(worker->output.request());
            worker->output.fill(request_.cancellation);
            native_staged(*native->product, CompileTaskKind::Recovery, worker->output);
            worker->output = {};
          }
          settle({});
          worker->complete.reset();
          idle_recovery.push_back(std::move(worker));
        }
      }
      if (!progressed && !count) {
        std::unique_lock lock(signal->mutex);
        signal->changed.wait(lock, [&] {
          return stop.stop_requested() ||
                 signal->revision.load(std::memory_order_acquire) != observed;
        });
      }
    }
  }

  /// Borrows options, callbacks and shared owners through final importer shutdown.
  const CoconutImportRequest& request_;
  /// Reuses decoder state for synchronous archive rows.
  Worker archive_worker_;
  /// Supplies resource estimates and recovery inputs for final component assembly.
  CoconutNativeWorkspace assembly_workspace_;
  /// Keeps the original snapshot alive during final per-source assembly.
  std::shared_ptr<const CoconutRecoveryOriginals> original_owner_;
  /// Owns deferred rows by retained record position until recovery retires them.
  std::unordered_map<std::size_t, std::shared_ptr<PendingNativeImage>> pending_;

  /// Coordinates recovery through intrusive ready links and weak subscriptions without scanning the
  /// backlog or retaining the importer.
  struct RecoverySignal : std::enable_shared_from_this<RecoverySignal> {
    /// Uses the deferred row's readiness vocabulary for all queue transitions.
    using State = PendingNativeImage::Readiness;
    /// Serializes queue links, readiness changes and original notification groups.
    std::mutex mutex;
    /// Wakes the recovery controller when dependency or completion state may have changed.
    std::condition_variable changed;
    /// Tracks wake generations to avoid missing changes between inspection and waiting.
    std::atomic<std::uint64_t> revision{0};
    /// Owns the front of the linked ready queue.
    std::shared_ptr<PendingNativeImage> first;
    /// Borrows the final queued row for constant-time append.
    PendingNativeImage* last = nullptr;

    /// Shares one original-input notification subscription among rows waiting on the same
    /// generation.
    struct OriginalGroup {
      /// Weakly indexes waiting rows by position so subscriptions cannot prolong their lifetime.
      std::unordered_map<std::size_t, std::weak_ptr<PendingNativeImage>> rows;
      /// Remembers a completed notification for rows joining after delivery.
      bool delivered = false;
    };

    /// Groups waiters and delivery receipts by namespace and original generation.
    std::map<PendingNativeImage::OriginalWait, OriginalGroup> originals;
    /// Receives optional subscription and notification diagnostics.
    BenchmarkTraceSink trace;

    /// Retains the trace sink independently of importer lifetime.
    explicit RecoverySignal(BenchmarkTraceSink observer) : trace(std::move(observer)) {}

    /// Clears subscriptions and breaks remaining ready links on destruction.
    ~RecoverySignal() { clear(); }

    /// Detaches the queue under lock and releases retained rows iteratively outside it.
    void clear() {
      std::shared_ptr<PendingNativeImage> rows;
      {
        const std::lock_guard lock(mutex);
        originals.clear();
        rows = std::move(first);
        last = nullptr;
      }
      // Releasing immutable support can notify other resource owners. Do it
      // outside the readiness lock and break the shared links iteratively.
      while (rows) {
        auto row = std::move(rows);
        rows = std::move(row->next_ready);
      }
    }

    /// Removes a locked row's generation membership while preserving the shared notification
    /// receipt.
    void remove_original(const std::shared_ptr<PendingNativeImage>& row) {
      if (!row->original_wait)
        return;
      const auto found = originals.find(*row->original_wait);
      if (found != originals.end()) {
        found->second.rows.erase(row->position);
        if (found->second.rows.empty())
          found->second.rows = decltype(found->second.rows){};
      }
      row->original_wait.reset();
      // Retain one receipt per observed namespace/generation, never per retired
      // row. Later observations join its existing callback or immediate delivery.
    }

    /// Registers a row before subscribing to its original generation and queues it immediately if
    /// delivery already occurred.
    void observe_original(const std::shared_ptr<PendingNativeImage>& row,
                          CoconutImageNamespace source, const CoconutOriginalReadiness& original) {
      const PendingNativeImage::OriginalWait key{source, original.generation};
      bool subscribe = false;
      {
        const std::lock_guard lock(mutex);
        if (original.terminal || !original.changed) {
          remove_original(row);
          return;
        }
        if (row->original_wait == key)
          return;
        remove_original(row);
        auto [group, inserted] = originals.try_emplace(key);
        if (group->second.delivered) {
          enqueue_locked(row);
          return;
        }
        group->second.rows.emplace(row->position, row);
        row->original_wait = key;
        subscribe = inserted;
      }
      if (!subscribe)
        return;
      MMLTK_BENCHMARK_TRACE(trace, "benchmark.coconut.original_subscribed", {"source", source},
                            {"generation", original.generation});
      // Membership precedes subscription. A completion that raced its snapshot
      // delivers immediately; callbacks never capture a row or importer.
      original.changed.subscribe([weak = weak_from_this(), key](std::exception_ptr) {
        if (auto signal = weak.lock())
          signal->original_ready(key);
      });
    }

    /// Wakes still-live rows waiting on a changed original generation and records delivery for
    /// later subscribers.
    void original_ready(PendingNativeImage::OriginalWait key) {
      std::size_t count = 0;
      {
        const std::lock_guard lock(mutex);
        const auto found = originals.find(key);
        if (found == originals.end())
          return;
        if (trace.accepts("benchmark.coconut.original_notified"))
          count = found->second.rows.size();
        for (const auto& [position, weak] : found->second.rows) {
          (void)position;
          if (auto row = weak.lock()) {
            row->original_wait.reset();
            enqueue_locked(row);
          }
        }
        found->second = OriginalGroup{.rows = {}, .delivered = true};
      }
      MMLTK_BENCHMARK_TRACE(trace, "benchmark.coconut.original_notified", {"source", key.first},
                            {"generation", key.second}, {"rows", count});
    }

    /// Links a ready row at the tail under lock and advances the wake generation.
    void append(const std::shared_ptr<PendingNativeImage>& row) {
      row->readiness = State::Ready;
      if (last)
        last->next_ready = row;
      else
        first = row;
      last = row.get();
      revision.fetch_add(1, std::memory_order_release);
      changed.notify_all();
    }

    /// Queues a parked row or records a racing notification while a row is being checked.
    void enqueue_locked(const std::shared_ptr<PendingNativeImage>& row) {
      if (row->readiness == State::Checking)
        row->notified = true;
      else if (row->readiness == State::Parked)
        append(row);
    }

    /// Accepts a dependency notification under the readiness lock.
    void enqueue(const std::shared_ptr<PendingNativeImage>& row) {
      const std::lock_guard lock(mutex);
      enqueue_locked(row);
    }

    /// Unlinks the first ready row for exclusive inspection or returns empty.
    std::shared_ptr<PendingNativeImage> take() {
      const std::lock_guard lock(mutex);
      if (!first)
        return {};
      auto row = std::move(first);
      first = std::move(row->next_ready);
      if (!first)
        last = nullptr;
      row->readiness = State::Checking;
      row->notified = false;
      return row;
    }

    /// Waits for a dependency notification or immediately requeues an already notified row.
    void park(const std::shared_ptr<PendingNativeImage>& row) {
      const std::lock_guard lock(mutex);
      if (row->notified)
        append(row);
      else
        row->readiness = State::Parked;
    }

    /// Marks an inspected row as owned by an active recovery task.
    void working(const std::shared_ptr<PendingNativeImage>& row) {
      const std::lock_guard lock(mutex);
      row->readiness = State::Working;
    }

    /// Returns a settled row to the queue for fresh dependency checks.
    void retry(const std::shared_ptr<PendingNativeImage>& row) {
      const std::lock_guard lock(mutex);
      append(row);
    }

    /// Marks a row inactive and removes its original-generation membership.
    void retire(const std::shared_ptr<PendingNativeImage>& row) {
      const std::lock_guard lock(mutex);
      row->readiness = State::Retired;
      remove_original(row);
    }

    /// Advances the wake generation and signals waiters without adding a row.
    void notify() {
      {
        const std::lock_guard lock(mutex);
        revision.fetch_add(1, std::memory_order_release);
      }
      changed.notify_all();
    }
  };

  /// Installs a deferred product in its retained slot and counts the row only once across retries.
  void retain_pending(const std::shared_ptr<PendingNativeImage>& native,
                      std::shared_ptr<const CoconutNativeImage> product) {
    {
      const std::lock_guard lock(groups_mutex_);
      request_.records->native(native->position, std::move(product));
    }
    if (!std::exchange(native->counted, true))
      complete_row();
  }

  /// Withdraws readiness and physical subscriptions before removing the pending owner.
  void retire_pending(const std::shared_ptr<PendingNativeImage>& native) {
    recovery_signal_->retire(native);
    native->physical_change = {};
    {
      const std::lock_guard lock(groups_mutex_);
      pending_.erase(native->position);
    }
    MMLTK_BENCHMARK_TRACE(request_.trace, "benchmark.coconut.recovery_retired",
                          {"image_id", native->record.image_id},
                          {"source_ordinal", native->position});
  }

  /// Shares queue state with weak dependency callbacks and the recovery controller.
  std::shared_ptr<RecoverySignal> recovery_signal_ =
      std::make_shared<RecoverySignal>(request_.trace);
  /// Propagates the first controller exception to later submissions or final settlement.
  std::exception_ptr recovery_failure_;
  /// Indicates that all source input has closed and final row progress may settle.
  bool input_done_ = false;
  /// Runs deferred dependency checks and recovery independently of source parsing.
  std::jthread recovery_controller_;
  /// Protects pending membership, retained records and shared source state.
  std::mutex groups_mutex_;
  /// Serializes progress counters with source closure and final reporting.
  std::mutex progress_mutex_;
  /// Counts settled rows including rejected inputs and completed deferred work.
  std::uint64_t completed_rows_ = 0;
  /// Counts offered rows for release-size checks and final progress.
  std::uint64_t rows_ = 0;
  /// Counts parsed membership observations for annotation preparation updates.
  std::uint64_t parsed_rows_ = 0;
  /// Serializes asynchronous job transitions and output admission retries.
  std::mutex outputs_mutex_;
  /// Retains one bounded output slot per possible normalization and recovery job.
  std::array<std::shared_ptr<NativeJob>, 2 * native_window> outputs_{};
  /// Subscribes to scheduler changes that can unblock physical preparation or mapped copying.
  std::unique_ptr<CompileExecution::Readiness> output_readiness_;
  /// Bounds outstanding normalizations and settles workers on the controller.
  BenchmarkCompletionWindow normalizations_;
  /// Retains workers available for reuse after normalization.
  std::vector<std::unique_ptr<Worker>> idle_;
  /// Tracks physical namespace and image ID pairs to detect duplicate offers.
  std::set<std::pair<CoconutImageNamespace, std::uint64_t>> offered_;
  /// Shares current immutable provenance among images in a namespace.
  std::map<CoconutImageNamespace, std::shared_ptr<const CoconutNativeLineage>> lineages_;
  /// Collects per-namespace metadata and inventory for component assembly.
  std::map<CoconutImageNamespace, CoconutComponentBuilder> components_;
  /// Maps preliminary row positions to canonical source order for final placement.
  std::vector<std::size_t> source_ordinals_;
};

/// Joins masks to ready annotations using one forward archive walk and retained locators from the
/// same generation.
class AnnotationMaskStream final {
  /// Tracks an offered mask's destination and whether processing is complete.
  struct Mask {
    /// Indexes the annotation record that requested this member.
    std::size_t position;
    /// Prevents repeated normalization of an already handled mask.
    bool consumed = false;
  };

public:
  /// Borrows the importer and records, sharing their archive and choosing the release-specific mask
  /// prefix.
  AnnotationMaskStream(const CoconutImportRequest& request, CoconutAnnotationRecords& records,
                       Importer& importer)
      : request_(request),
        records_(records),
        importer_(importer),
        archive_(records.archive),
        prefix_(request.edition == CoconutEdition::XLarge  ? "coconuts_xlarge/panseg/"
                : request.edition == CoconutEdition::Large ? "panoptic_object365/"
                                                           : "panoptic_o365val_v3/") {}

  /// Retires decoder scratch and pauses any retained archive.
  ~AnnotationMaskStream() {
    importer_.retire_scratch();
    if (archive_)
      archive_->pause();
  }

  /// Registers a unique mask, seeks or scans to it and defers context-dependent members to the
  /// ordered remainder pass.
  void consume(std::size_t position) {
    const auto& record = records_.record(position);
    const auto member = prefix_ + record.physical_stem + ".png";
    const auto [mask, inserted] = wanted_.emplace(member, Mask{position});
    if (!inserted)
      invalid("duplicate offered mask: " + member);
    ensure();
    if (archive_->has_member(member) && !archive_->direct_member(member))
      return;
    bool found = archive_->seek(member, request_.cancellation);
    if (!found) {
      if (forward_ && archive_->position() != forward_ordinal_)
        (void)archive_->seek(*forward_, request_.cancellation);
      while (archive_->next(request_.cancellation)) {
        forward_ = archive_->member_position();
        forward_ordinal_ = archive_->position();
        if (request_.preparation_progress &&
            (forward_ordinal_ == 0 || (forward_ordinal_ + 1) % 64 == 0))
          request_.preparation_progress(CoconutPreparationStage::Archive, forward_ordinal_ + 1);
        if (archive_->member() == member) {
          found = true;
          break;
        }
      }
    }
    if (!found)
      importer_.consume_group(0, record, {}, position);
    else
      consume_current(position);
    mask->second.consumed = true;
  }

  /// Consumes a known directly accessible or current member while restoring the prior cursor,
  /// returning false when deferred.
  bool consume_known(std::size_t position) {
    const auto& record = records_.record(position);
    const auto member = prefix_ + record.physical_stem + ".png";
    auto& mask = wanted_.try_emplace(member, Mask{position}).first->second;
    if (mask.consumed)
      return true;
    if (!archive_->has_member(member))
      return false;
    const auto cursor = archive_->member_position();
    const auto ordinal = archive_->position();
    const bool current = archive_->member() == member;
    if (!current && !archive_->direct_member(member))
      return false;
    const bool retained_cursor = ensure();
    if ((!retained_cursor || !current) && !archive_->seek(member, request_.cancellation))
      invalid("discovered mask disappeared from its archive generation");
    consume_current(position);
    mask.consumed = true;
    if (archive_->position() != ordinal)
      (void)archive_->seek(cursor, request_.cancellation);
    return true;
  }

  /// Pauses archive work and drains normalization before running metadata work larger than ordinary
  /// workspace capacity.
  void metadata(std::uint64_t bytes, const std::function<void()>& work) {
    if (request_.execution && bytes > request_.execution->execution().workspace_capacity()) {
      if (archive_)
        pause();
      importer_.drain_normalization();
    }
    work();
  }

  /// Ensures the forward archive is available again after suspension.
  void resume() { (void)ensure(); }

  /// Suspends an existing cursor and releases archive decoder scratch.
  void suspend() {
    if (archive_)
      pause();
  }

  /// Visits deferred members in one ordered pass, forwarding misses and rejecting duplicate masks
  /// or unmatched non-XL masks.
  void finish() {
    if (!archive_)
      return;
    std::vector<std::string> pending;
    for (const auto& [member, mask] : wanted_) {
      if (mask.consumed)
        continue;
      if (!archive_->has_member(member)) {
        importer_.consume_group(0, records_.record(mask.position), {}, mask.position);
        continue;
      }
      pending.push_back(member);
    }
    // Context-dependent and compressed inputs share one ordered remainder pass.
    // Never replay their prefix independently for each out-of-order annotation.
    archive_->visit_known(
        pending,
        [&](std::size_t i) {
          auto& mask = wanted_.at(pending[i]);
          consume_current(mask.position);
          mask.consumed = true;
        },
        request_.cancellation);
    archive_->inspect_members([&](std::string_view member, bool conflict) {
      if (!member.starts_with(prefix_) || !member.ends_with(".png"))
        return;
      if (!wanted_.contains(std::string(member))) {
        if (request_.edition != CoconutEdition::XLarge)
          invalid("extra mask without annotation: " + std::string(member));
        return;
      }
      if (conflict)
        invalid("duplicate archive mask: " + std::string(member));
    });
    pause();
  }

private:
  /// Retires scratch and suspends archive custody against the parent grant.
  void pause() {
    importer_.retire_scratch();
    archive_->suspend(request_.parent_allowance);
    paused_ = true;
  }

  /// Stages the current bounded regular PNG as immutable input before independent normalization
  /// admission.
  void consume_current(std::size_t position) {
    const auto& record = records_.record(position);
    archive_->require_regular(request_.limits.max_png_bytes);
    const auto bytes = common::math::checked_cast<std::size_t>(archive_->size(),
                                                               "COCONut PNG source range overflow");
    CoconutStaging::Request range(bytes, alignof(std::uint8_t));
    records_.staging->prepare(
        range, request_.execution ? &request_.execution->execution() : nullptr,
        request_.execution ? &request_.execution->files() : nullptr, request_.parent_allowance);
    const auto output = range.target();
    archive_->read_into({reinterpret_cast<std::uint8_t*>(output.data()), output.size()},
                        request_.cancellation);
    auto staged = range.bytes();
    CoconutAnnotationInput input{
      .png = {reinterpret_cast<const std::uint8_t*>(staged.values.data()), staged.values.size()},
      .backing = std::move(staged.owner),
      .live_bytes = staged.values.size(),
      .retire_projection = [&] { pause(); }};
    importer_.consume_group(0, record, input, position);
    if (paused_)
      (void)ensure();
  }

  /// Opens or resumes the bounded archive reader and reports whether the current cursor was
  /// retained.
  bool ensure(std::uint64_t = 0) {
    // Only the actual bounded source read/parser window belongs to this cursor.
    // Semantic descendants own staged immutable input and reserve independently.
    constexpr std::uint64_t source_window = 0;
    if (!archive_) {
      archive_ = std::make_shared<Archive>(
          request_.mask_archive, request_.execution ? &request_.execution->execution() : nullptr,
          source_window, request_.parent_allowance, 1, true, CompileAllowance{}, 1024, 1, 32768,
          request_.trace);
      records_.archive = archive_;
      admitted_ = true;
    } else if (paused_ || !admitted_) {
      archive_->suspend(request_.parent_allowance);
      while (!archive_->try_resume(source_window, request_.parent_allowance, 1)) {
        const auto generation =
            request_.execution ? request_.execution->execution().admission_generation() : 0;
        importer_.drain_normalization();
        if (archive_->try_resume(source_window, request_.parent_allowance, 1))
          break;
        if (request_.execution) {
          auto pressure = request_.execution->execution().defer_resources(
              archive_->resume_requirement(source_window, 1), request_.parent_allowance);
          request_.execution->execution().wait_for_admission_change(generation);
        }
      }
      admitted_ = true;
      paused_ = false;
      return false;
    }
    return true;
  }

  /// Borrows release paths, limits and scheduling controls throughout mask joining.
  const CoconutImportRequest& request_;
  /// Borrows retained annotation rows, staging allocation and shared archive custody.
  CoconutAnnotationRecords& records_;
  /// Borrows the controller that consumes each staged mask or missing input.
  Importer& importer_;
  /// Shares the archive generation containing forward state and member locators.
  std::shared_ptr<Archive> archive_;
  /// Selects the directory containing PNG masks for the active edition.
  std::string prefix_;
  /// Associates offered member names with their annotation positions and completion state.
  std::unordered_map<std::string, Mask> wanted_;
  /// Remembers the last forward locator across direct member seeks.
  std::optional<Archive::MemberPosition> forward_;
  /// Stores the archive ordinal used to detect displacement from the forward cursor.
  std::uint64_t forward_ordinal_ = 0;
  /// Indicates that the source reader must resume before consuming more data.
  bool paused_ = false;
  /// Indicates that the current stream has acquired its archive reading window.
  bool admitted_ = false;
};

/// Returns zero for missing or null dimensions and rejects supplied values outside the positive
/// pixel limit.
std::uint32_t dimension(const JsonAtom& field, const CoconutImportLimits& limits) {
  if (!field || field.is_null())
    return 0;
  const auto value = field.unsigned_integer();
  if (value == 0 || value > limits.max_dimension)
    invalid("image dimension exceeds admission");
  return static_cast<std::uint32_t>(value);
}

/// Estimates checked parser and nested segment workspace bytes from input length and the segment
/// limit.
std::uint64_t json_workspace_bytes(std::size_t bytes, const CoconutImportLimits& limits) {
  const auto nested = common::math::checked_multiply(
      std::min<std::uint64_t>(limits.max_segments, bytes / 2) + 1,
      std::uint64_t{3 * (sizeof(JsonSegment) + 4 * sizeof(JsonAtom))},
      "COCONut JSON nested workspace overflow");
  return common::math::checked_add(
      nested,
      common::math::checked_add(std::uint64_t{65536},
                                common::math::checked_multiply(std::uint64_t{bytes}, 32U,
                                                               "COCONut JSON workspace overflow"),
                                "COCONut JSON workspace overflow"),
      "COCONut JSON workspace overflow");
}

/// Parses bounded row ranges with charged lane capacity, lending each typed row synchronously
/// before reporting ready batches.
void json_rows(const CoconutImportRequest& request, const PaddedMappedFile& input,
               std::span<const ByteRange> rows, std::vector<JsonParser>& parsers,
               CompileExecution::Workspace* workspace,
               const std::function<void(const JsonRow&, std::size_t)>& consume,
               const std::function<void(std::size_t, std::size_t)>& ready = {},
               bool parallel = false, const std::function<bool(std::size_t)>& parsed = {},
               AnnotationMaskStream* masks = nullptr) {
  // Source/lane parser capacity survives bounded callbacks under IdleScratch
  // custody. The typed row borrows it only during this synchronous callback.
  for (std::size_t first = 0; first < rows.size();) {
    const auto end = annotation_json_chunk_end(rows, first);
    const auto parse = [&](std::size_t job) {
      auto& storage =
          parsers[request.execution ? request.execution->execution().current_lane() : 0];
      /// Ensures lane capacity is accounted for when a row callback returns or throws.
      struct Account {
        /// Borrows the reusable lane parser for the duration of a batch.
        JsonParser& parser;
        /// Updates the parser's published high-water allocation on scope exit.
        ~Account() { parser.account(); }
      } accounting{storage};
      for (auto i = parallel ? first + job : first; i < (parallel ? first + job + 1 : end); ++i) {
        throw_if_benchmark_cancelled(request.cancellation);
        if (parsed && parsed(i))
          continue;
        const auto range = rows[i];
        auto document = storage.parser.iterate(simdjson::padded_string_view(
            input.data() + range.begin, range.end - range.begin, input.capacity_from(range.begin)));
        JsonConsumption admission{
          0, static_cast<std::size_t>(request.limits.max_segments) * 32U + 128U, true,
          request.limits.max_segments};
        auto& row = storage.row;
        row.reset();
        consume_json_value(document.get_value().value(), admission, 2, nullptr, &row);
        if (!row.object)
          invalid("panoptic row must be an object");
        consume(row, i);
        if (request.execution && !parallel && (i - first + 1) % 32 == 0)
          request.execution->execution().cooperate();
      }
    };
    // Previous nested high-water capacity is charged until real retirement.
    // Counting visits only the bounded lanes; each row stores its own O(1) total.
    std::uint64_t retained = 0, largest = 0;
    for (const auto& parser : parsers)
      retained = std::max(retained, parser.retained_bytes());
    for (auto i = first; i < end; ++i)
      largest = std::max(largest, std::uint64_t{rows[i].end - rows[i].begin});
    const auto demand = [&](std::size_t job) {
      const auto bytes = parallel ? rows[first + job].end - rows[first + job].begin : largest;
      const auto incoming = json_workspace_bytes(bytes, request.limits);
      return CompileResources{mmltk::common::math::checked_add(
                                  retained, incoming, "COCONut retained JSON workspace overflow"),
                              0};
    };
    const auto work = [&] {
      if (request.execution)
        request.execution->execution().for_each(
            CompileTaskKind::Metadata, parallel ? end - first : 1, demand, parse, *workspace);
      else if (parallel) {
        for (auto i = first; i < end; ++i)
          parse(i - first);
      } else
        parse(0);
    };
    if (masks && request.execution) {
      std::uint64_t largest_demand = 0;
      for (std::size_t i = 0; i < (parallel ? end - first : 1); ++i)
        largest_demand = std::max(largest_demand, demand(i).bytes);
      masks->metadata(largest_demand, work);
    } else
      work();
    if (ready)
      ready(first, end);
    first = end;
  }
}

/// Joins categories, image records and annotations by consistent keys and starts mask work as each
/// dependent batch becomes ready.
void json_records(const CoconutImportRequest& request, CoconutAnnotationRecords& retained,
                  AnnotationMaskStream* masks = nullptr) {
  throw_if_benchmark_cancelled(request.cancellation);
  const auto& categories = coconut_categories();
  NumericCategoryAdmission category_admission(categories);

  /// Holds image metadata until a unique annotation joins by ID, filename or physical stem.
  struct ImageRow {
    /// Preserves an optional source identifier for cross-checking annotation joins.
    std::optional<std::uint64_t> id;
    /// Owns the declared filename used for exact image lookup.
    std::string file_name;
    /// Owns the canonical Objects365 stem shared by metadata and mask members.
    std::string physical_stem;
    /// Records supplied image width in pixels or zero when unspecified.
    std::uint32_t width = 0;
    /// Records supplied image height in pixels or zero when unspecified.
    std::uint32_t height = 0;
  };

  std::vector<ImageRow> images;
  std::unordered_map<std::uint64_t, std::size_t> by_id;
  std::unordered_map<std::string, std::size_t> by_file, by_physical_stem;
  const auto physical_stem = [](const JsonRow& row) {
    std::string stem;
    for (const auto* field :
         {&row.get<&CoconutJsonRow::object365_file_name>(),
          &row.get<&CoconutJsonRow::object365_name>(), &row.get<&CoconutJsonRow::file_name>()}) {
      if (!*field || field->is_null())
        continue;
      const auto name = field->text();
      if (name.empty() ||
          (field == &row.get<&CoconutJsonRow::file_name>() &&
           !std::filesystem::path(name).filename().string().starts_with("objects365_")))
        continue;
      const auto parsed = parse_coconut_objects_member(name);
      if (!stem.empty() && stem != parsed.stem)
        invalid("contradictory declared Objects365 members");
      stem = parsed.stem;
    }
    return stem;
  };
  auto handles = request.execution
                     ? request.execution->execution().reserve(CompileResources::handles(1, true),
                                                              request.parent_allowance)
                     : CompileAllowance{};
  const PaddedMappedFile input(request.annotation_json);
  std::vector<JsonParser> parsers(request.execution ? request.execution->execution().workers() : 1);
  std::optional<CompileExecution::Workspace> parser_workspace;
  if (request.execution)
    parser_workspace.emplace(request.execution->execution(),
                             [&](std::size_t lane) noexcept { parsers[lane].retire(); });
  auto* workspace = parser_workspace ? &*parser_workspace : nullptr;
  constexpr std::array<std::string_view, 3> fields{"categories", "images", "annotations"};
  const auto category_row = [&](const JsonRow& row, std::size_t) {
    std::optional<std::uint32_t> id;
    std::optional<std::string> name;
    if (row.get<&CoconutJsonRow::id>())
      id = mmltk::common::math::checked_cast<std::uint32_t>(
          row.get<&CoconutJsonRow::id>().unsigned_integer(), "category ID overflow");
    if (row.get<&CoconutJsonRow::name>())
      name = std::string(row.get<&CoconutJsonRow::name>().text());
    category_admission.observe(id, name ? std::optional<std::string_view>(*name) : std::nullopt);
  };
  const auto image_row = [&](const JsonRow& row, std::size_t) {
    ImageRow image;
    if (row.get<&CoconutJsonRow::id>()) {
      image.id = row.get<&CoconutJsonRow::id>().unsigned_integer();
      if (!by_id.emplace(*image.id, images.size()).second)
        invalid("duplicate JSON image ID");
    }
    if (row.get<&CoconutJsonRow::file_name>()) {
      image.file_name = std::string(row.get<&CoconutJsonRow::file_name>().text());
      if (!by_file.emplace(image.file_name, images.size()).second)
        invalid("duplicate JSON image filename");
    }
    image.physical_stem = physical_stem(row);
    if (!image.physical_stem.empty() &&
        !by_physical_stem.emplace(image.physical_stem, images.size()).second)
      invalid("duplicate JSON physical image: " + image.physical_stem);
    image.width = dimension(row.get<&CoconutJsonRow::width>(), request.limits);
    image.height = dimension(row.get<&CoconutJsonRow::height>(), request.limits);
    images.push_back(std::move(image));
  };
  std::size_t discovered_rows = 0;
  std::vector<bool> joined_images;
  std::uint64_t segment_ordinal = 0;
  std::size_t ready_records = 0;
  const auto annotations = [&](std::span<const ByteRange> ranges) {
    const auto base = discovered_rows;
    discovered_rows += ranges.size();
    if (retained.size() < discovered_rows)
      retained.resize(discovered_rows);
    const auto annotation_row = [&](const JsonRow& annotation, std::size_t position) {
      throw_if_benchmark_cancelled(request.cancellation);
      CoconutRecord record;
      record.source_ordinal = base + position;
      std::optional<std::size_t> image_index;
      const auto join = [&](const auto& lookup, const auto& key) {
        const auto found = lookup.find(key);
        if (found == lookup.end())
          return;
        if (image_index && *image_index != found->second)
          invalid("contradictory JSON image joins: " + record.file_name);
        image_index = found->second;
      };
      if (annotation.get<&CoconutJsonRow::image_id>()) {
        record.image_id = annotation.get<&CoconutJsonRow::image_id>().unsigned_integer();
        join(by_id, record.image_id);
      }
      if (annotation.get<&CoconutJsonRow::file_name>()) {
        record.file_name = std::string(annotation.get<&CoconutJsonRow::file_name>().text());
        join(by_file, record.file_name);
      }
      record.physical_stem = physical_stem(annotation);
      if (!record.physical_stem.empty())
        join(by_physical_stem, record.physical_stem);
      if (!image_index && request.edition == CoconutEdition::ObjectsValidation)
        invalid("validation annotation has no image-record join: " + record.file_name);
      if (image_index) {
        const auto& image = images[*image_index];
        if (image.id && annotation.get<&CoconutJsonRow::image_id>() && *image.id != record.image_id)
          invalid("annotation/image ID disagreement");
        if (!image.physical_stem.empty()) {
          if (!record.physical_stem.empty() && record.physical_stem != image.physical_stem)
            invalid("contradictory declared Objects365 members");
          record.physical_stem = image.physical_stem;
        }
        record.width = image.width;
        record.height = image.height;
      }
      if (record.physical_stem.empty())
        invalid("unresolved offered JSON annotation: " + record.file_name);
      if (!annotation.get<&CoconutJsonRow::image_id>()) {
        const auto declared_id = image_index ? images[*image_index].id : std::nullopt;
        record.image_id =
            declared_id ? *declared_id : parse_coconut_objects_member(record.physical_stem).id;
      }
      segments_from_json(annotation.get<&CoconutJsonRow::segments_info>(), record, request.limits);
      retained.admit_json(base + position, std::move(record), image_index);
    };
    const auto ready = [&](std::size_t first, std::size_t end) {
      if (request.preparation_progress)
        request.preparation_progress(CoconutPreparationStage::Annotations, base + end);
      for (auto i = first; i < end; ++i) {
        retained.stage_segments(
            base + i, request.execution ? &request.execution->execution() : nullptr,
            request.execution ? &request.execution->files() : nullptr, request.parent_allowance);
        const auto& row = retained.row(base + i);
        const auto& record = row.record();
        if (row.image_join()) {
          if (joined_images[*row.image_join()])
            invalid("multiple annotations join one image row: " + record.file_name);
          joined_images[*row.image_join()] = true;
        }
        retained.json_prefix(base + i, segment_ordinal);
        segment_ordinal = mmltk::common::math::checked_add(
            segment_ordinal, std::uint64_t{record.segments.size()}, "segment ordinal overflow");
      }
      // A ready chunk can start its physical images before later annotation rows
      // parse. Resolution may wait on sources, so it runs after CPU custody ends.
      while (ready_records < base + end) {
        if (masks)
          masks->consume(ready_records++);
        else
          (void)request.physical_membership->identify(request.edition,
                                                      retained.record(ready_records++));
      }
    };
    json_rows(
        request, input, ranges, parsers, workspace, annotation_row, ready, true,
        [&](std::size_t i) { return retained.row(base + i).complete(); }, masks);
  };
  bool categories_complete = false, images_complete = false;
  std::vector<ByteRange> pending_annotations;
  discover_json_arrays(
      input, fields, true,
      [&](std::size_t field, std::span<const ByteRange> rows, bool complete) {
        if (field == 0) {
          json_rows(request, input, rows, parsers, workspace, category_row, {}, false, {}, masks);
          if (complete) {
            category_admission.complete();
            categories_complete = true;
          }
        } else if (field == 1) {
          json_rows(request, input, rows, parsers, workspace, image_row, {}, false, {}, masks);
          if (request.preparation_progress)
            request.preparation_progress(CoconutPreparationStage::Images, images.size());
          if (complete) {
            joined_images.assign(images.size(), false);
            images_complete = true;
          }
        } else if (categories_complete && images_complete)
          annotations(rows);
        else
          pending_annotations.insert(pending_annotations.end(), rows.begin(), rows.end());
        if (categories_complete && images_complete && !pending_annotations.empty()) {
          annotations(pending_annotations);
          std::vector<ByteRange>().swap(pending_annotations);
        }
      },
      request.cancellation, (request.execution ? &request.execution->execution() : nullptr),
      [&](const std::function<void()>& work) {
        if (masks)
          masks->metadata(65536, work);
        else
          work();
      });
  for (std::size_t begin = 0; begin < images.size(); begin += 256) {
    const auto check_joins = [&](std::size_t) {
      for (auto i = begin; i < std::min(images.size(), begin + 256); ++i) {
        throw_if_benchmark_cancelled(request.cancellation);
        if (!joined_images[i])
          invalid("offered JSON image has no annotation/mask join: " + images[i].file_name);
      }
    };
    if (request.execution)
      request.execution->execution().run(CompileTaskKind::Metadata, {}, check_joins);
    else
      check_joins(0);
  }
  if (discovered_rows != retained.size())
    invalid("retained JSON row count mismatch");
  retained.document_complete = true;
}

/// Projects XL segment arrays from archive members, matching masks by stem before canonical source
/// ordering is assigned.
void xlarge_records(const CoconutImportRequest& request, CoconutAnnotationRecords& retained,
                    Importer* importer = nullptr) try {
  constexpr std::uint64_t workspace = 0;
  auto owned = retained.archive;
  if (owned)
    owned->resume(workspace, request.parent_allowance);
  else
    owned = std::make_shared<Archive>(
        request.mask_archive, (request.execution ? &request.execution->execution() : nullptr),
        workspace, request.parent_allowance, 1, true, CompileAllowance{}, 1024, 0, 32768,
        request.trace);
  auto& archive = *owned;
  retained.archive = owned;
  std::unique_ptr<AnnotationMaskStream> masks;
  if (importer)
    masks = std::make_unique<AnnotationMaskStream>(request, retained, *importer);
  std::unordered_map<std::string, std::size_t> records;
  records.reserve(retained.size());
  std::unordered_set<std::string> encountered;
  for (std::size_t i = 0; i < retained.size(); ++i)
    records.emplace(retained.record(i).physical_stem, i);

  /// Retains decoder and nested segment buffers for one XL parser lane.
  struct Parser {
    /// Owns the on-demand parser used for a single staged XL information member.
    simdjson::ondemand::parser parser;
    /// Reuses segment slots across successive XL member arrays.
    JsonArray<JsonSegment> segments;
    /// Publishes parser and segment storage costs in bytes between admissions.
    std::atomic<std::uint64_t> retained{0};
  };

  std::vector<Parser> parsers(request.execution ? request.execution->execution().workers() : 1);
  std::optional<CompileExecution::Workspace> parser_workspace;
  if (request.execution)
    parser_workspace.emplace(request.execution->execution(), [&](std::size_t lane) noexcept {
      parsers[lane].parser = simdjson::ondemand::parser{};
      parsers[lane].segments = {};
      parsers[lane].retained.store(0, std::memory_order_relaxed);
    });
  bool suspended = false;
  const auto resume = [&] {
    if (masks) {
      masks->resume();
      return;
    }
    if (!suspended)
      return;
    while (!archive.try_resume(workspace, request.parent_allowance)) {
      const auto generation = request.execution->execution().admission_generation();
      if (archive.try_resume(workspace, request.parent_allowance))
        break;
      // A parked controller must request reclamation of idle parser custody;
      // waiting for a generation alone cannot make that retained capacity free.
      auto pressure = request.execution->execution().defer_resources(
          archive.resume_requirement(workspace), request.parent_allowance);
      request.execution->execution().wait_for_admission_change(generation);
    }
    suspended = false;
  };
  constexpr std::string_view prefix = "coconuts_xlarge/panseg_info/";
  while ((resume(), archive.next(request.cancellation))) {
    if (request.preparation_progress &&
        (archive.position() == 0 || (archive.position() + 1) % 64 == 0))
      request.preparation_progress(CoconutPreparationStage::Archive, archive.position() + 1);
    if (masks && archive.regular() && archive.member().starts_with("coconuts_xlarge/panseg/") &&
        archive.member().ends_with(".png")) {
      const auto stem = std::filesystem::path(archive.member()).stem().string();
      if (const auto found = records.find(stem); found != records.end())
        (void)masks->consume_known(found->second);
      continue;
    }
    if (!archive.regular() || !archive.member().starts_with(prefix) ||
        !archive.member().ends_with(".json"))
      continue;
    const auto name = parse_coconut_objects_member(archive.member());
    if (name.source != CoconutImageNamespace::Objects365V2 ||
        archive.member() != std::string(prefix) + name.stem + ".json")
      invalid("unsupported XL info member: " + archive.member());
    if (!encountered.insert(name.stem).second)
      invalid("duplicate XL info member: " + archive.member());
    if (const auto found = records.find(name.stem); found != records.end()) {
      if (masks)
        (void)masks->consume_known(found->second);
      else
        (void)request.physical_membership->identify(request.edition,
                                                    retained.record(found->second));
      continue;
    }
    CoconutRecord record;
    record.image_id = name.id;
    record.physical_stem = name.stem;
    archive.require_regular(16U * 1024U * 1024U);
    const auto bytes =
        common::math::checked_cast<std::size_t>(archive.size(), "COCONut XL source range overflow");
    const auto member = archive.member();
    // The parser can exceed an ordinary task context. Its immutable source range
    // survives suspension of the forward archive and retains the opened inode.
    CoconutStaging::Request range(
        common::math::checked_add(bytes, std::size_t{simdjson::SIMDJSON_PADDING},
                                  "COCONut XL source padding overflow"),
        alignof(char));
    retained.staging->prepare(range, request.execution ? &request.execution->execution() : nullptr,
                              request.execution ? &request.execution->files() : nullptr,
                              request.parent_allowance);
    const auto output = range.target();
    archive.read_into({reinterpret_cast<std::uint8_t*>(output.data()), bytes},
                      request.cancellation);
    std::memset(output.data() + bytes, 0, simdjson::SIMDJSON_PADDING);
    const auto input = range.bytes();
    std::uint64_t prior = 0;
    for (const auto& state : parsers)
      prior = std::max(prior, state.retained.load(std::memory_order_relaxed));
    const auto demand = common::math::checked_add(json_workspace_bytes(bytes, request.limits),
                                                  prior, "COCONut XL parser workspace overflow");
    const auto parse = [&](std::size_t) {
      auto& state = parsers[request.execution ? request.execution->execution().current_lane() : 0];
      /// Reconciles XL lane capacity on exit from each member parse.
      struct Account {
        /// Borrows the lane state whose retained cost may change.
        Parser& state;
        /// Reports parser capacity and nested segment allocations even when the member is rejected.
        ~Account() {
          state.retained.store(state.parser.capacity() * 32ULL + state.segments.retained_bytes(),
                               std::memory_order_relaxed);
        }
      } accounting{state};
      auto& parser = state.parser;
      auto& segments = state.segments;
      auto document = parser.iterate(simdjson::padded_string_view(
          reinterpret_cast<const char*>(input.values.data()), bytes, input.values.size()));
      if (document.type().value() != simdjson::ondemand::json_type::array)
        invalid("XL info member requires a segments array: " + member);
      JsonConsumption admission{0, 0, false, request.limits.max_segments};
      segments.reset();
      consume_json_value(document.get_value().value(), admission, 0, nullptr, nullptr, nullptr,
                         &segments);
      segments_from_json(segments, record, request.limits);
    };
    if (request.execution) {
      if (demand > request.execution->execution().workspace_capacity()) {
        if (masks)
          masks->suspend();
        else {
          archive.suspend(request.parent_allowance);
          suspended = true;
        }
        if (importer)
          importer->drain_normalization();
      }
      request.execution->execution().for_each(
          CompileTaskKind::Metadata, 1, [&](std::size_t) { return CompileResources{demand, 0}; },
          parse, *parser_workspace);
    } else
      parse(0);
    const auto position = retained.size();
    record.source_ordinal = position;
    const auto [inserted, unique] = records.emplace(name.stem, position);
    if (!unique)
      invalid("duplicate XL info member: " + archive.member());
    retained.resize(position + 1);
    retained.admit_json(position, std::move(record));
    retained.stage_segments(position, request.execution ? &request.execution->execution() : nullptr,
                            request.execution ? &request.execution->files() : nullptr,
                            request.parent_allowance);
    if (request.preparation_progress && (position == 0 || (position + 1) % 64 == 0))
      request.preparation_progress(CoconutPreparationStage::Annotations, position + 1);
    // Resolve real image work as each JSON record arrives. XL source ordering is
    // assigned below; its full physical stem is already a stable logical key.
    if (masks)
      (void)masks->consume_known(inserted->second);
    else
      (void)request.physical_membership->identify(request.edition,
                                                  retained.record(inserted->second));
  }
  if (encountered.size() != records.size())
    invalid("retained XL row count mismatch");
  throw_if_benchmark_cancelled(request.cancellation);
  if (masks) {
    for (std::size_t i = 0; i < retained.size(); ++i)
      (void)masks->consume_known(i);
    masks->finish();
    importer->drain_normalization();
    importer->canonical_ordinals(retained.seal_xlarge_order());
  } else
    (void)retained.seal_xlarge_order();
} catch (const simdjson::simdjson_error& error) {
  reject_json_document(error);
}
}  // namespace

void CoconutAnnotationRecords::admit_metadata(std::size_t position, CoconutRecord record) {
  auto& row = rows_.at(position);
  if (row.metadata_ready())
    return;
  row.record_ = std::move(record);
  row.state_ = Row::State::Metadata;
}

void CoconutAnnotationRecords::admit_segments(std::size_t position,
                                              std::vector<CoconutSegment> segments,
                                              std::uint64_t local_ordinal) {
  auto& row = rows_.at(position);
  if (row.complete())
    return;
  if (!row.metadata_ready())
    throw std::logic_error("COCONut: segments have no admitted image row");
  row.record_.segments = CoconutSegments(std::move(segments));
  row.record_.first_segment_ordinal = local_ordinal;
  row.segment_ordinal_ = local_ordinal;
  row.state_ = Row::State::Complete;
}

void CoconutAnnotationRecords::stage_segments(std::size_t position,
                                              detail::CompileExecution* execution,
                                              detail::FileWorkQueue* files,
                                              const CompileAllowance& parent) {
  if (!staging)
    staging = std::make_shared<CoconutStaging>(staging_directory, storage);
  rows_.at(position).record_.segments.stage(*staging, execution, files, parent);
}

void CoconutAnnotationRecords::adopt(std::vector<CoconutRecord> records) {
  std::deque<Row> rows(records.size());
  for (std::size_t i = 0; i < records.size(); ++i) {
    rows[i].segment_ordinal_ = records[i].first_segment_ordinal;
    rows[i].record_ = std::move(records[i]);
    rows[i].state_ = Row::State::Complete;
  }
  rows_ = std::move(rows);
  prefixes_sealed_ = false;
  document_complete = true;
}

void CoconutAnnotationRecords::admit_json(std::size_t position, CoconutRecord record,
                                          std::optional<std::size_t> image_join) {
  auto& row = rows_.at(position);
  if (row.complete())
    return;
  row.record_ = std::move(record);
  row.image_join_ = image_join;
  row.segment_ordinal_ = row.record_.first_segment_ordinal;
  row.state_ = Row::State::Complete;
}

void CoconutAnnotationRecords::json_prefix(std::size_t position, std::uint64_t ordinal) {
  auto& row = rows_.at(position);
  if (row.native_ && row.record_.first_segment_ordinal != ordinal)
    throw std::logic_error("COCONut: cannot change a published JSON ordinal");
  row.record_.first_segment_ordinal = row.segment_ordinal_ = ordinal;
}

std::vector<std::size_t> CoconutAnnotationRecords::seal_xlarge_order() {
  // Validate before moving any owned rows. Sorting and ordinal assignment then
  // form one nonallocating commit; cancellation cannot leave a partial move.
  std::uint64_t ordinal = 0;
  std::vector<std::size_t> order(rows_.size(), SIZE_MAX);
  for (const auto& row : rows_) {
    if (!row.complete() || row.record_.source_ordinal >= order.size() ||
        order[row.record_.source_ordinal] != SIZE_MAX)
      invalid("cannot order incomplete or duplicate annotation rows");
    order[row.record_.source_ordinal] = 0;
    ordinal = mmltk::common::math::checked_add(ordinal, std::uint64_t{row.record_.segments.size()},
                                               "segment ordinal overflow");
  }
  std::ranges::sort(rows_, {},
                    [](const Row& row) -> const std::string& { return row.record_.physical_stem; });
  ordinal = 0;
  for (std::size_t i = 0; i < rows_.size(); ++i) {
    auto& row = rows_[i];
    order[row.record_.source_ordinal] = i;
    row.record_.source_ordinal = i;
    row.record_.first_segment_ordinal = row.segment_ordinal_ = ordinal;
    ordinal += row.record_.segments.size();
  }
  document_complete = true;
  return order;
}

void CoconutAnnotationRecords::native(std::size_t position,
                                      std::shared_ptr<const CoconutNativeImage> product) {
  const std::lock_guard lock(rows_mutex_);
  auto& row = rows_.at(position);
  if (product && !row.complete())
    throw std::logic_error("COCONut: native image has no complete annotation row");
  row.native_ = std::move(product);
}

void CoconutAnnotationRecords::retire_native() noexcept {
  for (auto& row : rows_)
    row.native_.reset();
}

void CoconutAnnotationRecords::discard() noexcept {
  archive.reset();
  parquet.reset();
  groups.clear();
  inventories.clear();
  staging.reset();
  std::deque<Row>().swap(rows_);
  identity.clear();
  document_complete = false;
  prefixes_sealed_ = false;
}

std::shared_ptr<BenchmarkArchive> discover_coconut_masks(const CoconutImportRequest& request,
                                                         std::stop_token stop) {
  auto archive = std::make_shared<Archive>(
      request.mask_archive, (request.execution ? &request.execution->execution() : nullptr), 0,
      request.parent_allowance, 1, true, CompileAllowance{}, 1024, 0, 32768, request.trace);
  // Keep only the archive owner's compact locators. The eventual annotation
  // consumer borrows this same generation and its forward compressed context.
  try {
    while (!stop.stop_requested() && archive->next(request.cancellation)) {
      if (request.preparation_progress &&
          (archive->position() == 0 || (archive->position() + 1) % 64 == 0))
        request.preparation_progress(CoconutPreparationStage::Archive, archive->position() + 1);
    }
    archive->pause();
    return archive;
  } catch (...) {
    archive->pause();
    throw;
  }
}

std::vector<CoconutComponent> import_coconut_annotations(const CoconutImportRequest& supplied) {
  auto producer =
      supplied.execution
          ? supplied.execution->execution().open_class(detail::CompileWorkClass::Annotations)
          : CompileExecution::Producer{};
  auto retained =
      supplied.records ? supplied.records : std::make_shared<CoconutAnnotationRecords>();
  auto request = supplied;
  request.records = retained;
  retained->staging_directory = request.inventory_directory;
  retained->storage = request.execution ? &request.execution->storage() : nullptr;
  if (retained->identity != request.input_identity)
    retained->discard();
  if (!retained->staging)
    retained->staging =
        std::make_shared<CoconutStaging>(retained->staging_directory, retained->storage);
  retained->identity = request.input_identity;
  (void)coconut_release_component(request.edition);
  Importer importer(request);
  if (request.finish_retained) {
    if (!request.accept_partial)
      throw std::logic_error("retained annotation settlement requires partial admission");
    return importer.finish(true);
  }
  const auto settle_partial = [&](const std::exception& error) {
    if (request.rejected_input)
      request.rejected_input(error.what());
    if (retained->archive)
      retained->archive->pause();
    return importer.finish(true);
  };
  try {
    if (coconut_coco_training(request.edition) ||
        request.edition == CoconutEdition::RelabeledValidation) {
      if (request.parquet_shards.empty())
        invalid("missing Parquet shards");
      read_coconut_parquet(
          request.parquet_shards, request.limits, request.cancellation,
          [&](std::size_t group, const CoconutRecord& record, const CoconutAnnotationInput& input) {
            importer.consume_group(group, record, input);
          },
          request.metadata_only, request.execution ? &request.execution->execution() : nullptr,
          request.execution ? &request.execution->files() : nullptr,
          [&] { importer.settle_normalizations(); }, request.parent_allowance, retained.get(),
          [&](const CoconutRecord& record) { return importer.reusable_native(record); },
          [&](const CoconutRecord& record, std::span<const std::uint8_t> png) {
            return importer.stage_parquet_input(record, png);
          },
          request.trace);
      importer.collect_groups();
    } else {
      if (request.metadata_only) {
        if (!retained->document_complete) {
          if (request.edition == CoconutEdition::XLarge)
            xlarge_records(request, *retained);
          else
            json_records(request, *retained);
        }
        for (std::size_t i = 0; i < retained->size(); ++i)
          importer.consume(retained->record(i), {},
                           retained->archive ? retained->archive->allowance() : CompileAllowance{},
                           nullptr, i);
        if (retained->archive)
          retained->archive->pause();
      } else if (request.mask_archive.empty() && request.accept_partial) {
        if (!retained->document_complete)
          json_records(request, *retained);
        for (std::size_t i = 0; i < retained->size(); ++i)
          importer.consume_group(0, retained->record(i), {}, i);
      } else if (request.edition == CoconutEdition::XLarge && !retained->document_complete) {
        xlarge_records(request, *retained, &importer);
      } else {
        AnnotationMaskStream masks(request, *retained, importer);
        if (!retained->document_complete)
          json_records(request, *retained, &masks);
        else
          for (std::size_t i = 0; i < retained->size(); ++i)
            masks.consume(i);
        masks.finish();
      }
    }
    if (retained->archive)
      retained->archive->pause();
    return importer.finish();
  } catch (const AnnotationDocumentRejected& error) {
    if (!request.accept_partial)
      throw CoconutInputError(error.what());
    return settle_partial(error);
  } catch (const CoconutInputError& error) {
    if (!request.accept_partial)
      throw;
    return settle_partial(error);
  } catch (const BenchmarkArchiveError& error) {
    if (!request.accept_partial)
      throw CoconutInputError(error.what());
    return settle_partial(error);
  } catch (...) {
    if (retained->archive)
      retained->archive->pause();
    importer.stop_recovery();
    throw;
  }
}
}  // namespace mmltk::backend::data::benchmark_internal
