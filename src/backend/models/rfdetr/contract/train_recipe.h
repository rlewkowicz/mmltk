#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include "mmltk/frameworks/reflection/member_path.h"
#include "mmltk/frameworks/reflection/member_relation.h"

namespace mmltk::backend::models::rfdetr {
/// Selects the optimizer and its corresponding default recipe.
enum class TrainOptimizerKind : std::uint8_t {
  /// Use adaptive moments with decoupled weight decay.
  AdamW,
  /// Choose Muon updates for eligible parameter groups.
  Muon,
  /// Use stochastic gradient descent with configurable momentum.
  SGD,
};
/// Controls learning rate progression after warmup.
enum class TrainLrSchedulerKind : std::uint8_t {
  /// Reduce the learning rate tenfold at the configured drop epoch.
  Step,
  /// Decay toward the configured minimum using a cosine curve.
  Cosine,
  /// Apply the Ultralytics linear schedule, available only with SGD.
  UltralyticsLinear,
};

/// Return the optimizer’s CLI spelling or an empty view if unknown.
[[nodiscard]] constexpr std::string_view cli_enum_spelling(
    const TrainOptimizerKind optimizer) noexcept {
  switch (optimizer) {
    case TrainOptimizerKind::AdamW:
      return "adamw";
    case TrainOptimizerKind::Muon:
      return "muon";
    case TrainOptimizerKind::SGD:
      return "sgd";
  }
  return {};
}

/// Return the scheduler’s command token or empty text for an invalid choice.
[[nodiscard]] constexpr std::string_view cli_enum_spelling(
    const TrainLrSchedulerKind scheduler) noexcept {
  switch (scheduler) {
    case TrainLrSchedulerKind::Step:
      return "step";
    case TrainLrSchedulerKind::Cosine:
      return "cosine";
    case TrainLrSchedulerKind::UltralyticsLinear:
      return "ultralytics-linear";
  }
  return {};
}
struct TrainRecipeCatalog;

/// Defines optimizer settings in the persisted order of override bits.
struct TrainRecipeValues {
  /// Compare optimizer, schedule and all numeric recipe values.
  constexpr bool operator==(const TrainRecipeValues&) const = default;
  /// Optimizer whose catalog entry supplies unmodified values.
  MMLTK_CATALOG(TrainRecipeCatalog) TrainOptimizerKind optimizer = TrainOptimizerKind::AdamW;
  /// Nonnegative base learning rate for model parameters.
  MMLTK_NONNEGATIVE_DOUBLE MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::LearningRate) double lr = 1.0e-4;
  /// Nonnegative learning rate for the vision encoder.
  MMLTK_NONNEGATIVE_DOUBLE MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::LearningRate) double lr_encoder = 1.5e-4;
  /// Unit-interval multiplier for component-specific learning rates.
  MMLTK_UNIT_DOUBLE MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::Decay) double lr_component_decay = 0.7;
  /// Per-layer rate decay within the encoder, from zero to one.
  MMLTK_UNIT_DOUBLE MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::Decay) double encoder_layer_decay = 0.8;
  /// Momentum fraction, required to be positive for Nesterov updates.
  MMLTK_UNIT_DOUBLE MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::Decay) double momentum = 0.95;
  /// Nonnegative coefficient for penalizing parameter magnitude.
  MMLTK_NONNEGATIVE_DOUBLE MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::Decay) double weight_decay = 1.0e-4;
  /// Warmup duration in epochs, allowing fractional values and zero.
  MMLTK_NONNEGATIVE_DOUBLE double warmup_epochs = 0.0;
  /// Starting momentum fraction for the warmup interval.
  MMLTK_UNIT_DOUBLE MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::Decay) double warmup_momentum = 0.0;
  /// Minimum learning rate as a fraction of the base rate.
  MMLTK_UNIT_DOUBLE MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::Decay) double lr_min_factor = 0.0;
  /// Nonnegative epoch boundary for the step scheduler.
  MMLTK_MINIMUM(int, 0) int lr_drop = 100;
  /// Learning rate curve compatible with the chosen optimizer.
  TrainLrSchedulerKind lr_scheduler = TrainLrSchedulerKind::Step;
  /// Use Nesterov acceleration with positive-momentum SGD.
  bool nesterov = false;
  /// Nonnegative initial learning rate for biases during warmup.
  MMLTK_NONNEGATIVE_DOUBLE double warmup_bias_lr = 0.0;
};
MMLTK_REFLECT_ENUM(TrainOptimizerKind)
MMLTK_REFLECT_ENUM(TrainLrSchedulerKind)
MMLTK_REFLECT_FIELDS(TrainRecipeValues)

