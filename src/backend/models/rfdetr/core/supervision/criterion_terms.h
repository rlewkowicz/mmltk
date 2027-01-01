#pragma once
#include "frameworks/reflection/reflection_metadata.h"
#include <torch/types.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace mmltk::backend::models::rfdetr {
/// Groups criterion terms by the model capability that supplies them or their reporting role.
enum class CriterionDomain : std::uint8_t {
  /// Covers classification and localization terms common to detection heads.
  Detection,
  /// Admits segmentation objectives only when mask supervision is available.
  Masks,
  /// Admits joint objectives only for models with an active pose schema.
  Keypoints,
  /// Identifies reported errors that do not contribute a trainable loss coefficient.
  Statistic
};

/// Projects a term’s external spelling, weight binding and task classification.
struct CriterionTermPolicy {
  /// Supplies the unsuffixed loss or metric name used at external boundaries.
  std::string_view external_name;
  /// Names the configuration field holding this term’s weight, empty for unweighted statistics.
  std::string_view coefficient;
  /// Determines whether the term participates in a task-specific or statistical projection.
  CriterionDomain domain = CriterionDomain::Detection;
};

/// Attaches compile-time naming and coefficient facts to one criterion enumerator.
struct CriterionTermDeclaration final {
  /// Points to the statically stored upstream spelling before layer qualification.
  const char* external_name;
  /// Points to the static configuration member name for weighted terms.
  const char* coefficient;
  /// Selects the task or reporting domain associated with this declaration.
  CriterionDomain domain;

  /// Materializes both names with static lifetime and defaults the term to object detection.
  consteval CriterionTermDeclaration(std::string_view name, std::string_view coefficient_name,
                                     CriterionDomain term_domain = CriterionDomain::Detection)
      : external_name(std::define_static_string(name)),
        coefficient(std::define_static_string(coefficient_name)),
        domain(term_domain) {}
};
/// Defines the ordered native loss and diagnostic vocabulary with upstream names and weight
/// bindings.
enum class CriterionTerm : std::uint8_t {
  /// Identifies the class prediction objective chosen for this detector.
  classification[[= CriterionTermDeclaration{"loss_ce", "cls_loss_coef"}]],
  /// Identifies absolute error on matched box coordinates.
  l1[[= CriterionTermDeclaration{"loss_bbox", "bbox_loss_coef"}]],
  /// Identifies generalized IoU loss on matched detections.
  giou[[= CriterionTermDeclaration{"loss_giou", "giou_loss_coef"}]],
  /// Identifies sampled binary cross-entropy for mask foreground.
  mask_ce[
      [= CriterionTermDeclaration{"loss_mask_ce", "mask_ce_loss_coef", CriterionDomain::Masks}]],
  /// Identifies Dice overlap loss on sampled mask points.
  mask_dice[[= CriterionTermDeclaration{"loss_mask_dice", "mask_dice_loss_coef",
                                        CriterionDomain::Masks}]],
  /// Identifies area-normalized error on annotated joint locations.
  keypoint_l1[[= CriterionTermDeclaration{"loss_keypoints_l1", "keypoint_l1_loss_coef",
                                          CriterionDomain::Keypoints}]],
  /// Identifies cross-entropy for predicting whether joints are annotated.
  keypoint_findable[[= CriterionTermDeclaration{
    "loss_keypoints_findable", "keypoint_findable_loss_coef", CriterionDomain::Keypoints}]],
  /// Identifies cross-entropy for predicting visible joints.
  keypoint_visible[[= CriterionTermDeclaration{
    "loss_keypoints_visible", "keypoint_visible_loss_coef", CriterionDomain::Keypoints}]],
  /// Identifies the Gaussian localization penalty on joint coordinates.
  keypoint_nll[[= CriterionTermDeclaration{"loss_keypoints_nll", "keypoint_nll_loss_coef",
                                           CriterionDomain::Keypoints}]],
  /// Reports the percentage of matched queries with an incorrect top class.
  class_error[[= CriterionTermDeclaration{"class_error", "", CriterionDomain::Statistic}]],
  /// Reports mean absolute error in the number of confident predictions per image.
  cardinality_error[
      [= CriterionTermDeclaration{"cardinality_error", "", CriterionDomain::Statistic}]],
};

