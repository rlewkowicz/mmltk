//! Borrow the authoritative model projection. A catalog row carries its
//! original position even when the site filters or regroups the catalog.
use crate::generated::{
    self, FeatureId, ModelLicense, ModelSelectionOutcome, ModelSelectionSource, ModelTask,
};
use crate::view::workflow::{model_card, progress};
use std::sync::LazyLock;

/// Keeps a catalog row tied to its original identity across filtering and regrouping.
pub(crate) struct PresetCatalogEntry {
    /// Records the zero-based position in the generated preset catalog.
    index: usize,
    /// Borrows the immutable native projection for this option.
    entry: &'static generated::PresetCatalogEntry,
}
impl std::ops::Deref for PresetCatalogEntry {
    /// Exposes the generated preset fields through the indexed row.
    type Target = generated::PresetCatalogEntry;
    /// Borrow the underlying preset without cloning its metadata.
    fn deref(&self) -> &Self::Target {
        self.entry
    }
}
impl super::Identity for PresetCatalogEntry {
    /// Uses a catalog position as the stable widget key.
    type Key = usize;
    /// Return the original index regardless of the option's current group.
    fn identity(&self) -> usize {
        self.index
    }
}

/// Collects available model presets for one supported task.
pub(super) struct Group {
    /// Identifies the prediction task shared by every option in the group.
    pub(super) task: ModelTask,
    /// Preserves catalog order within this task.
    pub(super) entries: Vec<PresetCatalogEntry>,
}

/// Builds nonempty groups once in generated task order.
static GROUPS: LazyLock<Vec<Group>> = LazyLock::new(|| {
    generated::MODEL_TASK_VALUES
        .iter()
        .filter_map(|&task| {
            let entries = generated::RFDETR_PRESET_CATALOG
                .iter()
                .enumerate()
                .filter(|(_, entry)| entry.task == task)
                .map(|(index, entry)| PresetCatalogEntry { index, entry })
                .collect::<Vec<_>>();
            (!entries.is_empty()).then_some(Group { task, entries })
        })
        .collect()
});

/// Borrows the model card state for a Studio weights selector.
pub(crate) struct Weights<'a> {
    /// Routes selection actions to the owning feature.
    pub(super) workflow: FeatureId,
    /// Distinguishes a canonical preset from a custom artifact.
    pub(super) source: ModelSelectionSource,
    /// Borrows the selected preset key when present.
    pub(super) preset: Option<&'a str>,
    /// Borrows the current artifact path for display and selection.
    pub(super) artifact: &'a str,
    /// Exposes a readable catalog label for recognized presets.
    pub(super) display_name: Option<&'static str>,
    /// Supplies the catalog license when the preset is known.
    pub(super) license: Option<ModelLicense>,
    /// Prefers the admitted task with a source-specific fallback for unconfirmed selections.
    pub(super) task: Option<ModelTask>,
    /// Shares all nonempty preset groups across selector instances.
    pub(super) groups: &'static [Group],
    /// Enables changes while model settings are available.
    pub(super) editable: bool,
    /// Allows opening the artifact picker when settings are enabled.
    pub(super) browse: bool,
    /// Reflects preparation activity reported by the model projection.
    pub(super) active: bool,
    /// Enables a new preparation request according to the card state.
    pub(super) prepare: bool,
    /// Enables cancellation according to the card state.
    pub(super) stop: bool,
    /// Prioritizes the current inspection message over model preparation status.
    pub(super) status: model_card::StatusPresentation,
    /// Borrows encoder pretraining provenance from an accepted inactive result outside inspection.
    pub(super) lineage: Option<&'a generated::EncoderPretrainingProvenance>,
    /// Carries display progress, resetting it during inspection or after acceptance.
    pub(super) progress: Option<progress::Progress>,
}