/// Holds immutable starting values for a single optimizer.
struct TrainRecipeCatalogEntry final : TrainRecipeValues {
  /// Check equality of the complete optimizer default records.
  constexpr bool operator==(const TrainRecipeCatalogEntry&) const noexcept = default;
};
MMLTK_REFLECT_FIELDS(TrainRecipeCatalogEntry)

/// Parse an exact scheduler token or return no value when unknown.
[[nodiscard]] constexpr std::optional<TrainLrSchedulerKind> train_lr_scheduler_from_spelling(
    const std::string_view spelling) noexcept {
  for (const auto entry : mmltk::frameworks::reflection::enum_entries<TrainLrSchedulerKind>()) {
    if (cli_enum_spelling(entry.value) == spelling)
      return entry.value;
  }
  return std::nullopt;
}

/// Validate ranges and require compatible SGD scheduling and momentum options.
[[nodiscard]] constexpr bool train_recipe_values_valid(const TrainRecipeValues& value) noexcept {
  return !mmltk::frameworks::reflection::validate_reflected_fields(value) &&
         (value.lr_scheduler != TrainLrSchedulerKind::UltralyticsLinear ||
          value.optimizer == TrainOptimizerKind::SGD) &&
         (!value.nesterov || (value.optimizer == TrainOptimizerKind::SGD && value.momentum > 0));
}

/// One default training recipe for each supported optimizer.
inline constexpr std::array<TrainRecipeCatalogEntry, 3U> kTrainRecipeCatalog{{
  {TrainRecipeValues{}},
  {{.optimizer = TrainOptimizerKind::Muon,
    .lr = 2.0e-4,
    .lr_encoder = 3.0e-4,
    .lr_component_decay = 0.7,
    .encoder_layer_decay = 0.8,
    .momentum = 0.9,
    .weight_decay = 5.0e-4,
    .warmup_epochs = 3.0,
    .warmup_momentum = 0.8,
    .lr_min_factor = 0.01,
    .lr_drop = 100,
    .lr_scheduler = TrainLrSchedulerKind::Cosine}},
  {{.optimizer = TrainOptimizerKind::SGD,
    .lr = .01,
    .lr_encoder = .001,
    .lr_component_decay = .7,
    .encoder_layer_decay = .8,
    .momentum = .9,
    .weight_decay = .0001,
    .warmup_epochs = 3,
    .warmup_momentum = .8,
    .lr_min_factor = .01,
    .lr_drop = 100,
    .lr_scheduler = TrainLrSchedulerKind::UltralyticsLinear,
    .nesterov = false,
    .warmup_bias_lr = .1}},
}};

/// Check that a projection covers every optimizer exactly once.
template <class Rows, class Projection>
[[nodiscard]] consteval bool covers_optimizer_kinds(const Rows& rows, Projection project) {
  constexpr auto kinds = mmltk::frameworks::reflection::enum_entries<TrainOptimizerKind>();
  if (rows.size() != kinds.size())
    return false;
  for (const auto& entry : kinds) {
    if (cli_enum_spelling(entry.value).empty() ||
        std::ranges::count(rows, entry.value, project) != 1)
      return false;
  }
  return true;
}

/// Verify optimizer coverage and validate each default recipe at compile time.
[[nodiscard]] consteval bool train_recipe_catalog_is_valid() {
  return covers_optimizer_kinds(kTrainRecipeCatalog, &TrainRecipeCatalogEntry::optimizer) &&
         std::ranges::all_of(kTrainRecipeCatalog, train_recipe_values_valid);
}

static_assert(train_recipe_catalog_is_valid());