/// Derives typed coefficient, component and metric projections from the canonical criterion
/// declarations.
struct CriterionSchema final {
  /// Retains criterion enumerators in the order used for coefficient reductions.
  inline static constexpr auto members =
      std::define_static_array(std::meta::enumerators_of(^^CriterionTerm));
  /// Determines fixed per-layer tensor capacity including diagnostic terms.
  inline static constexpr std::size_t size = members.size();

  /// Extracts the declared external name, weight field and domain for a reflected enumerator.
  template <std::meta::info Member>
  static consteval CriterionTermPolicy policy() {
    constexpr auto declaration =
        mmltk::frameworks::reflection::reflected_annotation<Member, CriterionTermDeclaration>();
    constexpr CriterionTermPolicy result{declaration.external_name, declaration.coefficient,
                                         declaration.domain};
    static_assert(!result.external_name.empty());
    static_assert(result.coefficient.empty() == (result.domain == CriterionDomain::Statistic));
    return result;
  }

  /// Resolves a destination member by exact name at compile time and rejects missing projections.
  template <class Owner>
  static consteval std::meta::info named_member(std::string_view name) {
    for (const auto member :
         std::meta::nonstatic_data_members_of(^^Owner, std::meta::access_context::current()))
      if (std::meta::identifier_of(member) == name)
        return member;
    throw "criterion term has no matching destination member";
  }

  /// Visits every term in schema order with its typed identity and projected policy.
  template <class Visitor>
  static void visit(Visitor&& visitor) {
    template for (constexpr auto member : members) {
      constexpr auto term = std::meta::extract<CriterionTerm>(member);
      visitor.template operator()<term>(policy<member>());
    }
  }

  /// Pairs each weighted term with its double configuration field and task domain.
  template <class Coefficients, class Visitor>
  static constexpr void visit_coefficients(Visitor&& visitor) {
    template for (constexpr auto member : members) {
      constexpr auto facts = policy<member>();
      if constexpr (facts.domain != CriterionDomain::Statistic) {
        constexpr auto coefficient = named_member<Coefficients>(facts.coefficient);
        static_assert(std::is_same_v<typename[:std::meta::type_of(coefficient):], double>);
        visitor.template operator()<std::meta::extract<CriterionTerm>(member), coefficient>(
            facts.domain);
      }
    }
  }

  /// Maps detection and mask terms to tensor components, translating coordinate L1 to the box
  /// field.
  template <class Components, class Visitor>
  static constexpr void visit_components(Visitor&& visitor) {
    template for (constexpr auto member : members) {
      constexpr auto domain = policy<member>().domain;
      if constexpr (domain == CriterionDomain::Detection || domain == CriterionDomain::Masks) {
        constexpr auto name = member == ^^CriterionTerm::l1 ? std::string_view("box")
                                                            : std::meta::identifier_of(member);
        constexpr auto field = named_member<Components>(name);
        static_assert(std::is_same_v<typename[:std::meta::type_of(field):], torch::Tensor>);
        visitor.template operator()<member, field, domain>();
      }
    }
  }

  /// Binds every term to the matching optional double metric field.
  template <class Metrics, class Visitor>
  static void visit_metrics(Visitor&& visitor) {
    template for (constexpr auto member : members) {
      constexpr auto metric = named_member<Metrics>(std::meta::identifier_of(member));
      static_assert(std::is_same_v<typename[:std::meta::type_of(metric):], std::optional<double>>);
      visitor.template operator()<std::meta::extract<CriterionTerm>(member), metric>();
    }
  }
};

