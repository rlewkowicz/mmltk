use super::{
    FeatureId, FileDialogFact, GuiSettingsState, SettingsFieldValue, SettingsLeafConstraint,
    SettingsLeafFact, SettingsValueUpdate,
};
use crate::application_codec::{IntoApplicationValue, Value};
use std::borrow::Cow;
use std::marker::PhantomData;

/// Queued change retaining its native descriptor until a wire path is required.
#[derive(Debug, Clone, PartialEq)]
pub struct SettingsChange {
    /// Canonical leaf descriptor providing the stable ID and settings path.
    pub field: &'static SettingsLeafFact,
    /// Encoded replacement payload awaiting transmission.
    pub value: Value,
}

impl SettingsChange {
    /// Return the native field identity without allocating a path.
    pub fn id(&self) -> u64 {
        self.field.stable_field_id
    }

    /// Consume the change and materialize the settings path alongside its value.
    pub fn into_wire(self) -> SettingsValueUpdate {
        SettingsValueUpdate {
            path: self.field.path.into(),
            value: self.value,
        }
    }
}

#[cfg(test)]
mod tests {
    use crate::generated::{
        self as native,
        settings_access::{ValidateDraft, field_workflows::field_validate::field_request},
    };

    #[test]
    fn unavailable_settings_display_defaults_without_granting_edit_authority() {
        let draft = ValidateDraft::optional(None, true, 42);
        let batch = draft.bind(field_request::field_batch_size::FIELD);
        assert!(!draft.editable && !batch.editable && !batch.present());
        assert_eq!(
            *batch.value(),
            native::default_workflowsvalidaterequestbatchsize().unwrap()
        );
        assert!(batch.edit(4).is_err());
    }
}

/// Associate a generated settings owner with its native feature.
pub trait Workflow {
    /// Feature identity attached to edits from this owner.
    const FEATURE: FeatureId;
}

// Only the generated projection can grant a field to a native owner.
/// Compile-time permission granted by the generated projection to bind a field to an owner.
pub trait Allows<Owner> {}

/// Workflow-scoped view of settings and current edit authority.
#[derive(Debug, Clone, Copy)]
pub struct Draft<'a, Owner> {
    /// Borrowed settings when a snapshot has been installed.
    settings: Option<&'a GuiSettingsState>,
    /// Whether an installed draft permits edits subject to individual field restrictions.
    pub editable: bool,
    /// Identity used to invalidate callbacks from an earlier editing context.
    scope: u64,
    /// Type marker enforcing ownership without storing a workflow instance.
    owner: PhantomData<Owner>,
}

impl<'a, Owner: Workflow> Draft<'a, Owner> {
    /// Bind an installed settings snapshot to an edit scope and access policy.
    pub fn new(settings: &'a GuiSettingsState, editable: bool, scope: u64) -> Self {
        Self::optional(Some(settings), editable, scope)
    }

    /// Disabled fields still display the canonical native defaults before a
    /// settings snapshot is installed. No editor is admitted in this state.
    pub fn optional(settings: Option<&'a GuiSettingsState>, editable: bool, scope: u64) -> Self {
        Self {
            settings,
            editable: editable && settings.is_some(),
            scope,
            owner: PhantomData,
        }
    }

    /// Project an allowed field into this draft, combining its writability with draft permissions.
    pub fn bind<T: Clone + 'static, const ID: u64, const WRITABLE: bool>(
        &self,
        field: Field<T, ID, WRITABLE>,
    ) -> BoundField<'a, T, WRITABLE>
    where
        Field<T, ID, WRITABLE>: Allows<Owner>,
    {
        BoundField {
            state: self.settings,
            workflow: Owner::FEATURE,
            scope: self.scope,
            editable: self.editable && WRITABLE,
            id: ID,
            constraint: field.constraint,
            workflows: field.leaf.workflows,
            dialog: field.dialog,
            access: field.access,
        }
    }
}

/// Typed generated settings descriptor with compile-time identity and write policy.
pub struct Field<T, const ID: u64, const WRITABLE: bool> {
    /// Stable native ID associated with the descriptor.
    pub id: u64,
    /// Static schema record shared by changes to this field.
    pub leaf: &'static SettingsLeafFact,
    /// Generated value limits and other input constraints.
    pub constraint: SettingsLeafConstraint,
    /// Optional file picker metadata for path-valued fields.
    pub dialog: Option<&'static FileDialogFact>,
    /// Typed read, fallback and conversion functions for this leaf.
    pub(super) access: Access<T>,
}

impl<T: IntoApplicationValue, const ID: u64, const WRITABLE: bool> Field<T, ID, WRITABLE> {
    /// Encode a replacement while preserving the original native descriptor.
    pub(super) fn change(&self, value: T) -> SettingsChange {
        SettingsChange {
            field: self.leaf,
            value: value.into_application_value(),
        }
    }
}