/// Borrow the selected static recipe or throw invalid_argument for an unknown optimizer.
[[nodiscard]] constexpr const TrainRecipeCatalogEntry& train_recipe(
    const TrainOptimizerKind optimizer) {
  for (const auto& recipe : kTrainRecipeCatalog) {
    if (recipe.optimizer == optimizer)
      return recipe;
  }
  throw std::invalid_argument("unknown RF-DETR optimizer kind");
}

/// Provides optimizer defaults to the reflected settings editor.
struct TrainRecipeCatalog final {
  /// Immutable catalog row containing the optimizer’s initial values.
  using row_type = TrainRecipeCatalogEntry;
  /// Stable catalog key for resolving training recipe selections.
  static constexpr std::string_view identity = "rfdetr.train-recipes";
  /// Static optimizer recipes exposed in declaration order.
  static constexpr std::span<const row_type> rows{kTrainRecipeCatalog};

  /// Identify a recipe using the optimizer’s command spelling.
  [[nodiscard]] static constexpr std::string_view row_key(const row_type& row) noexcept {
    return cli_enum_spelling(row.optimizer);
  }

  /// Check catalog integrity before publishing optimizer choices.
  [[nodiscard]] static consteval bool valid() noexcept { return train_recipe_catalog_is_valid(); }
};

/// Number of reflected recipe values tracked by override storage.
inline constexpr std::size_t kTrainRecipeFieldCount =
    mmltk::frameworks::reflection::field_declarations<TrainRecipeValues>().size() - 1U;
static_assert(kTrainRecipeFieldCount > 0U &&
                  kTrainRecipeFieldCount <= std::numeric_limits<std::uint16_t>::digits,
              "Train recipe override mask overflow");
/// Mask containing exactly the assignable override positions.
inline constexpr std::uint16_t kTrainRecipeOverrideBits =
    (std::uint16_t{1U} << kTrainRecipeFieldCount) - 1U;

/// Retains explicit field choices independently of the optimizer’s current values.
class[[= mmltk::frameworks::reflection::OpaqueRelationStorage{}]] TrainRecipeOverrideState final {
public:
  /// Start with every recipe value inherited.
  constexpr TrainRecipeOverrideState() noexcept = default;
  /// Compare which recipe fields are explicitly set.
  constexpr bool operator==(const TrainRecipeOverrideState&) const noexcept = default;

private:
  /// One persisted bit per recipe field in declaration order.
  MMLTK_MAXIMUM(std::uint16_t, kTrainRecipeOverrideBits) std::uint16_t mask = 0U;
  friend struct mmltk::frameworks::reflection::catalog_provider_relation<TrainRecipeCatalog>;
};

/// Combines current optimizer values with explicit override ownership.
struct TrainRecipeSettings final : TrainRecipeValues {
  /// Compare both effective recipe values and their override decisions.
  constexpr bool operator==(const TrainRecipeSettings&) const = default;
  /// Tracks edits that survive application of catalog defaults.
  TrainRecipeOverrideState overrides;
};
MMLTK_REFLECT_FIELDS(TrainRecipeOverrideState)
MMLTK_REFLECT_FIELDS(TrainRecipeSettings)
}  // namespace mmltk::backend::models::rfdetr

namespace mmltk::frameworks::reflection {
/// Relates optimizer defaults to editable training fields and their override bits.
template <>
struct catalog_provider_relation<mmltk::backend::models::rfdetr::TrainRecipeCatalog> {
  /// Canonical record defining the shared set of recipe fields.
  using value_type = mmltk::backend::models::rfdetr::TrainRecipeValues;
  /// Provider row from which inherited values are copied.
  using source_type = mmltk::backend::models::rfdetr::TrainRecipeCatalogEntry;
  /// Mutable recipe receiving defaults for fields without overrides.
  using destination_type = mmltk::backend::models::rfdetr::TrainRecipeSettings;
  /// Number of fields paired between catalog and settings records.
  inline static constexpr std::size_t member_count =
      mmltk::backend::models::rfdetr::kTrainRecipeFieldCount;