static_assert([]<class Schema>() consteval {
  std::size_t index = 0;
  template for (constexpr auto member : Schema::members) {
    if (static_cast<std::size_t>(std::meta::extract<CriterionTerm>(member)) != index++)
      return false;
    constexpr auto facts = Schema::template policy<member>();
    template for (constexpr auto other : Schema::members) {
      if constexpr (member != other) {
        constexpr auto other_name = Schema::template policy<other>().external_name;
        if (facts.external_name == other_name)
          return false;
        if (!facts.coefficient.empty() &&
            facts.coefficient == Schema::template policy<other>().coefficient)
          return false;
        // A main spelling must not collide with another term's external layer
        // projection. This is declaration validation, never runtime dispatch.
        if (other_name.starts_with(facts.external_name)) {
          const auto suffix = other_name.substr(facts.external_name.size());
          if (suffix == "_enc")
            return false;
          if (suffix.size() > 1 && suffix.front() == '_') {
            bool numeric = true;
            for (const char value : suffix.substr(1))
              numeric = numeric && value >= '0' && value <= '9';
            if (numeric)
              return false;
          }
        }
      }
    }
  }
  return true;
}.template operator()<CriterionSchema>());

/// Distinguishes primary, indexed auxiliary and encoder outputs in criterion keys.
class CriterionLayer final {
public:
  /// Identifies which collection supplies a layer’s objective tensors.
  enum class Kind : std::uint8_t {
    /// Selects the primary output collection.
    Main,
    /// Selects one intermediate decoder result by ordinal.
    Auxiliary,
    /// Selects the optional encoder proposal result.
    Encoder
  };
  /// Creates a primary-layer identity without an auxiliary index.
  constexpr CriterionLayer() = default;

  /// Builds a layer identity for a zero-based auxiliary decoder index.
  [[nodiscard]] static constexpr CriterionLayer auxiliary(std::size_t index) {
    return {Kind::Auxiliary, index};
  }

  /// Returns the layer identity reserved for encoder supervision.
  [[nodiscard]] static constexpr CriterionLayer encoder() { return {Kind::Encoder, 0}; }

  /// Reports the layer collection addressed by this identity.
  [[nodiscard]] constexpr Kind kind() const noexcept { return kind_; }

  /// Returns the auxiliary ordinal or zero for the primary and encoder identities.
  [[nodiscard]] constexpr std::size_t index() const noexcept { return index_; }

  /// Requires both collection and ordinal to agree for layer equality.
  bool operator==(const CriterionLayer&) const = default;

private:
  /// Stores a layer kind and ordinal supplied by the named constructors.
  constexpr CriterionLayer(Kind kind, std::size_t index) : kind_(kind), index_(index) {}

  /// Defaults an unqualified criterion key to the primary output.
  Kind kind_ = Kind::Main;
  /// Disambiguates individual intermediate outputs within the auxiliary collection.
  std::size_t index_ = 0;
};

/// Addresses a single loss or diagnostic tensor by term and producing layer.
struct CriterionKey final {
  /// Specifies the objective or diagnostic being requested.
  CriterionTerm term;
  /// Identifies the producing layer, defaulting to the primary prediction.
  CriterionLayer layer{};
  /// Compares both the term and complete layer identity.
  bool operator==(const CriterionKey&) const = default;
};

/// Binds a specific layer contribution to its numerical objective multiplier.
struct CriterionWeight final {
  /// Identifies the exact term and layer to include when defined.
  CriterionKey key;
  /// Scales the selected contribution in the weighted loss sum.
  double coefficient = 0;
};

/// Stores one layer’s original autograd-connected tensors with undefined slots representing absent
/// terms.
class CriterionTensors final {
public:
  /// Returns a bounds-checked slot reference even when that term is undefined.
  template <class Self>
  auto& operator[](this Self&& self, CriterionTerm term) {
    return self.values_.at(static_cast<std::size_t>(term));
  }

