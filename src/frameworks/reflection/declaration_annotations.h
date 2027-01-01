#pragma once
#include "field_policy.h"

// Syntax only. Types, members, defaults and access remain ordinary declarations;
// field_policy.h owns policy meaning and declaration-local reflection owns its
// materialization. Each expansion preserves the exact annotation type and brace
// initialization, including narrowing diagnostics. Values occur exactly once.
// Variadic value/type tails preserve template commas and bound expressions. For
// a comma-containing Minimum/Maximum type, declare a scoped type alias first.

/// Limit a path, string, byte sequence or bounded dynamic value in bytes.
/// For a sequence of strings the limit applies to each element separately.
#define MMLTK_MAX_BYTES(...) [[= ::mmltk::frameworks::reflection::MaxBytes{__VA_ARGS__}]]

/// Set the minimum byte length of a string, path or byte sequence.
/// Use a separate element policy when validating a collection of strings.
#define MMLTK_MIN_BYTES(...) [[= ::mmltk::frameworks::reflection::MinBytes{__VA_ARGS__}]]

/// Cap the number of elements or the item budget of a dynamic value.
/// For an inplace_vector the limit must fit its fixed storage.
#define MMLTK_MAX_ITEMS(...) [[= ::mmltk::frameworks::reflection::MaxItems{__VA_ARGS__}]]

/// Apply an inclusive lower bound to a non-boolean arithmetic field.
/// Type controls conversion of the bound and preserves list-initialization checks.
#define MMLTK_MINIMUM(Type, ...) [[= ::mmltk::frameworks::reflection::Minimum<Type>{__VA_ARGS__}]]

/// Infer the type of the inclusive lower bound from the supplied expression.
#define MMLTK_MINIMUM_VALUE(...) [[= ::mmltk::frameworks::reflection::Minimum{__VA_ARGS__}]]

/// Apply an inclusive upper bound to a non-boolean arithmetic field.
/// Use an alias for Type if its spelling contains a comma.
#define MMLTK_MAXIMUM(Type, ...) [[= ::mmltk::frameworks::reflection::Maximum<Type>{__VA_ARGS__}]]

/// Require a floating-point input to be finite, rejecting NaNs and both infinities.
#define MMLTK_FINITE [[= ::mmltk::frameworks::reflection::Finite{}]]

/// Constrain a float to the closed unit interval and reject nonfinite inputs.
#define MMLTK_UNIT_FLOAT MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE

/// Constrain a double to the closed unit interval and reject nonfinite inputs.
#define MMLTK_UNIT_DOUBLE MMLTK_MINIMUM(double, 0.0) MMLTK_MAXIMUM(double, 1.0) MMLTK_FINITE

/// Accept zero and positive finite doubles without specifying an upper bound.
#define MMLTK_NONNEGATIVE_DOUBLE MMLTK_MINIMUM(double, 0.0) MMLTK_FINITE

/// Mark a workflow's output path so it stays out of generic settings edits.
/// The workflow still owns path validation and directory reservation.
#define MMLTK_RUNTIME_DESTINATION [[= ::mmltk::frameworks::reflection::RuntimeDestination{}]]

/// Apply the shared path byte limit. The path may still be empty.
#define MMLTK_MAX_PATH_BYTES                     \
  [[= ::mmltk::frameworks::reflection::MaxBytes{ \
    ::mmltk::frameworks::reflection::kMaximumPathBytes}]]

/// Apply the shared name byte limit to the encoded text.
#define MMLTK_MAX_NAME_BYTES                     \
  [[= ::mmltk::frameworks::reflection::MaxBytes{ \
    ::mmltk::frameworks::reflection::kMaximumNameBytes}]]

/// Expose a PresentationKind hint to the UI while leaving layout and labels in Rust.
#define MMLTK_PRESENTATION(...) [[= ::mmltk::frameworks::reflection::Presentation<__VA_ARGS__>{}]]

/// Identify the native provider of selectable rows for this field.
/// Browser projection requires a reflected row type with a supported static shape.
#define MMLTK_CATALOG(...) [[= ::mmltk::frameworks::reflection::CatalogProvider<__VA_ARGS__>{}]]
