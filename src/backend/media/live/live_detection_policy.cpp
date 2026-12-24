#include "live_decision.h"
#include "live_analysis_product.h"
#include "src/common/types/generation.h"
#include <stdexcept>
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <ranges>
#include <type_traits>
namespace mmltk::backend::media::live {
namespace {
// Persisted keys include lengths and the complete reflected joint schema. Their
// identity is independent of neighboring foreground slots and process lifetime.
template <class T>
void hash_value(std::uint64_t& hash, const T& value) {
 if constexpr (std::integral<T> || std::floating_point<T>) {
  for (auto byte : std::bit_cast<std::array<unsigned char, sizeof(T)>>(value)) hash = (hash ^ byte) * 1099511628211ULL;
 } else if constexpr (std::ranges::range<T>) {
  hash_value(hash, static_cast<std::uint64_t>(value.size()));
  for (const auto& item : value) hash_value(hash, item);
 } else {
  frameworks::reflection::visit_materialized_members<T>([&]<class M>(const auto&) { hash_value(hash, value.*M::pointer); });
 }
}
bool overlaps(imaging::VisualRegion r, const std::array<float, 4>& b) { return b[0] < double(r.x) + r.width && b[1] < double(r.y) + r.height && b[2] > double(r.x) && b[3] > double(r.y); }
}  // namespace
LiveClassKey LiveCompiledPolicy::Key(const data::catalog::ClassCatalog& catalog, std::size_t index) {
 const auto& name = catalog.names()[index];
 std::uint64_t hash = 14695981039346656037ULL;
 hash_value(hash, name);
 hash_value(hash, catalog.keypoints(index));
 return {hash ? hash : 1, {name}};
}
LiveCompiledPolicy::LiveCompiledPolicy(std::uint64_t id, std::shared_ptr<const LivePolicyRead> policy, ml::runtime::AnalysisCatalog meaning, LiveSpatialBinding geometry)
    : revision(id), catalog(std::move(meaning)), binding(geometry), meaning_(std::move(policy)) {
 const auto compile = [&](LiveClassPolicy& row, const LiveClassKey* key) {
  row.threshold = meaning_->inherited_confidence;
  for (const auto& c : meaning_->policy.classes)
   if (key && *key == c.key) {
    row.threshold = c.threshold;
    row.maximum_detections = c.maximum_detections;
    row.mask_order = c.mask_order;
    masks_stacked_ |= row.mask_order != 0;
   }
  for (const auto& r : meaning_->policy.regions) {
   if (!r.enabled || !r.binding.matches(binding) || (r.target && (!key || *key != *r.target))) continue;
   (r.kind == LiveRuleKind::Allowed ? row.allowed : row.background).push_back({r.area, r.allow_cutoff});
   if (r.kind == LiveRuleKind::Allowed && r.allow_cutoff) row.cutoff.push_back({r.area.x - binding.sampled.x, r.area.y - binding.sampled.y, r.area.width, r.area.height});
  }
  for (std::size_t i = 0; i < meaning_->policy.layers.size(); ++i) {
   const auto& layer = meaning_->policy.layers[i];
   if (layer.enabled &&
       (layer.recipe.has_criteria() || (layer.mask_effect() != imaging::AssistMaskOperation::None &&
                                        (layer.recipe.morphology != imaging::AssistMorphology::None || layer.recipe.cleans_mask() || (layer.allow_cutoff && layer.domain && !layer.outside_domain)))) &&
       (!layer.binding || layer.binding->matches(binding)) && (!layer.target || (key && *key == *layer.target)))
    row.layers |= std::uint16_t{1} << i;
  }
 };
 static_assert(kLiveLayerCapacity <= std::numeric_limits<decltype(fallback_.layers)>::digits);
 compile(fallback_, nullptr);
 if (catalog.domain == data::catalog::ClassReferenceDomain::Foreground && catalog.catalog) {
  classes_.resize(catalog.catalog->size());
  for (std::size_t i = 0; i < classes_.size(); ++i) {
   const auto key = Key(*catalog.catalog, i);
   compile(classes_[i], &key);
  }
 }
 for (const auto& r : meaning_->policy.regions) {
  if (!r.enabled || r.kind != LiveRuleKind::Background || !r.binding.matches(binding)) continue;
  if (r.target) {
   if (!catalog.catalog || catalog.domain != data::catalog::ClassReferenceDomain::Foreground) continue;
   const auto found = catalog.catalog->resolve(r.target->name.value);
   if (!found || Key(*catalog.catalog, *found) != *r.target) continue;
  }
  const auto x = std::max(r.area.x, binding.sampled.x), y = std::max(r.area.y, binding.sampled.y);
  const auto right = std::min(r.area.x + r.area.width, binding.sampled.x + binding.sampled.width);
  const auto bottom = std::min(r.area.y + r.area.height, binding.sampled.y + binding.sampled.height);
  if (x < right && y < bottom) clip_.push_back({x - binding.sampled.x, y - binding.sampled.y, right - x, bottom - y});
 }
}
bool LiveCompiledPolicy::Matches(const std::shared_ptr<const LivePolicyRead>& requested, const ml::runtime::AnalysisCatalog& next, const LiveSpatialBinding& geometry) const {
 if (binding != geometry || next.domain != catalog.domain || next.output_slots != catalog.output_slots) return false;
 if (requested != meaning_ && (requested->inherited_confidence != meaning_->inherited_confidence || requested->policy != meaning_->policy)) return false;
 if (next.catalog != catalog.catalog && (!next.catalog || !catalog.catalog || !next.catalog->ordered_equal(*catalog.catalog))) return false;
 if (next.artifact == catalog.artifact) return true;
 if (!next.artifact || !catalog.artifact) return false;
 const auto& a = *next.artifact;
 const auto& b = *catalog.artifact;
 if (a.path != b.path || a.companion != b.companion || a.descriptor != b.descriptor) return false;
 return a.file == b.file || (a.file && b.file && a.file->snapshot == b.file->snapshot && a.file->sha256 == b.file->sha256 && a.file->md5 == b.file->md5);
}
std::shared_ptr<const LiveCompiledPolicy> LivePolicyCompiler::Resolve(
 const std::shared_ptr<const LivePolicyRead>& request, const ml::runtime::AnalysisCatalog& catalog, const LiveSpatialBinding& binding) {
 if (!request) throw std::invalid_argument("Live decision policy is absent");
 std::lock_guard lock(mutex_);
 const auto remember = [&](std::size_t i) {
  recent_request_ = request;
  recent_catalog_ = catalog;
  recent_ = i;
  return entries_[i];
 };
 const auto& last = entries_[recent_];
 if (last && last->binding == binding && recent_request_ == request && recent_catalog_ == catalog) return last;
 if (last && last->Matches(request, catalog, binding)) return remember(recent_);
 std::optional<std::size_t> replace;
 for (std::size_t n = 1; n <= entries_.size(); ++n) {
  const auto i = (recent_ + n) % entries_.size();
  const auto& entry = entries_[i];
  if (entry && entry->Matches(request, catalog, binding)) return remember(i);
  if (!replace && (!entry || entry.use_count() == 1)) replace = i;
 }
 if (!replace) throw std::length_error("Live compiled policy capacity is occupied");
 const auto revision = common::types::advance_monotonic_identity(revision_);
 auto result = std::make_shared<const LiveCompiledPolicy>(revision, request, catalog, binding);
 entries_[*replace] = std::move(result);
 revision_ = revision;
 return remember(*replace);
}
const LiveClassPolicy& LiveCompiledPolicy::Class(std::int32_t reference) const { return reference >= 0 && static_cast<std::size_t>(reference) < classes_.size() ? classes_[reference] : fallback_; }
std::span<const imaging::VisualRegion> LiveCompiledPolicy::Cutoff(std::int32_t reference, const std::array<float, 4>& proposal) const {
 const auto& row = Class(reference);
 if (row.cutoff.empty() || std::ranges::any_of(row.allowed, [&](const auto& r) { return !r.allow_cutoff && r.area.contains(proposal); })) return {};
 return std::ranges::any_of(row.allowed, [&](const auto& r) { return r.allow_cutoff && overlaps(r.area, proposal); }) ? std::span{row.cutoff} : std::span<const imaging::VisualRegion>{};
}
imaging::raster::AssistInstance LiveCompiledPolicy::Instance(const LiveAnalysisRegion& region, std::size_t index) const {
 auto instance = region.Instance(index);
 auto proposal = (region.proposals_xyxy.empty() ? region.boxes_xyxy : region.proposals_xyxy)[index];
 for (auto axis : {0, 2}) {
  proposal[axis] += static_cast<float>(binding.sampled.x + region.source_region.x);
  proposal[axis + 1] += static_cast<float>(binding.sampled.y + region.source_region.y);
 }
 instance.clip_regions = Cutoff(region.class_references[index], proposal);
 if (instance.clip_regions.empty()) return instance;
 // Refinement eligibility describes the admitted object, while inference facts
 // keep the original proposal. A union preserves disjoint allowed regions.
 std::optional<std::array<float, 4>> clipped;
 for (const auto area : instance.clip_regions) {
  const std::array part{
   std::max(instance.box[0], float(area.x)), std::max(instance.box[1], float(area.y)), std::min(instance.box[2], float(area.x + area.width)), std::min(instance.box[3], float(area.y + area.height))
  };
  if (part[2] <= part[0] || part[3] <= part[1]) continue;
  if (!clipped)
   clipped = part;
  else
   for (std::size_t axis = 0; axis < 2; ++axis) {
    (*clipped)[axis] = std::min((*clipped)[axis], part[axis]);
    (*clipped)[axis + 2] = std::max((*clipped)[axis + 2], part[axis + 2]);
   }
 }
 instance.box = clipped.value_or(std::array<float, 4>{});
 return instance;
}
void LiveCompiledPolicy::DetectionDomain(LiveLayerId id, std::span<const LiveAnalysisRegion> regions, std::vector<imaging::raster::AssistInstance>& output) const {
 output.clear();
 const auto& layers = Policy().layers;
 const auto found = std::ranges::find(layers, id, &LiveAssistLayer::id);
 if (found == layers.end() || !found->detection_domain) return;
 const auto bit = 1U << static_cast<unsigned>(found - layers.begin());
 for (const auto& region : regions)
  for (std::size_t i = 0; i < region.count; ++i) {
   const auto& meaning = Class(region.class_references[i]);
   if (!(meaning.layers & bit) || !(region.confidences[i] >= meaning.threshold)) continue;
   const auto box = Instance(region, i).box;
   auto source_box = box;
   for (auto n : {0, 2}) {
    source_box[n] += static_cast<float>(binding.sampled.x);
    source_box[n + 1] += static_cast<float>(binding.sampled.y);
   }
   if (!found->domain || found->outside_domain || found->allow_cutoff || found->domain->contains(source_box)) output.push_back({.box = box});
  }
}
LiveDecision LiveCompiledPolicy::Decide(std::int32_t reference, const std::array<float, 4>& box, float raw, std::optional<float> evidence) const {
 const auto& row = Class(reference);
 LiveDecision d{.class_reference = reference, .raw = raw, .adjusted = raw, .threshold = row.threshold};
 // A bypass has known zero evidence. A failed assisted reduction uses raw confidence.
 d.evidence_available = !row.layers || (evidence && std::isfinite(*evidence));
 if (row.layers && d.evidence_available) d.evidence = *evidence;
 if (!std::isfinite(raw) || raw < 0 || raw > 1 || !std::ranges::all_of(box, [](float x) { return std::isfinite(x); }) || box[2] <= box[0] || box[3] <= box[1]) return d;
 const auto qualifies = [&](const LiveRegionPolicy& r) { return r.allow_cutoff ? overlaps(r.area, box) : r.area.contains(box); };
 d.allowed = row.allowed.empty() || std::ranges::any_of(row.allowed, qualifies);
 d.background = std::ranges::any_of(row.background, qualifies);
 d.overlap = !d.background && std::ranges::any_of(clip_, [&](auto r) {
  r.x += binding.sampled.x;
  r.y += binding.sampled.y;
  return overlaps(r, box);
 });
 d.collect = d.background && std::max(d.raw, d.adjusted) >= d.threshold;
 d.training = !d.background && d.adjusted >= d.threshold && overlaps(binding.sampled, box);
 d.display = d.training && d.allowed;
 return d;
}
}  // namespace mmltk::backend::media::live
