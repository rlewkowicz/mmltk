#include "detail/benchmark_trace.h"
#include "compile_execution.h"
#include "compile_resources.h"

namespace mmltk::backend::data::benchmark_internal {
/// Projects canonical materialized fields into execution trace records.
namespace reflection = mmltk::frameworks::reflection;

detail::CompileExecutionObserver observe_compile_execution(const BenchmarkTraceSink& sink,
                                                           std::string_view reservation_event) {
  if (!sink)
    return {};
  detail::CompileExecutionObservationDemand demand{
    .snapshots = sink.accepts("compile.execution"),
    .record_rejections = sink.accepts("compile.record.rejected"),
    .continuation_rejections = sink.accepts("compile.continuation.rejected"),
    .reservations = sink.accepts(reservation_event),
    .retired = sink.accepts("compile.execution.retired")};
  demand.aggregates = demand.any();
  if (!demand.any())
    return {};
  return {demand, [sink, reservation_event](std::string_view event,
                                            const detail::CompileExecutionSnapshot& value) {
            trace_compile_execution(sink, value.reservation ? reservation_event : event, value);
          }};
}

nlohmann::json benchmark_observation_fields(
    const detail::CompileAdmissionObservation& observation) {
  nlohmann::json result = nlohmann::json::object();
  reflection::visit_materialized_members<
      detail::CompileAdmissionObservation>([&]<class Declaration>(const auto& field) {
    const auto& value = observation.*Declaration::pointer;
    if constexpr (std::same_as<typename Declaration::member_type, detail::CompileResources>) {
      reflection::visit_materialized_members<detail::CompileResources>([&]<class Resource>(
                                                                           const auto&) {
        // The retained flat trace has three semantic aliases; every other key and
        // value follows the canonical request without a second field inventory.
        constexpr auto key = [] {
          constexpr auto name = reflection::materialized_member_name<Resource::pointer>();
          if constexpr (name ==
                        reflection::materialized_member_name<&detail::CompileResources::bytes>())
            return std::string_view{"requested_bytes"};
          else if constexpr (name == reflection::materialized_member_name<
                                         &detail::CompileResources::workspace_window>())
            return std::string_view{"window"};
          else if constexpr (name == reflection::materialized_member_name<
                                         &detail::CompileResources::workspace_class>())
            return std::string_view{"work_class"};
          else
            return name;
        }();
        result[key] = value.*Resource::pointer;
      });
    } else {
      result[field.member_name] = value;
    }
  });
  return result;
}

void trace_compile_execution(const BenchmarkTraceSink& sink, std::string_view event,
                             const detail::CompileExecutionSnapshot& value) noexcept {
  trace_benchmark_event(sink, event, [&] {
    if (value.reservation) {
      const auto& request = *value.reservation;
      nlohmann::json result{{"file", request.location.file_name()},
                            {"line", request.location.line()},
                            {"function", request.location.function_name()},
                            {"requested_bytes", request.requested.bytes},
                            {"denial", request.denial},
                            {"resource_epoch", request.resource_epoch},
                            {"records", value.records},
                            {"record_limit", value.record_limit},
                            {"largest_eligible_extent", request.largest_eligible_extent},
                            {"costs", benchmark_observation_fields(value.costs)},
                            {"requested_descriptors", request.requested.descriptors},
                            {"requested_continuation", request.requested.continuation_descriptors},
                            {"producer", request.requested.producer},
                            {"held_bytes", value.resources.bytes},
                            {"byte_target", value.byte_target},
                            {"held_descriptors", value.resources.descriptors},
                            {"committed_descriptors", value.resources.continuation_descriptors},
                            {"descriptor_limit", value.descriptor_limit},
                            {"parents", nlohmann::json::array()},
                            {"owners", nlohmann::json::array()}};
      for (const auto& credit : request.parents)
        result["parents"].push_back({{"bytes", credit.resources.bytes},
                                     {"descriptors", credit.resources.descriptors},
                                     {"available", credit.available},
                                     {"borrowed", credit.borrowed},
                                     {"descriptors_retired", credit.descriptors_retired},
                                     {"continuations_released", credit.continuations_released}});
      for (const auto& credit : request.owners)
        result["owners"].push_back({{"id", credit.id},
                                    {"parent", credit.parent},
                                    {"file", credit.location.file_name()},
                                    {"line", credit.location.line()},
                                    {"bytes", credit.resources.bytes},
                                    {"descriptors", credit.resources.descriptors},
                                    {"available", credit.available},
                                    {"borrowed", credit.borrowed}});
      return result;
    }
    auto result = nlohmann::json::object();
    reflection::visit_materialized_members<detail::CompileExecutionSnapshot>(
        [&]<class Declaration>(const auto& field) {
          /// Selects specialized encodings for reflected resource, demand and aggregate members.
          using Member = typename Declaration::member_type;
          const auto& member = value.*Declaration::pointer;
          if constexpr (std::same_as<Member, detail::CompileResources>) {
            result["bytes"] = member.bytes;
            result["descriptors"] = member.descriptors;
            result["descriptor_promises"] = member.continuation_descriptors;
          } else if constexpr (std::same_as<Member, detail::CompileArenaObservation> ||
                               std::same_as<Member, detail::CompileExecutionCosts>) {
            result[field.member_name] = benchmark_observation_fields(member);
          } else if constexpr (std::same_as<Member, decltype(value.demands)>) {
            auto& demands = result[field.member_name] = nlohmann::json::array();
            for (const auto& demand : member)
              demands.push_back(benchmark_observation_fields(demand));
          } else if constexpr (!std::same_as<Member, decltype(value.reservation)>) {
            result[field.member_name] = member;
          }
        });
    return result;
  });
}
}  // namespace mmltk::backend::data::benchmark_internal