impl<'a> Weights<'a> {
    /// Check the generated capability for model selection by feature.
    pub(super) const fn supports(feature: FeatureId) -> bool {
        generated::model_selection_supported(feature)
    }
    /// Allow preset choice on features that expose model selection.
    pub(super) const fn supports_choose(feature: FeatureId) -> bool {
        Self::supports(feature)
    }
    /// Check whether this workflow offers a model file browser.
    pub(super) const fn supports_browse(feature: FeatureId) -> bool {
        generated::model_browse_supported(feature)
    }
    /// Query the workflow capability before offering preparation controls.
    pub(super) const fn supports_prepare(feature: FeatureId) -> bool {
        generated::model_preparation_supported(feature)
    }
    /// Expose a stop action only for features supporting preparation.
    pub(super) const fn supports_stop(feature: FeatureId) -> bool {
        generated::model_preparation_supported(feature)
    }

    /// Look up an exact preset key and borrow its static catalog entry.
    pub(crate) fn preset_entry(preset: &str) -> Option<&'static generated::PresetCatalogEntry> {
        generated::RFDETR_PRESET_CATALOG
            .iter()
            .find(|entry| entry.presetname.as_ref() == preset)
    }

    /// Format the page's projected model choice or return empty text without a projection.
    pub(crate) fn caption(
        page: FeatureId,
        settings: Option<&generated::GuiSettingsState>,
    ) -> String {
        let Some(selection) =
            settings.and_then(|state| generated::project_model_settings(state, page))
        else {
            return String::new();
        };
        Self::selection_caption(selection)
    }

    /// Show the custom path or resolve a preset name, falling back to its key.
    pub(crate) fn selection_caption(selection: generated::ModelSettingsProjection) -> String {
        if selection.key.source == ModelSelectionSource::Custom {
            selection.artifact
        } else {
            Self::preset_entry(&selection.key.preset)
                .map_or(selection.key.preset, |entry| entry.displayname.to_string())
        }
    }

    /// Build a borrowed selector with task fallback restricted to matching custom artifacts or
    /// catalog entries.
    pub(crate) fn new(state: &'a model_card::State<'_>) -> Self {
        let preset = state.preset.as_deref();
        let selected = preset.and_then(Self::preset_entry);
        let inspection = model_card::inspection_status(state.inspection);
        let inspecting = inspection.is_some();
        let prepared = state.model.filter(|model| {
            !inspecting
                && !model.active
                && model.terminal.outcome == ModelSelectionOutcome::Accepted
        });
        let task = state.admitted_task.or_else(|| match state.source {
            ModelSelectionSource::Canonical => selected.map(|entry| entry.task),
            ModelSelectionSource::Custom => prepared
                .filter(|model| {
                    model.selection.artifact == state.artifact
                        && model.selection.key.source == state.source
                })
                .map(|model| model.selection.task),
        });
        Self {
            workflow: state.workflow,
            source: state.source,
            preset,
            artifact: &state.artifact,
            display_name: selected.map(|e| e.displayname.as_ref()),
            license: selected.map(|e| e.license),
            task,
            groups: &GROUPS,
            editable: state.settings_enabled,
            browse: state.settings_enabled,
            active: state.model.is_some_and(|m| m.active),
            prepare: state.prepare_enabled,
            stop: state.stop_enabled,
            status: inspection.unwrap_or_else(|| model_card::status_presentation(state.model)),
            lineage: prepared.and_then(|m| m.selection.encoderpretraining.as_ref()),
            progress: if inspecting || prepared.is_some() {
                Some(progress::Progress::default())
            } else {
                state
                    .model
                    .map(|model| progress::model_presentation(Some(model)).into())
            },
        }
    }
}

/// Return the task's display spelling or empty text when the task is unknown.
pub(super) fn enum_name(task: impl Into<Option<ModelTask>>) -> &'static str {
    match task.into() {
        None => "",
        Some(ModelTask::Detection) => "Detection",
        Some(ModelTask::Segmentation) => "Segmentation",
        Some(ModelTask::Keypoints) => "Keypoints",
    }
}
