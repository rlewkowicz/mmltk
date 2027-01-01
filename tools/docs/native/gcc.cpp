// SPDX-License-Identifier: GPL-3.0-or-later
/// GCC 16.2 observes the unmodified source before template lowering. Each cc1plus
/// process owns a separate spool, so concurrent parses never share a writer.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_set>
#include "gcc-plugin.h"
#include "tree.h"
#include "cp/cp-tree.h"
#include "c-family/c-pragma.h"
#include "plugin-version.h"

/// Required by GCC's plugin loader.
int plugin_is_GPL_compatible;

namespace {
/// Output is private to the current translation unit until the compiler exits.
FILE* spool;
/// Preserve the driver's own preprocessor observer when collecting macros.
decltype(cpp_callbacks::define) previous_define;
/// Avoid re-entering types through injected class names and nested typedefs.
std::unordered_set<unsigned> visited_types;

/// Reject vendor and synthetic locations before allocating printable names.
bool authored(const expanded_location& at) {
  if (!at.file || at.line <= 0 || at.column <= 0)
    return false;
  std::string_view path(at.file);
  return path.starts_with("/workspace/src/") || path.starts_with("/workspace/tools/");
}

/// An included header can contain only aliases or namespace reopenings. Its
/// eligibility for source spelling still requires a successful compiler pass.
void included(void* data, void*) {
  const auto* file = static_cast<const char*>(data);
  if (file &&
      (std::string_view(file).starts_with("/workspace/src/") ||
       std::string_view(file).starts_with("/workspace/tools/")) &&
      ::fprintf(spool, "+%s\n", file) < 0)
    fatal_error(UNKNOWN_LOCATION, "cannot record documentation input");
}

/// Send original byte coordinates and semantic identity separately. The printer
/// may wrap a constraint, so keep line and field delimiters out of its output.
void emit(const expanded_location& at, std::string name, std::string qualified, std::string kind,
          std::string access, std::string identity, std::string formals = {}) {
  std::string row = std::to_string(at.line) + " " + std::to_string(at.column);
  for (auto& field : {std::string(at.file), name, qualified, kind, access, formals, identity}) {
    row += '\t';
    for (char c : field)
      row += c == '\t' || c == '\n' || c == '\r' ? ' ' : c;
  }
  if (::fprintf(spool, "%s\n", row.c_str()) < 0)
    fatal_error(UNKNOWN_LOCATION, "cannot write documentation observations");
}

/// Record active macro definitions even if undefined before the unit ends.
void definition(cpp_reader* reader, location_t loc, cpp_hashnode* node) {
  if (previous_define)
    previous_define(reader, loc, node);
  // GCC gives the directive callback a line with column zero. The definition
  // carries the macro identifier's exact location even for a continued body.
  const auto at = expand_location(cpp_macro_definition_location(node));
  if (authored(at)) {
    std::string name(reinterpret_cast<const char*>(NODE_NAME(node)), NODE_LEN(node));
    emit(at, name, name, "macro", "internal",
         "macro:" + std::string(at.file) + ":" + std::to_string(at.line) + ":" + name);
  }
}

/// Register after libcpp has initialized its callback table.
void start(void*, void*) {
  auto& callback = cpp_get_callbacks(parse_in)->define;
  previous_define = callback;
  callback = definition;
}

/// Classify handwritten entities, including artificial TYPE_DECLs representing
/// an actual class or enum. Instantiated copies have no separate source site.
const char* category(tree decl) {
  if (DECL_IMPLICIT_TYPEDEF_P(decl) && !DECL_SELF_REFERENCE_P(decl)) {
    tree type = TREE_TYPE(decl);
    if (TREE_CODE(type) == ENUMERAL_TYPE)
      return "enum";
    if (CLASS_TYPE_P(type) && !LAMBDA_TYPE_P(type) && !CLASSTYPE_TEMPLATE_INSTANTIATION(type))
      return "record";
    return nullptr;
  }
  if (DECL_ARTIFICIAL(decl) || DECL_SELF_REFERENCE_P(decl))
    return nullptr;
  switch (TREE_CODE(decl)) {
    case FUNCTION_DECL:
      return DECL_CLONED_FUNCTION_P(decl) ? nullptr : "function";
    case FIELD_DECL:
      return "field";
    case VAR_DECL:
      return "variable";
    case CONST_DECL:
      return "enum-constant";
    case TYPE_DECL:
      return "typedef";
    case CONCEPT_DECL:
      return "concept";
    case USING_DECL:
      return "using";
    case NAMESPACE_DECL:
      return DECL_NAMESPACE_ALIAS(decl) ? "namespace-alias" : "namespace";
    default:
      return nullptr;
  }
}

/// Preserve named parameters on each function expansion. An invocation can
/// supply only a launcher name while its replacement list supplies all formals.
std::string macro_formals(tree decl) {
  std::string result;
  if (TREE_CODE(decl) != FUNCTION_DECL || !from_macro_expansion_at(DECL_SOURCE_LOCATION(decl)))
    return result;
  for (tree arg = DECL_ARGUMENTS(decl); arg; arg = DECL_CHAIN(arg)) {
    if (DECL_ARTIFICIAL(arg) || !DECL_NAME(arg))
      continue;
    if (!result.empty())
      result += ',';
    result += IDENTIFIER_POINTER(DECL_NAME(arg));
  }
  return result;
}

/// Scope belongs to GCC. Exclude automatic variables and generated lambda
/// members, but keep named local records and their members.
void observe(tree decl) {
  if (!decl || !DECL_P(decl))
    return;
  if (TREE_CODE(decl) == TEMPLATE_DECL)
    decl = DECL_TEMPLATE_RESULT(decl);
  if (!decl || !DECL_P(decl) || !DECL_NAME(decl) || TREE_CODE(DECL_NAME(decl)) != IDENTIFIER_NODE)
    return;
  const auto at = expand_location(DECL_SOURCE_LOCATION(decl));
  if (!authored(at))
    return;
  const auto* kind = category(decl);
  if (!kind)
    return;
  tree context = DECL_CONTEXT(decl);
  if (context && TREE_CODE(context) == FUNCTION_DECL && TREE_CODE(decl) == VAR_DECL)
    return;
  if (context && CLASS_TYPE_P(context) &&
      (LAMBDA_TYPE_P(context) || CLASSTYPE_TEMPLATE_INSTANTIATION(context)))
    return;
  if (DECL_LANG_SPECIFIC(decl) && (DECL_TEMPLATE_INSTANTIATION(decl) || DECL_MODULE_IMPORT_P(decl)))
    return;

  const int flags = TFF_SCOPE | TFF_NO_TEMPLATE_BINDINGS;
  std::string name = TREE_CODE(decl) == FUNCTION_DECL
                         ? decl_as_string(decl, TFF_UNQUALIFIED_NAME | TFF_NO_FUNCTION_ARGUMENTS |
                                                    TFF_TEMPLATE_NAME | TFF_NO_TEMPLATE_BINDINGS)
                         : IDENTIFIER_POINTER(DECL_NAME(decl));
  std::string qualified = decl_as_string(decl, flags | TFF_NO_FUNCTION_ARGUMENTS);
  // duplicate_decls preserves the original UID across a redeclaration.
  // UIDs are meaningful only inside this cc1plus process. The driver turns
  // each observed equivalence class into a stable key from its source sites.
  std::string identity = std::to_string(DECL_UID(decl));
  const bool member = context && CLASS_TYPE_P(context);
  // A method inherits module attachment from its declaring class. GCC's
  // lookup follows that owner across BMI imports and reports -1 for global
  // declarations. The ABI type retains parameter types and cv/ref qualifiers.
  if (TREE_CODE(decl) == FUNCTION_DECL && modules_p() && TREE_PUBLIC(decl) &&
      DECL_LANG_SPECIFIC(decl) && !DECL_TEMPLATE_INFO(decl) &&
      !uses_template_parms(TREE_TYPE(decl)) && get_originating_module(decl, true) >= 0) {
    // An implicit destructor exception specification may still be deferred.
    // It cannot distinguish overloads, so omit it from this lookup key only.
    tree signature = build_exception_variant(TREE_TYPE(decl), nullptr);
    identity = "module:" + std::string(mangle_type_string(signature));
  } else if (TREE_CODE(decl) == FUNCTION_DECL && TREE_PUBLIC(decl) && context &&
             TREE_CODE(context) == NAMESPACE_DECL && context != global_namespace &&
             DECL_LANG_SPECIFIC(decl) && !DECL_TEMPLATE_INFO(decl) &&
             !DECL_DECLARED_INLINE_P(decl) && !uses_template_parms(TREE_TYPE(decl))) {
    // An external free function can have a prototype and definition in
    // separate units. Its linker name survives typedefs and by-value const.
    identity = "external:" + std::string(IDENTIFIER_POINTER(DECL_ASSEMBLER_NAME(decl)));
  }
  const bool exported = !member && DECL_NAMESPACE_SCOPE_P(decl) && DECL_MODULE_EXPORT_P(decl);
  const char* access = TREE_PRIVATE(decl)     ? "private"
                       : TREE_PROTECTED(decl) ? "protected"
                       : member || exported   ? "public"
                                              : "internal";
  if (!DECL_IMPLICIT_TYPEDEF_P(decl) || !TYPE_ANON_P(TREE_TYPE(decl)))
    emit(at, name, qualified, kind, access, identity, macro_formals(decl));

  if (!DECL_IMPLICIT_TYPEDEF_P(decl))
    return;
  tree type = TREE_TYPE(decl);
  if (!COMPLETE_TYPE_P(type) || !visited_types.insert(TYPE_UID(type)).second)
    return;
  if (TREE_CODE(type) == ENUMERAL_TYPE) {
    for (tree entry = TYPE_VALUES(type); entry; entry = TREE_CHAIN(entry))
      observe(TREE_VALUE(entry));
  } else {
    for (tree field = TYPE_FIELDS(type); field; field = TREE_CHAIN(field))
      observe(field);
  }
}

/// Capture forward declarations before GCC reuses their nodes for definitions.
void declaration(void* data, void*) {
  tree decl = static_cast<tree>(data);
  if (seen_error() || !decl || !DECL_P(decl))
    return;
  // FINISH_DECL can run before GCC assigns a field's owner or a method's
  // access. FINISH_TYPE visits those declarations with their final metadata.
  tree owner = DECL_CONTEXT(decl);
  if (TREE_CODE(decl) == FIELD_DECL || (owner && CLASS_TYPE_P(owner) && !COMPLETE_TYPE_P(owner)))
    return;
  observe(decl);
}

/// Read class fields at definition time, before out-of-line methods can update
/// their source locations. Incomplete tentative parses have no class to visit.
void completed_type(void* data, void*) {
  tree type = static_cast<tree>(data);
  if (!seen_error() && type && CLASS_TYPE_P(type))
    observe(TYPE_NAME(type));
}

/// Namespaces also own template, enum and alias nodes for which GCC does not
/// deliver a declaration event. Traverse bindings without forcing lazy imports.
void bindings(tree space) {
  for (tree decl = cp_namespace_decls(space); decl; decl = TREE_CHAIN(decl)) {
    observe(decl);
    if (TREE_CODE(decl) == NAMESPACE_DECL && !DECL_NAMESPACE_ALIAS(decl) && NAMESPACE_LEVEL(decl) &&
        authored(expand_location(DECL_SOURCE_LOCATION(decl)))) {
      bindings(decl);
    }
  }
}

/// Syntax-only compilation bypasses FINISH_UNIT. FINISH also reports any
/// buffered output failure before GCC selects its process exit status.
void finish(void*, void*) {
  if (!seen_error() && global_namespace)
    bindings(global_namespace);
  if (::fclose(spool) != 0)
    fatal_error(UNKNOWN_LOCATION, "cannot flush documentation observations");
}
}  // namespace

/// Reject ABI mismatches and missing destinations before any parsing begins.
/// @return Nonzero if this compiler cannot safely run the adapter.
int plugin_init(plugin_name_args* info, plugin_gcc_version* version) {
  if (!plugin_default_version_check(version, &gcc_version)) {
    ::fprintf(stderr, "native documentation requires the GCC 16.2 plugin ABI\n");
    return 1;
  }
  const char* path = std::getenv("MMLTK_GCC_OBSERVATIONS");
  if (!path || !(spool = ::fopen(path, "w"))) {
    ::fprintf(stderr, "cannot open GCC documentation output\n");
    return 1;
  }
  register_callback(info->base_name, PLUGIN_START_UNIT, start, nullptr);
  register_callback(info->base_name, PLUGIN_INCLUDE_FILE, included, nullptr);
  register_callback(info->base_name, PLUGIN_FINISH_DECL, declaration, nullptr);
  register_callback(info->base_name, PLUGIN_FINISH_PARSE_FUNCTION, declaration, nullptr);
  register_callback(info->base_name, PLUGIN_FINISH_TYPE, completed_type, nullptr);
  register_callback(info->base_name, PLUGIN_FINISH, finish, nullptr);
  return 0;
}
