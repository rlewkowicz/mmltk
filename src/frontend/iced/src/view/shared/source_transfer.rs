use crate::generated::{FeatureId, SOURCE_TRANSFER_VALUES, SourceTransfer, WorkflowSettingsField};

/// Loading and calibration edit distinct native fields on the initiating page.
/// System Info borrows the same per-page choices as the workflow controls.
pub(crate) struct TransferOptions {
    /// Workflow receiving the data transfer edit.
    pub(crate) feature: FeatureId,
    /// Stable native field ID identifying loading or calibration transfer settings.
    pub(crate) field: u64,
    /// Transfer mode selected in the settings draft.
    pub(crate) value: SourceTransfer,
    /// Whether a transfer mode change is permitted.
    pub(crate) editable: bool,
    /// Whether the choices control calibration input instead of ordinary loading.
    pub(crate) calibration: bool,
}

impl crate::studio::Global for TransferOptions {}

impl TransferOptions {
    /// Bind transfer controls to the initiating workflow and the supplied settings field.
    pub(crate) fn new(
        feature: FeatureId,
        selection: &WorkflowSettingsField<SourceTransfer>,
        editable: bool,
        calibration: bool,
    ) -> Self {
        Self {
            feature,
            field: selection.constraint.stable_field_id,
            value: selection.value,
            editable,
            calibration,
        }
    }

    /// Yield transfer modes in generated declaration order.
    pub(crate) fn iter(&self) -> impl Iterator<Item = SourceTransfer> {
        SOURCE_TRANSFER_VALUES.iter().copied()
    }
}