  /// Visit each matching source and destination path through a typed relation.
  template <class Visitor>
  static constexpr void VisitMembers(Visitor&& visitor) {
    visit_materialized_members<value_type>([&]<class Declaration>(const auto&) {
      if constexpr (accessor_member_identity<value_type, member_path<Declaration::pointer>>() !=
                    accessor_member_identity<value_type, member_path<&value_type::optimizer>>()) {
        constexpr auto path = member_path<Declaration::pointer>;
        /// Identity mapping from a catalog value to the corresponding settings field.
        using Entry = MemberRelationEntry<path, path>;
        visitor.template operator()<Entry>();
      }
    });
  }

  /// Require one selector, all canonical values and exactly one override store.
  [[nodiscard]] static consteval bool valid() {
    /// Reflected declarations that determine canonical recipe order.
    using Values = RemoveCvRef<decltype(field_declarations<value_type>())>;
    /// Declaration sequence checked against the immutable catalog row.
    using Source = RemoveCvRef<decltype(field_declarations<source_type>())>;
    /// Declaration sequence checked for values plus override storage.
    using Destination = RemoveCvRef<decltype(field_declarations<destination_type>())>;
    // Both public forms must contain exactly the canonical values, with only the
    // opaque override state added by the settings form.
    if constexpr (Values::base_types::count != 0U ||
                  !std::same_as<typename Source::base_types, MaterializedBaseList<value_type>> ||
                  !std::same_as<typename Destination::base_types,
                                MaterializedBaseList<value_type>> ||
                  Source::size() != 0U || Destination::size() != 1U)
      return false;
    std::size_t selectors = 0U;
    std::size_t values = 0U;
    visit_materialized_members<value_type>([&]<class Declaration>(const auto&) {
      if constexpr (accessor_member_identity<value_type, member_path<Declaration::pointer>>() ==
                    accessor_member_identity<value_type, member_path<&value_type::optimizer>>()) {
        ++selectors;
      } else {
        ++values;
      }
    });
    bool storage = false;
    visit_materialized_members<destination_type>([&]<class Declaration>(const auto&) {
      if constexpr (std::same_as<typename Declaration::member_type, override_state_type>)
        storage = Declaration::pointer == &destination_type::overrides;
    });
    return selectors == 1U && values == member_count && storage;
  }

  /// Catalog owning the source side of the recipe relation.
  using provider_type = mmltk::backend::models::rfdetr::TrainRecipeCatalog;
  /// Opaque storage used to retain per-field inheritance decisions.
  using override_state_type = mmltk::backend::models::rfdetr::TrainRecipeOverrideState;
  /// Catalog path identifying the optimizer that owns the defaults.
  inline static constexpr auto source_selector =
      member_path<&mmltk::backend::models::rfdetr::TrainRecipeCatalogEntry::optimizer>;
  /// Settings path selecting the active optimizer.
  inline static constexpr auto destination_selector =
      member_path<&mmltk::backend::models::rfdetr::TrainRecipeSettings::optimizer>;
  /// Settings path locating explicit recipe choices.
  inline static constexpr auto destination_override_state =
      member_path<&mmltk::backend::models::rfdetr::TrainRecipeSettings::overrides>;
  /// All and only the override positions recognized by this relation.
  inline static constexpr std::uint16_t valid_bits =
      mmltk::backend::models::rfdetr::kTrainRecipeOverrideBits;

  /// Test whether a specific destination should keep its current value.
  template <auto Destination>
  [[nodiscard]] static constexpr bool overridden(const override_state_type& state) noexcept {
    return (state.mask & bit<Destination>()) != 0U;
  }

  /// Preserve this destination on subsequent recipe changes.
  template <auto Destination>
  static constexpr void set_override(override_state_type& state) noexcept {
    state.mask = static_cast<std::uint16_t>(state.mask | bit<Destination>());
  }

  /// Allow future defaults to replace this destination.
  template <auto Destination>
  static constexpr void clear_override(override_state_type& state) noexcept {
    state.mask = static_cast<std::uint16_t>(state.mask & ~bit<Destination>());
  }

