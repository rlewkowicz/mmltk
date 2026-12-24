use crate::generated::{FeatureId, SOURCE_TRANSFER_VALUES, SourceTransfer, WorkflowSettingsField};

/// Loading and calibration edit distinct native fields on the initiating page.
/// System Info borrows the same per-page choices as the workflow controls.
pub(crate) struct TransferOptions {
    pub(crate) feature: FeatureId,
    pub(crate) field: u64,
    pub(crate) value: SourceTransfer,
    pub(crate) editable: bool,
    pub(crate) calibration: bool,
}

impl crate::studio::Global for TransferOptions {}

impl TransferOptions {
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

    pub(crate) fn iter(&self) -> impl Iterator<Item = SourceTransfer> {
        SOURCE_TRANSFER_VALUES.iter().copied()
    }
}
