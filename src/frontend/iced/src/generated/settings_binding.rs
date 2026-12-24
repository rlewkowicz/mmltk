use super::{
    FeatureId, FileDialogFact, GuiSettingsState, SettingsFieldValue, SettingsLeafConstraint,
    SettingsLeafFact, SettingsValueUpdate,
};
use crate::application_codec::{IntoApplicationValue, Value};
use std::borrow::Cow;
use std::marker::PhantomData;

// Keep the native descriptor with a queued change. A path is allocated only
// when this change is extracted for the wire.
#[derive(Debug, Clone, PartialEq)]
pub struct SettingsChange {
    pub field: &'static SettingsLeafFact,
    pub value: Value,
}

impl SettingsChange {
    pub fn id(&self) -> u64 {
        self.field.stable_field_id
    }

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

pub trait Workflow {
    const FEATURE: FeatureId;
}

// Only the generated projection can grant a field to a native owner.
pub trait Allows<Owner> {}

#[derive(Debug, Clone, Copy)]
pub struct Draft<'a, Owner> {
    settings: Option<&'a GuiSettingsState>,
    pub editable: bool,
    scope: u64,
    owner: PhantomData<Owner>,
}

impl<'a, Owner: Workflow> Draft<'a, Owner> {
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

pub struct Field<T, const ID: u64, const WRITABLE: bool> {
    pub id: u64,
    pub leaf: &'static SettingsLeafFact,
    pub constraint: SettingsLeafConstraint,
    pub dialog: Option<&'static FileDialogFact>,
    pub(super) access: Access<T>,
}

impl<T: IntoApplicationValue, const ID: u64, const WRITABLE: bool> Field<T, ID, WRITABLE> {
    pub(super) fn change(&self, value: T) -> SettingsChange {
        SettingsChange {
            field: self.leaf,
            value: value.into_application_value(),
        }
    }
}

pub(super) struct Access<T> {
    pub default: fn() -> Result<T, String>,
    pub read: fn(&GuiSettingsState) -> Option<&T>,
    pub fallback: Option<fn(&GuiSettingsState) -> T>,
    pub present: fn(&T) -> bool,
    pub prepare: fn(T) -> Result<SettingsFieldValue, String>,
}

impl<T> Copy for Access<T> {}
impl<T> Clone for Access<T> {
    fn clone(&self) -> Self {
        *self
    }
}

pub struct BoundField<'a, T, const WRITABLE: bool = true> {
    state: Option<&'a GuiSettingsState>,
    workflow: FeatureId,
    scope: u64,
    pub editable: bool,
    pub id: u64,
    pub constraint: SettingsLeafConstraint,
    pub workflows: &'static [FeatureId],
    pub dialog: Option<&'static FileDialogFact>,
    access: Access<T>,
}

impl<T, const WRITABLE: bool> Copy for BoundField<'_, T, WRITABLE> {}
impl<T, const WRITABLE: bool> Clone for BoundField<'_, T, WRITABLE> {
    fn clone(&self) -> Self {
        *self
    }
}

impl<'a, T: Clone, const WRITABLE: bool> BoundField<'a, T, WRITABLE> {
    pub fn present(&self) -> bool {
        self.state
            .and_then(self.access.read)
            .is_some_and(self.access.present)
    }

    pub fn value(&self) -> Cow<'a, T> {
        let Some(state) = self.state else {
            return Cow::Owned((self.access.default)().expect("canonical settings default"));
        };
        match (self.access.read)(state) {
            Some(value) => Cow::Borrowed(value),
            None => Cow::Owned(self.access.fallback.expect("optional settings parent")(
                state,
            )),
        }
    }
}

impl<T: 'static> BoundField<'_, T, true> {
    // Iced retains input callbacks. Capture the edit scope and conversion
    // function only, leaving the borrowed settings with this view.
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

    pub fn edit(&self, value: T) -> Result<FieldEdit, String> {
        self.editor()(value)
    }
}

#[derive(Debug, Clone, PartialEq)]
pub struct FieldEdit {
    workflow: FeatureId,
    scope: u64,
    id: u64,
    value: SettingsFieldValue,
}

impl FieldEdit {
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
