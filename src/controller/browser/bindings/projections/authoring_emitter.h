#pragma once

namespace mmltk::controller::browser {
class ApplicationBindingWriter;

/// Project native authoring and display policy into the generated frontend bindings.
namespace binding {
/// Emit training placement options, scheduler availability and final policy selection from native
/// rules.
void emit_training_policy(ApplicationBindingWriter&);
/// Expose typed authoring controls, their value constraints and applicable assist policies.
void emit_authoring_policy(ApplicationBindingWriter&);
/// Generate metric selectors and exact conversions for training and Live source associations.
void emit_metric_projections(ApplicationBindingWriter&);
}  // namespace binding
}  // namespace mmltk::controller::browser
