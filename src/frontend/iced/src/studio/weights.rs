//! Borrow the authoritative model projection. A catalog row carries its
//! original position even when the site filters or regroups the catalog.
use crate::generated::{
    self, FeatureId, ModelLicense, ModelSelectionOutcome, ModelSelectionSource, ModelTask,
};
use crate::view::workflow::{model_card, progress};
use std::sync::LazyLock;

pub(crate) struct PresetCatalogEntry {
    index: usize,
    entry: &'static generated::PresetCatalogEntry,
}
impl std::ops::Deref for PresetCatalogEntry {
    type Target = generated::PresetCatalogEntry;
    fn deref(&self) -> &Self::Target {
        self.entry
    }
}
impl super::Identity for PresetCatalogEntry {
    type Key = usize;
    fn identity(&self) -> usize {
        self.index
    }
}

pub(super) struct Group {
    pub(super) task: ModelTask,
    pub(super) entries: Vec<PresetCatalogEntry>,
}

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

pub(crate) struct Weights<'a> {
    pub(super) workflow: FeatureId,
    pub(super) source: ModelSelectionSource,
    pub(super) preset: Option<&'a str>,
    pub(super) artifact: &'a str,
    pub(super) display_name: Option<&'static str>,
    pub(super) license: Option<ModelLicense>,
    pub(super) task: Option<ModelTask>,
    pub(super) groups: &'static [Group],
    pub(super) editable: bool,
    pub(super) browse: bool,
    pub(super) active: bool,
    pub(super) prepare: bool,
    pub(super) stop: bool,
    pub(super) status: model_card::StatusPresentation,
    pub(super) lineage: Option<&'a generated::EncoderPretrainingProvenance>,
    pub(super) progress: Option<progress::Progress>,
}

impl<'a> Weights<'a> {
    pub(super) const fn supports(feature: FeatureId) -> bool {
        generated::model_selection_supported(feature)
    }
    pub(super) const fn supports_choose(feature: FeatureId) -> bool {
        Self::supports(feature)
    }
    pub(super) const fn supports_browse(feature: FeatureId) -> bool {
        generated::model_browse_supported(feature)
    }
    pub(super) const fn supports_prepare(feature: FeatureId) -> bool {
        generated::model_preparation_supported(feature)
    }
    pub(super) const fn supports_stop(feature: FeatureId) -> bool {
        generated::model_preparation_supported(feature)
    }

    fn preset_entry(preset: &str) -> Option<&'static generated::PresetCatalogEntry> {
        generated::RFDETR_PRESET_CATALOG
            .iter()
            .find(|entry| entry.presetname.as_ref() == preset)
    }

    pub(crate) fn caption(
        page: FeatureId,
        settings: Option<&generated::GuiSettingsState>,
    ) -> String {
        let Some(selection) =
            settings.and_then(|state| generated::project_model_settings(state, page))
        else {
            return String::new();
        };
        if selection.key.source == ModelSelectionSource::Custom {
            selection.artifact
        } else {
            Self::preset_entry(&selection.key.preset)
                .map_or(selection.key.preset, |entry| entry.displayname.to_string())
        }
    }

    pub(crate) fn new(state: &'a model_card::State<'_>) -> Self {
        let preset = state.preset.as_deref();
        let selected = preset.and_then(Self::preset_entry);
        let prepared = state.model.filter(|model| {
            !model.active && model.terminal.outcome == ModelSelectionOutcome::Accepted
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
            status: model_card::status_presentation(state.model),
            lineage: prepared.and_then(|m| m.selection.encoderpretraining.as_ref()),
            progress: state.model.map(|model| {
                if prepared.is_some() {
                    progress::Progress::default()
                } else {
                    progress::model_presentation(Some(model)).into()
                }
            }),
        }
    }
}

pub(super) fn enum_name(task: impl Into<Option<ModelTask>>) -> &'static str {
    match task.into() {
        None => "",
        Some(ModelTask::Detection) => "Detection",
        Some(ModelTask::Segmentation) => "Segmentation",
        Some(ModelTask::Keypoints) => "Keypoints",
    }
}