  /// Check complete field coverage and a unique override bit for each mapping.
  [[nodiscard]] static consteval bool audit() {
    if (!valid())
      return false;
    if constexpr (!std::same_as<accessor_value_t<source_type, source_selector>,
                                accessor_value_t<destination_type, destination_selector>>)
      return false;
    const auto source_selector_identity = accessor_member_identity<source_type, source_selector>();
    const auto destination_selector_identity =
        accessor_member_identity<destination_type, destination_selector>();
    constexpr auto storage_identity =
        accessor_member_identity<destination_type, destination_override_state>();
    std::array<ReflectedMemberIdentity, member_count> destinations{};
    std::size_t count = 0U;
    bool complete = true;
    std::uint16_t claimed = 0U;
    VisitMembers([&]<class Entry>() {
      constexpr auto source = accessor_member_identity<source_type, Entry::source>();
      constexpr auto destination = accessor_member_identity<destination_type, Entry::destination>();
      constexpr auto mask = bit<Entry::destination>();
      static_assert(std::same_as<decltype(Entry::source), decltype(Entry::destination)>);
      static_assert(Entry::transform::template accepts<
                    accessor_value_t<source_type, Entry::source>,
                    accessor_value_t<destination_type, Entry::destination>>());
      complete = complete && source.valid() && destination.valid() &&
                 source != source_selector_identity &&
                 destination != destination_selector_identity && destination != storage_identity &&
                 (claimed & mask) == 0U;
      for (const auto& prior : destinations)
        complete = complete && prior != destination;
      if (count < destinations.size())
        destinations[count] = destination;
      ++count;
      claimed = static_cast<std::uint16_t>(claimed | mask);
    });
    return complete && count == member_count && claimed == valid_bits;
  }

  /// Resolve a destination’s bit at compile time, rejecting unrelated paths.
  template <auto Destination>
  [[nodiscard]] static consteval std::uint16_t bit() {
    const auto identity = accessor_member_identity<destination_type, Destination>();
    std::size_t ordinal = 0U;
    std::size_t found = member_count;
    VisitMembers([&]<class Entry>() {
      if (accessor_member_identity<destination_type, Entry::destination>() == identity)
        found = ordinal;
      ++ordinal;
    });
    if (found == member_count)
      throw "destination accessor is not a Train recipe relation member";
    return static_cast<std::uint16_t>(std::uint16_t{1U} << found);
  }
};

static_assert(
    catalog_provider_relation<mmltk::backend::models::rfdetr::TrainRecipeCatalog>::audit());
}  // namespace mmltk::frameworks::reflection

namespace mmltk::backend::models::rfdetr {
/// Copy defaults only into fields unprotected by the supplied override state.
inline constexpr void apply_train_recipe(TrainRecipeSettings& target,
                                         const TrainRecipeCatalogEntry& recipe,
                                         const TrainRecipeOverrideState& overrides) {
  /// Use the catalog’s reflected paths and override checks during projection.
  using Relation = mmltk::frameworks::reflection::catalog_provider_relation<TrainRecipeCatalog>;
  Relation::VisitMembers([&]<class Entry>() {
    if (!Relation::template overridden<Entry::destination>(overrides)) {
      Entry::transform::apply(
          mmltk::frameworks::reflection::access<TrainRecipeSettings, Entry::destination>(target),
          mmltk::frameworks::reflection::access<const TrainRecipeCatalogEntry, Entry::source>(
              recipe));
    }
  });
}

/// Refresh inherited values from the current optimizer while preserving edits.
inline constexpr void resolve_train_recipe(TrainRecipeSettings& value) {
  apply_train_recipe(value, train_recipe(value.optimizer), value.overrides);
}

/// Discard all explicit choices and restore the selected optimizer’s defaults.
inline constexpr void reset_train_recipe(TrainRecipeSettings& value) {
  value.overrides = {};
  resolve_train_recipe(value);
}

/// Require compatible recipe values and valid override storage.
[[nodiscard]] inline bool train_recipe_valid(const TrainRecipeSettings& value) noexcept {
  return train_recipe_values_valid(value) &&
         !mmltk::frameworks::reflection::validate_reflected_fields(value.overrides);
}
}  // namespace mmltk::backend::models::rfdetr