  /// Visits only defined tensors in canonical term order while preserving caller qualifiers.
  template <class Self, class Visitor>
  void for_each(this Self&& self, Visitor&& visitor) {
    CriterionSchema::visit([&]<CriterionTerm Term>(CriterionTermPolicy) {
      auto& value = self[Term];
      if (value.defined())
        visitor(Term, value);
    });
  }

private:
  /// Keeps a fixed slot for every schema term without detaching gradient history.
  std::array<torch::Tensor, CriterionSchema::size> values_;
};

/// Organizes the loss and statistic tensors actually produced across model layers.
struct CriterionResult final {
  /// Contains primary detection objectives and main-layer statistics.
  CriterionTensors main;
  /// Holds intermediate losses indexed by auxiliary layer ordinal.
  std::vector<CriterionTensors> auxiliary;
  /// Contains proposal-level terms only when encoder supervision was evaluated.
  std::optional<CriterionTensors> encoder;

  /// Traverses defined terms of the main, auxiliary and encoder collections with complete typed
  /// keys.
  template <class Self, class Visitor>
  void for_each(this Self&& self, Visitor&& visitor) {
    const auto visit_layer = [&](auto& terms, CriterionLayer layer) {
      terms.for_each(
          [&](CriterionTerm term, auto& value) { visitor(CriterionKey{term, layer}, value); });
    };
    visit_layer(self.main, {});
    for (std::size_t i = 0; i < self.auxiliary.size(); ++i)
      visit_layer(self.auxiliary[i], CriterionLayer::auxiliary(i));
    if (self.encoder)
      visit_layer(*self.encoder, CriterionLayer::encoder());
  }

  /// Borrows a defined tensor or returns null for an absent layer or missing term.
  [[nodiscard]] const torch::Tensor* find(CriterionKey key) const {
    const CriterionTensors* terms = nullptr;
    switch (key.layer.kind()) {
      case CriterionLayer::Kind::Main:
        terms = &main;
        break;
      case CriterionLayer::Kind::Auxiliary:
        if (key.layer.index() < auxiliary.size())
          terms = &auxiliary[key.layer.index()];
        break;
      case CriterionLayer::Kind::Encoder:
        if (encoder)
          terms = &*encoder;
        break;
    }
    if (!terms)
      return nullptr;
    const auto& value = (*terms)[key.term];
    return value.defined() ? &value : nullptr;
  }

  /// Reports whether this layer and term have a defined tensor.
  [[nodiscard]] bool contains(CriterionKey key) const { return find(key) != nullptr; }

  /// Returns a borrowed tensor and throws out of range when the requested result is absent.
  [[nodiscard]] const torch::Tensor& at(CriterionKey key) const {
    if (const auto* value = find(key))
      return *value;
    throw std::out_of_range("absent RF-DETR criterion term");
  }

  /// Counts defined entries across all layers, including diagnostic statistics.
  [[nodiscard]] std::size_t size() const {
    std::size_t count = 0;
    for_each([&](CriterionKey, const torch::Tensor&) { ++count; });
    return count;
  }
};

/// Projects a typed key to the upstream name with an auxiliary ordinal or encoder suffix where
/// applicable.
[[nodiscard]] inline std::string criterion_external_name(CriterionKey key) {
  std::string name;
  CriterionSchema::visit([&]<CriterionTerm Term>(CriterionTermPolicy policy) {
    if (key.term == Term)
      name = policy.external_name;
  });
  if (name.empty())
    throw std::invalid_argument("unknown RF-DETR criterion term");
  switch (key.layer.kind()) {
    case CriterionLayer::Kind::Main:
      break;
    case CriterionLayer::Kind::Auxiliary:
      name += "_" + std::to_string(key.layer.index());
      break;
    case CriterionLayer::Kind::Encoder:
      name += "_enc";
      break;
  }
  return name;
}
}  // namespace mmltk::backend::models::rfdetr
