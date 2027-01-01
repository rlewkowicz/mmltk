#pragma once
#include <string_view>
#include "mmltk/frameworks/reflection/member_path.h"
#include "cli_spelling.h"
#include "reflected_descriptors.h"

namespace mmltk::frameworks::reflection {
/// Share one request type and path prefix across options for the same record.
/// Descriptor factories own parsing, emission and presence tracking.
template <class Request, class Owner = Request, auto... Prefix>
struct CliScope final {
  /// Request type accepted by the descriptor even for a nested option.
  using request_type = Request;
  /// Record in which option macros look up the unqualified member.
  using owner_type = Owner;
  /// Append member pointers to the prefix for use in a descriptor or presence check.
  template <auto... Members>
  static constexpr auto path = member_path<Prefix..., Members...>;
  /// Descend through Member, retaining the original request and the path back to it.
  template <auto Member>
  using within = CliScope<Request, accessor_value_t<Owner, Member>, Prefix..., Member>;

  /// Derive the default option spelling from the leaf identifier. Constant evaluation requires
  /// a reflected identity for the entire path.
  template <auto Member>
  [[nodiscard]] static consteval std::string_view name() {
    constexpr auto identity = accessor_member_identity<Request, path<Member>>();
    static_assert(identity.valid(), "CLI spelling requires a canonical reflected member");
    return cli_spelling(identity.name());
  }
};
}  // namespace mmltk::frameworks::reflection

/// Expose Member under an explicit public spelling. Pass the spelling, help text and remaining
/// option arguments in factory order.
#define MMLTK_CLI_NAMED(Scope, Member, ...)                                                  \
  ::mmltk::frameworks::reflection::option<typename Scope::request_type,                      \
                                          Scope::template path<&Scope::owner_type::Member>>( \
      __VA_ARGS__)

/// Account for Member in descriptor coverage. Supply a nonempty reason for omitting it.
#define MMLTK_CLI_UNEXPOSED(Scope, Member, ...)                                                 \
  ::mmltk::frameworks::reflection::unexposed<typename Scope::request_type,                      \
                                             Scope::template path<&Scope::owner_type::Member>>( \
      __VA_ARGS__)

/// Expose Member under its derived spelling. Factory arguments begin with the help text.
#define MMLTK_CLI_OPTION(Scope, Member, ...) \
  MMLTK_CLI_NAMED(Scope, Member, Scope::template name<&Scope::owner_type::Member>(), __VA_ARGS__)