/// Function pointers supplying typed access without retaining a settings instance.
pub(super) struct Access<T> {
    /// Construct the canonical default before settings are available.
    pub default: fn() -> Result<T, String>,
    /// Borrow the leaf when all required parent values exist.
    pub read: fn(&GuiSettingsState) -> Option<&T>,
    /// Supply an owned value when an optional settings parent is absent.
    pub fallback: Option<fn(&GuiSettingsState) -> T>,
    /// Test whether the retrieved value represents a present field.
    pub present: fn(&T) -> bool,
    /// Convert an editor value to the native settings variant or explain the refusal.
    pub prepare: fn(T) -> Result<SettingsFieldValue, String>,
}

impl<T: Clone> Access<T> {
    /// Borrow an installed value or construct its missing-parent fallback or canonical default.
    pub(super) fn value(self, state: Option<&GuiSettingsState>) -> Cow<'_, T> {
        let Some(state) = state else {
            return Cow::Owned((self.default)().expect("canonical settings default"));
        };
        match (self.read)(state) {
            Some(value) => Cow::Borrowed(value),
            None => Cow::Owned(self.fallback.expect("optional settings parent")(state)),
        }
    }
}

impl<T> Copy for Access<T> {}
impl<T> Clone for Access<T> {
    /// Copy access functions without cloning any settings data.
    fn clone(&self) -> Self {
        *self
    }
}

/// A typed field resolved for one workflow, draft scope and permission state.
pub struct BoundField<'a, T, const WRITABLE: bool = true> {
    /// Optional installed settings supplying the current value.
    state: Option<&'a GuiSettingsState>,
    /// Feature authorized to produce edits from this binding.
    workflow: FeatureId,
    /// Edit context captured when the field was bound.
    scope: u64,
    /// Whether both the descriptor and the draft allow changes.
    pub editable: bool,
    /// Stable ID used to route a prepared edit.
    pub id: u64,
    /// Native restrictions presented to the editor.
    pub constraint: SettingsLeafConstraint,
    /// Features associated with this settings leaf by the native schema.
    pub workflows: &'static [FeatureId],
    /// Picker description available for fields backed by file selection.
    pub dialog: Option<&'static FileDialogFact>,
    /// Generated functions for reading and preparing this field's value.
    access: Access<T>,
}

impl<T, const WRITABLE: bool> Copy for BoundField<'_, T, WRITABLE> {}
impl<T, const WRITABLE: bool> Clone for BoundField<'_, T, WRITABLE> {
    /// Copy a binding while preserving its borrow of the original snapshot.
    fn clone(&self) -> Self {
        *self
    }
}

impl<'a, T: Clone, const WRITABLE: bool> BoundField<'a, T, WRITABLE> {
    /// Check actual field presence without substituting displayed defaults.
    pub fn present(&self) -> bool {
        self.state
            .and_then(self.access.read)
            .is_some_and(self.access.present)
    }

    /// Borrow the stored value or return an owned fallback for display.
    pub fn value(&self) -> Cow<'a, T> {
        self.access.value(self.state)
    }
}

impl<T: 'static> BoundField<'_, T, true> {
    // Iced retains input callbacks. Capture the edit scope and conversion
    // function only, leaving the borrowed settings with this view.
    /// Build a retained edit callback that captures scope and conversion data without borrowing the
    /// draft.
    pub fn editor(&self) -> impl Fn(T) -> Result<FieldEdit, String> + Copy + 'static + use<T> {
        let Self {
            workflow,
            scope,
            editable,
            id,
            access: Access { prepare, .. },
            ..
        } = *self;
        move |value| {
            if !editable {
                return Err("Settings are not editable.".into());
            }
            Ok(FieldEdit {
                workflow,
                scope,
                id,
                value: prepare(value)?,
            })
        }
    }

    /// Prepare a scoped edit immediately, rejecting disabled bindings or invalid values.
    pub fn edit(&self, value: T) -> Result<FieldEdit, String> {
        self.editor()(value)
    }
}

/// Converted field update tied to its originating workflow and edit context.
#[derive(Debug, Clone, PartialEq)]
pub struct FieldEdit {
    /// Feature whose editor prepared this change.
    workflow: FeatureId,
    /// Original context identity used to reject stale edits.
    scope: u64,
    /// Native destination field ID.
    id: u64,
    /// Typed replacement ready for the settings reducer.
    value: SettingsFieldValue,
}

impl FieldEdit {
    /// Consume a current edit and return its field and value, rejecting a different workflow or
    /// scope.
    pub(crate) fn into_parts(
        self,
        workflow: FeatureId,
        scope: u64,
    ) -> Result<(u64, SettingsFieldValue), String> {
        if self.workflow != workflow || self.scope != scope {
            return Err("The settings control is no longer current.".into());
        }
        Ok((self.id, self.value))
    }
}
