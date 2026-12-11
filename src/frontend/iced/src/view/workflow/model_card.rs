use crate::fluent_theme::Element;
use crate::generated::{FeatureId, ModelArtifactInputKind, ModelSelectionSource, ModelUiState};
use crate::view::shared::{controls, status_text};
use iced::Fill;
use iced::widget::{column, container, row, space, text};
#[derive(Debug, Clone)]
pub enum Message {
    TogglePresets,
    DismissPresets,
    PresetSelected(usize),
    BrowseRequested,
    ArtifactSelected { path: String, generation: u64 },
    PrepareRequested,
    StopRequested,
}

#[derive(Debug, Clone)]
pub enum Outcome {
    ChooserDismissed(Option<crate::view::settings::EditSchedule>),
    SettingsEdited(crate::view::settings::EditSchedule),
    ArtifactSelected(crate::view::settings::EditSchedule),
    BrowseRequested(crate::generated::FileDialogTarget),
    PrepareRequested,
    StopRequested,
}

pub struct Component {
    workflow: FeatureId,
    applied_dialog_generation: u64,
    presets_open: bool,
}

impl Default for Component {
    fn default() -> Self {
        Self::new(FeatureId::Train)
    }
}

impl Component {
    pub const fn new(workflow: FeatureId) -> Self {
        Self {
            workflow,
            applied_dialog_generation: 0,
            presets_open: false,
        }
    }

    pub fn rebase(&mut self, _model: &crate::view_model::ApplicationModel, workflow: FeatureId) {
        self.workflow = workflow;
    }

    pub fn update(
        &mut self,
        message: Message,
        file_dialog: Option<&crate::generated::FileDialogSnapshot>,
        settings: &mut crate::view::settings::SettingsModel,
    ) -> Result<Option<Outcome>, String> {
        use crate::view::settings::EditCadence;
        let outcome = match message {
            Message::TogglePresets => {
                self.presets_open = !self.presets_open;
                return Ok(None);
            }
            Message::DismissPresets => {
                if !std::mem::take(&mut self.presets_open) {
                    return Ok(None);
                }
                Outcome::ChooserDismissed(None)
            }
            Message::PresetSelected(index) => {
                let preset = crate::generated::RFDETR_PRESET_CATALOG
                    .get(index)
                    .ok_or_else(|| "Generated model preset is unavailable.".to_owned())?;
                let draft = settings
                    .draft
                    .as_ref()
                    .ok_or_else(|| "Model settings are unavailable.".to_owned())?;
                let projection = projection(draft, self.workflow)?;
                let input = compatible_input(
                    self.workflow,
                    ModelSelectionSource::Canonical,
                    projection.selection.key.input,
                )?;
                let resolution = preset.resolution as i32;
                let name = preset.presetname.to_string();
                let schedule = settings.edit_fields(
                    EditCadence::Debounced,
                    [
                        (
                            projection.fields.key_fields.source,
                            crate::generated::SettingsFieldValue::ModelSelectionSource(
                                ModelSelectionSource::Canonical,
                            ),
                        ),
                        (
                            projection.fields.key_fields.input,
                            crate::generated::SettingsFieldValue::ModelArtifactInputKind(input),
                        ),
                        (
                            projection.fields.key_fields.resolution,
                            crate::generated::SettingsFieldValue::I32(resolution),
                        ),
                        (
                            projection.fields.key_fields.preset,
                            crate::generated::SettingsFieldValue::String(name),
                        ),
                        (
                            projection.fields.key_fields.classlayoutpath,
                            crate::generated::SettingsFieldValue::String(String::new()),
                        ),
                    ],
                )?;
                if std::mem::take(&mut self.presets_open) {
                    Outcome::ChooserDismissed(Some(schedule))
                } else {
                    Outcome::SettingsEdited(schedule)
                }
            }
            Message::BrowseRequested => {
                let draft = settings
                    .draft
                    .as_ref()
                    .ok_or_else(|| "Model settings are unavailable.".to_owned())?;
                let projection = projection(draft, self.workflow)?;
                let row = custom_compatible_row(&projection)?;
                let target = dialog_for_row(row)?.target.clone();
                Outcome::BrowseRequested(crate::generated::FileDialogTarget::ModelArtifactTarget(
                    target,
                ))
            }
            Message::ArtifactSelected { path, generation } => {
                let workflow = self.workflow;
                let draft = settings
                    .draft
                    .as_ref()
                    .ok_or_else(|| "Model settings are unavailable.".to_owned())?;
                let projection = projection(draft, workflow)?;
                let opening = dialog_for_row(custom_compatible_row(&projection)?)?;
                if pending_artifact_selection(
                    file_dialog,
                    &opening.target,
                    self.applied_dialog_generation,
                ) != Some((path.as_str(), generation))
                {
                    return Err("The custom model selection is stale.".to_owned());
                }
                let schedule = select_artifact(settings, workflow, path)?;
                self.applied_dialog_generation = generation;
                Outcome::ArtifactSelected(schedule)
            }
            Message::PrepareRequested => Outcome::PrepareRequested,
            Message::StopRequested => Outcome::StopRequested,
        };
        Ok(Some(outcome))
    }

    pub fn view<'a>(&'a self, state: State<'a>) -> Element<'a, Message> {
        debug_assert_eq!(self.workflow, state.workflow);
        view_with(state, self.presets_open, None, |message| message)
    }
    pub fn view_with<'a, M: Clone + 'a>(
        &'a self,
        state: State<'a>,
        content: Element<'a, M>,
        map: fn(Message) -> M,
    ) -> Element<'a, M> {
        view_with(state, self.presets_open, Some(content), map)
    }
}

fn projection(
    draft: &crate::generated::GuiSettingsState,
    workflow: FeatureId,
) -> Result<crate::view_model::ModelSettingsProjection, String> {
    crate::view_model::model_settings_projection(draft, workflow)
        .ok_or_else(|| "Generated model settings projection is unavailable.".to_owned())
}

pub struct State<'a> {
    pub workflow: FeatureId,
    pub preset: Option<String>,
    pub admitted_task: Option<crate::generated::ModelTask>,
    pub source: ModelSelectionSource,
    pub artifact: String,
    pub model: Option<&'a ModelUiState>,
    pub settings_enabled: bool,
    pub prepare_enabled: bool,
    pub stop_enabled: bool,
}

impl<'a> State<'a> {
    pub(crate) fn task_summary(
        &self,
        preset: Option<&crate::generated::PresetCatalogEntry>,
    ) -> String {
        use crate::generated::{ModelLicense, ModelSelectionOutcome};
        let canonical = self.source == ModelSelectionSource::Canonical;
        let task = if let Some(task) = self.admitted_task {
            Some(task)
        } else if canonical {
            preset.map(|entry| entry.task)
        } else {
            self.model
                .filter(|model| {
                    !model.active
                        && model.terminal.outcome == ModelSelectionOutcome::Accepted
                        && model.selection.artifact == self.artifact
                        && model.selection.key.source == self.source
                })
                .map(|model| model.selection.task)
        };
        let Some(task) = task else {
            return if canonical {
                String::new()
            } else {
                "Custom artifact".into()
            };
        };
        let task = task_label(task);
        let detail = if canonical {
            let Some(preset) = preset else {
                return task.into();
            };
            match preset.license {
                ModelLicense::Apache20 => "Apache 2.0",
                ModelLicense::PlatformModel10 => "Roboflow Platform Model License 1.0",
            }
        } else {
            "Custom artifact"
        };
        format!("{task} · {detail}")
    }

    pub fn from_settings(
        workflow: FeatureId,
        settings: Option<&'a crate::generated::GuiSettingsState>,
        model: Option<&'a ModelUiState>,
        settings_enabled: bool,
        prepare_enabled: bool,
        stop_enabled: bool,
    ) -> Self {
        let projection = settings
            .and_then(|settings| crate::view_model::model_settings_projection(settings, workflow));
        let source = projection
            .as_ref()
            .map_or(ModelSelectionSource::Canonical, |value| {
                value.selection.key.source
            });
        let preset = projection
            .as_ref()
            .map(|value| value.selection.key.preset.clone());
        let model = model.filter(|model| {
            model.active
                || model.terminal.outcome != crate::generated::ModelSelectionOutcome::Accepted
                || projection
                    .as_ref()
                    .is_some_and(|projection| projection.matches(&model.selection))
        });
        let artifact = projection.map_or_else(String::new, |value| value.selection.artifact);
        Self {
            workflow,
            preset,
            admitted_task: None,
            source,
            artifact,
            model,
            settings_enabled,
            prepare_enabled,
            stop_enabled,
        }
    }
}

fn compatibility(
    workflow: FeatureId,
) -> impl Iterator<Item = &'static crate::generated::ModelSelectionCompatibility> {
    crate::generated::MODEL_SELECTION_COMPATIBILITY_CATALOG
        .iter()
        .filter(move |row| row.workflow == workflow)
}

fn source_allowed(
    row: &crate::generated::ModelSelectionCompatibility,
    source: ModelSelectionSource,
) -> bool {
    match source {
        ModelSelectionSource::Canonical => row.canonicalallowed,
        ModelSelectionSource::Custom => row.customallowed,
    }
}

fn compatible_input(
    workflow: FeatureId,
    source: ModelSelectionSource,
    current: ModelArtifactInputKind,
) -> Result<ModelArtifactInputKind, String> {
    compatibility(workflow)
        .find(|row| row.input == current && source_allowed(row, source))
        .or_else(|| compatibility(workflow).find(|row| source_allowed(row, source)))
        .map(|row| row.input)
        .ok_or_else(|| "Generated catalog has no compatible input for this source.".to_owned())
}

fn custom_compatible_row(
    projection: &crate::view_model::ModelSettingsProjection,
) -> Result<&'static crate::generated::ModelSelectionCompatibility, String> {
    let workflow = projection.fields.target.workflow;
    compatibility(workflow)
        .find(|row| row.input == projection.selection.key.input && row.customallowed)
        .or_else(|| compatibility(workflow).find(|row| row.customallowed))
        .ok_or_else(|| {
            "Generated catalog has no custom row for the current model input.".to_owned()
        })
}

pub(crate) fn select_artifact(
    settings: &mut crate::view::settings::SettingsModel,
    workflow: FeatureId,
    path: String,
) -> Result<crate::view::settings::EditSchedule, String> {
    use crate::generated::SettingsFieldValue as Value;
    let row = artifact_row(workflow, &path)?;
    let dialog = dialog_for_row(row)?;
    let fields = [
        (
            dialog.key_fields.source,
            Value::ModelSelectionSource(ModelSelectionSource::Custom),
        ),
        (
            dialog.key_fields.input,
            Value::ModelArtifactInputKind(row.input),
        ),
        (dialog.stable_field_id, Value::String(path)),
        (
            dialog.key_fields.classlayoutpath,
            Value::String(String::new()),
        ),
    ];
    if workflow == FeatureId::Train {
        let [source, input, artifact, class_layout] = fields;
        settings.edit_fields(
            crate::view::settings::EditCadence::Immediate,
            [
                source,
                input,
                artifact,
                class_layout,
                (
                    crate::generated::constraint_workflowstrainrequestfromscratch().stable_field_id,
                    Value::Bool(false),
                ),
                (
                    crate::generated::constraint_workflowstrainrequestencoderweightspath()
                        .stable_field_id,
                    Value::String(String::new()),
                ),
                (
                    crate::generated::constraint_workflowstrainrequestresumepath().stable_field_id,
                    Value::String(String::new()),
                ),
            ],
        )
    } else if workflow == FeatureId::Live && row.input != ModelArtifactInputKind::Weights {
        let [source, input, artifact, class_layout] = fields;
        settings.edit_fields(
            crate::view::settings::EditCadence::Immediate,
            [
                source,
                input,
                artifact,
                class_layout,
                (
                    crate::generated::constraint_workflowsliverequestdeployment().stable_field_id,
                    Value::Bool(false),
                ),
            ],
        )
    } else {
        settings.edit_fields(crate::view::settings::EditCadence::Immediate, fields)
    }
}

const fn supported_workflow(workflow: FeatureId) -> bool {
    matches!(
        workflow,
        FeatureId::Train
            | FeatureId::Validate
            | FeatureId::Predict
            | FeatureId::Export
            | FeatureId::Live
    )
}

fn artifact_row(
    workflow: FeatureId,
    path: &str,
) -> Result<&'static crate::generated::ModelSelectionCompatibility, String> {
    compatibility(workflow)
        .find(|row| {
            row.customallowed
                && row.dialogpattern.split_whitespace().any(|pattern| {
                    pattern.strip_prefix('*').is_some_and(|suffix| {
                        path.get(path.len().saturating_sub(suffix.len())..)
                            .is_some_and(|ending| ending.eq_ignore_ascii_case(suffix))
                    })
                })
        })
        .ok_or_else(|| "The selected file extension is not supported by this workflow.".to_owned())
}

fn dialog_for_row(
    row: &crate::generated::ModelSelectionCompatibility,
) -> Result<&'static crate::generated::ModelArtifactDialogFact, String> {
    crate::generated::MODEL_ARTIFACT_DIALOGS
        .iter()
        .find(|dialog| {
            dialog.target.workflow == row.workflow
                && dialog.target.input == row.input
                && dialog.field_path == row.artifactfieldpath
        })
        .ok_or_else(|| "Generated model artifact dialog is unavailable.".to_owned())
}

pub const fn stable_id(workflow: FeatureId) -> &'static str {
    match workflow {
        FeatureId::Train => "train.card.model",
        FeatureId::Validate => "validate.card.model",
        FeatureId::Predict => "predict.card.model",
        FeatureId::Export => "export.card.model",
        FeatureId::Live => "live.card.model",
        FeatureId::Annotate | FeatureId::Explore => "workflow.card.model",
    }
}

pub const fn progress_id(workflow: FeatureId) -> &'static str {
    match workflow {
        FeatureId::Train => "train.card.model.progress",
        FeatureId::Validate => "validate.card.model.progress",
        FeatureId::Predict => "predict.card.model.progress",
        FeatureId::Export => "export.card.model.progress",
        FeatureId::Live => "live.card.model.progress",
        FeatureId::Annotate | FeatureId::Explore => "workflow.card.model.progress",
    }
}

pub const fn artifact_id(workflow: FeatureId) -> &'static str {
    match workflow {
        FeatureId::Train => "train.card.model.artifact",
        FeatureId::Validate => "validate.card.model.artifact",
        FeatureId::Predict => "predict.card.model.artifact",
        FeatureId::Export => "export.card.model.artifact",
        FeatureId::Live => "live.card.model.artifact",
        FeatureId::Annotate | FeatureId::Explore => "workflow.card.model.artifact",
    }
}

fn selector_id(
    workflow: FeatureId,
    train: &'static str,
    validate: &'static str,
    predict: &'static str,
    export: &'static str,
    live: &'static str,
) -> &'static str {
    match workflow {
        FeatureId::Train => train,
        FeatureId::Validate => validate,
        FeatureId::Predict => predict,
        FeatureId::Export => export,
        FeatureId::Live => live,
        _ => unreachable!("model selector requires a model workflow"),
    }
}

pub const TRAIN_SELECTOR_ID: &str = "train.model.selector";
pub const TRAIN_PRESETS_ID: &str = "train.model.presets";
pub const TRAIN_DIVIDER_ID: &str = "train.model.divider";
pub const TRAIN_CUSTOM_ID: &str = "train.model.custom_weights";
pub const TRAIN_STATUS_ID: &str = "train.model.status";
pub const TRAIN_ACTION_ID: &str = "train.model.action";

fn selector_container_id(workflow: FeatureId) -> &'static str {
    selector_id(
        workflow,
        TRAIN_SELECTOR_ID,
        "validate.model.selector",
        "predict.model.selector",
        "export.model.selector",
        "live.model.selector",
    )
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum StatusTone {
    Neutral,
    Ready,
    Active,
}

pub(crate) struct StatusPresentation {
    pub label: String,
    pub detail: String,
    pub tone: StatusTone,
}

pub(crate) fn status_presentation(state: Option<&ModelUiState>) -> StatusPresentation {
    let Some(state) = state else {
        return StatusPresentation {
            label: "Model state unavailable".to_owned(),
            detail: String::new(),
            tone: StatusTone::Neutral,
        };
    };
    if state.active {
        return StatusPresentation {
            label: "Preparing".to_owned(),
            detail: state.progress.activity.clone(),
            tone: StatusTone::Active,
        };
    }
    let (label, tone) = match state.terminal.outcome {
        crate::generated::ModelSelectionOutcome::Idle => ("Not prepared", StatusTone::Neutral),
        crate::generated::ModelSelectionOutcome::Accepted => ("Ready", StatusTone::Ready),
        crate::generated::ModelSelectionOutcome::Rejected => ("Not prepared", StatusTone::Neutral),
        crate::generated::ModelSelectionOutcome::CancellationRequested => {
            ("Stopping", StatusTone::Active)
        }
        crate::generated::ModelSelectionOutcome::Cancelled => ("Cancelled", StatusTone::Neutral),
    };
    StatusPresentation {
        label: label.to_owned(),
        detail: if state.terminal.outcome == crate::generated::ModelSelectionOutcome::Accepted
            && !state.selection.key.fromscratch
        {
            let layout = &state.selection.classlayout;
            let meaning = match layout.domain {
                crate::generated::ClassReferenceDomain::Foreground => {
                    format!("{} foreground classes", layout.foregroundcount)
                }
                crate::generated::ClassReferenceDomain::RawOutputSlot => {
                    "Raw output slots; class identity unresolved".to_owned()
                }
            };
            let precision =
                if state.selection.key.input == crate::generated::ModelArtifactInputKind::Weights {
                    String::new()
                } else {
                    format!(
                        " · {}",
                        crate::view::shared::deployment::provenance(
                            state.selection.deployment.as_ref()
                        )
                    )
                };
            format!(
                "{meaning} · {} outputs · {} background · {} unused · {:?}{precision}",
                layout.outputcount,
                layout.backgroundcount,
                layout.unusedcount,
                layout.provenance.origin
            )
        } else if state.terminal.outcome == crate::generated::ModelSelectionOutcome::Rejected {
            String::new()
        } else {
            state.terminal.detail.clone()
        },
        tone,
    }
}

pub(crate) const fn card_title(workflow: FeatureId) -> &'static str {
    if matches!(workflow, FeatureId::Live) {
        "Pretrained model"
    } else if supported_workflow(workflow) {
        "RF-DETR Weights"
    } else {
        "RF-DETR Model"
    }
}

pub(crate) fn encoder_lineage<'a, M: Clone + 'a>(
    provenance: &crate::generated::EncoderPretrainingProvenance,
) -> Element<'a, M> {
    column![
        text(format!("Base encoder: {}", provenance.assetid)).size(12),
        status_text(format!("SHA-256 {}", provenance.sha256)).size(12),
        status_text(format!(
            "Revision {} · adaptation {}",
            provenance.sourcerevision, provenance.adaptationrevision
        ))
        .size(12)
    ]
    .spacing(4)
    .into()
}

fn status<'a>(state: Option<&ModelUiState>, workflow: FeatureId) -> Element<'a, Message> {
    let mut status = status_presentation(state);
    if supported_workflow(workflow) && status.tone == StatusTone::Ready {
        status.detail.clear();
    }
    let label = match status.tone {
        StatusTone::Neutral => status_text(status.label).style(crate::fluent_theme::text_secondary),
        StatusTone::Ready => status_text(status.label).style(crate::fluent_theme::text_success),
        StatusTone::Active => status_text(status.label).style(crate::fluent_theme::text_warning),
    };
    let mut content = if status.detail.is_empty() {
        column![row![text("Status:"), label].spacing(5)]
    } else {
        column![
            row![text("Status:"), label].spacing(5),
            status_text(status.detail).size(12)
        ]
        .spacing(4)
    };
    if let Some(provenance) = state
        .filter(|value| {
            !value.active
                && value.terminal.outcome == crate::generated::ModelSelectionOutcome::Accepted
        })
        .and_then(|value| value.selection.encoderpretraining.as_ref())
    {
        content = content.push(encoder_lineage(provenance));
    }
    let content = container(content)
        .id(selector_id(
            workflow,
            TRAIN_STATUS_ID,
            "validate.model.status",
            "predict.model.status",
            "export.model.status",
            "live.model.status",
        ))
        .width(Fill);
    content.into()
}

fn pending_artifact_selection<'a>(
    file_dialog: Option<&'a crate::generated::FileDialogSnapshot>,
    target: &crate::generated::ModelArtifactTarget,
    applied_dialog_generation: u64,
) -> Option<(&'a str, u64)> {
    let dialog = file_dialog.filter(|dialog| {
        !dialog.active
            && !dialog.cancellationrequested
            && dialog.generation > applied_dialog_generation
            && matches!(
                &dialog.target,
                crate::generated::FileDialogTarget::ModelArtifactTarget(current)
                    if current == target
            )
    })?;
    let selection = dialog.selection.as_ref()?;
    if selection.target != dialog.target {
        return None;
    }
    let crate::generated::FileDialogCancelledOrFileDialogSelectedVariant::FileDialogSelected(
        selected,
    ) = &selection.result
    else {
        return None;
    };
    Some((selected.path.as_str(), dialog.generation))
}

pub(crate) const fn chooser_id(workflow: FeatureId) -> &'static str {
    match workflow {
        FeatureId::Train => "train.model.choose",
        FeatureId::Validate => "validate.model.choose",
        FeatureId::Predict => "predict.model.choose",
        FeatureId::Export => "export.model.choose",
        FeatureId::Live => "live.model.choose",
        _ => unreachable!(),
    }
}

pub(crate) fn focus_chooser<M>(workflow: FeatureId) -> iced::Task<M> {
    use iced::advanced::widget::{Id, Operation, operation};

    struct RestoreChooser {
        selector: Id,
        chooser: Id,
        skip_selector: bool,
        outside_focused: bool,
    }
    impl Operation for RestoreChooser {
        fn container(&mut self, id: Option<&Id>, _: iced::Rectangle) {
            self.skip_selector = id == Some(&self.selector);
        }

        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation)) {
            if !std::mem::take(&mut self.skip_selector) && !self.outside_focused {
                visit(self);
            }
        }

        fn focusable(
            &mut self,
            _: Option<&Id>,
            _: iced::Rectangle,
            state: &mut dyn operation::Focusable,
        ) {
            self.outside_focused |= state.is_focused();
        }

        fn finish(&self) -> operation::Outcome<()> {
            // A retained control can take focus later in the same input batch.
            if self.outside_focused {
                return operation::Outcome::None;
            }
            operation::Outcome::Chain(Box::new(operation::scope(
                self.selector.clone(),
                operation::focusable::focus(self.chooser.clone()),
            )))
        }
    }

    iced_runtime::task::effect(iced_runtime::Action::widget(RestoreChooser {
        selector: selector_container_id(workflow).into(),
        chooser: chooser_id(workflow).into(),
        skip_selector: false,
        outside_focused: false,
    }))
}

pub(crate) fn preset_id(
    workflow: FeatureId,
    preset: &crate::generated::PresetCatalogEntry,
) -> String {
    format!("{}.preset.{}", chooser_id(workflow), preset.presetname)
}

fn task_label(task: crate::generated::ModelTask) -> &'static str {
    use crate::generated::ModelTask;
    match task {
        ModelTask::Detection => "Detection",
        ModelTask::Segmentation => "Segmentation",
        ModelTask::Keypoints => "Keypoints",
    }
}

fn preset_catalog<'a>(state: &State<'_>) -> Element<'a, Message> {
    let workflow = state.workflow;
    let mut groups = column![].spacing(crate::fluent_theme::CONTROL_GAP);
    for &task in crate::generated::MODEL_TASK_VALUES {
        let mut entries = crate::generated::RFDETR_PRESET_CATALOG
            .iter()
            .enumerate()
            .filter(|(_, entry)| entry.task == task)
            .peekable();
        if entries.peek().is_none() {
            continue;
        }
        let choices = entries.map(|(index, entry)| {
            let selected = state.source == ModelSelectionSource::Canonical
                && state.preset.as_deref() == Some(entry.presetname.as_ref());
            controls::selected_cell(
                preset_id(workflow, entry),
                text(entry.displayname.as_ref()),
                selected,
                state
                    .settings_enabled
                    .then_some(Message::PresetSelected(index)),
            )
            .into()
        });
        groups = groups.push(crate::view::shared::card_section(
            task_label(task),
            crate::view::shared::CardHeading::H3,
            controls::grid(154.0, 2).extend(choices),
        ));
    }
    let id = selector_id(
        workflow,
        TRAIN_PRESETS_ID,
        "validate.model.presets",
        "predict.model.presets",
        "export.model.presets",
        "live.model.presets",
    );
    iced::widget::scrollable(groups.padding(iced::Padding {
        right: 12.0,
        ..iced::Padding::ZERO
    }))
    .id(id)
    .height(Fill)
    .width(Fill)
    .into()
}

fn shared_selector<'a>(state: &State<'_>, open: bool) -> Element<'a, Message> {
    let workflow = state.workflow;
    let selected = crate::generated::RFDETR_PRESET_CATALOG
        .iter()
        .find(|entry| state.preset.as_deref() == Some(entry.presetname.as_ref()));
    let canonical = state.source == ModelSelectionSource::Canonical;
    let name = if canonical {
        selected
            .map(|entry| entry.displayname.as_ref())
            .or(state.preset.as_deref())
            .unwrap_or("Model settings unavailable")
    } else if state.artifact.is_empty() {
        "No custom model selected"
    } else {
        std::path::Path::new(&state.artifact)
            .file_name()
            .and_then(|name| name.to_str())
            .unwrap_or(&state.artifact)
    };
    let summary = state.task_summary(selected);
    let chooser_label = if open {
        "Hide presets"
    } else {
        "Choose preset"
    };
    let chooser = controls::disclosure_button(
        chooser_id(workflow),
        chooser_label,
        open,
        Message::TogglePresets,
    )
    .width(Fill);
    let chooser = crate::view::shared::tooltip::passive(
        chooser,
        text(format!("{chooser_label} · {name}"))
            .wrapping(iced::widget::text::Wrapping::WordOrGlyph),
    )
    .show_on_focus();
    let actions = controls::grid(110.0, 2).push(chooser).push(
        controls::action_cell(
            if workflow == FeatureId::Live {
                "Artifact…"
            } else {
                "Weights…"
            },
            state.settings_enabled.then_some(Message::BrowseRequested),
        )
        .id(selector_id(
            workflow,
            TRAIN_CUSTOM_ID,
            "validate.model.custom_weights",
            "predict.model.custom_weights",
            "export.model.custom_weights",
            "live.model.custom_weights",
        )),
    );
    let artifact: Element<'_, Message> = if state.source == ModelSelectionSource::Custom {
        status_text(if state.artifact.is_empty() {
            "No custom model selected".to_owned()
        } else {
            state.artifact.clone()
        })
        .size(12)
        .into()
    } else {
        space::vertical().height(0).into()
    };
    let artifact = crate::view::shared::disclosure(
        artifact_id(state.workflow),
        state.source == ModelSelectionSource::Custom,
        artifact,
    )
    .animate_resize();
    let summary = column![status_text(name.to_owned())]
        .push((!summary.is_empty()).then(|| {
            text(summary)
                .size(crate::fluent_theme::SECONDARY_TEXT_SIZE)
                .style(crate::fluent_theme::text_secondary)
        }))
        .push(artifact)
        .spacing(super::FIELD_SPACING);
    // Measure the current card once. Its chooser uses precisely the same area,
    // so a long catalog cannot move the workflow's execution controls.
    let base = crate::view::modal::layer(
        !open,
        container(summary)
            .width(Fill)
            .center_y(iced::Length::Shrink.min(80.0)),
    );
    let mut region = iced::widget::stack![base];
    if open {
        region = region.push(
            container(preset_catalog(state))
                .width(Fill)
                .height(Fill)
                .style(|theme: &crate::fluent_theme::Theme| {
                    iced::widget::container::background(theme.tokens().neutral_background1)
                }),
        );
    }
    let selector = column![
        region,
        crate::view::shared::card_section_divider().id(selector_id(
            workflow,
            TRAIN_DIVIDER_ID,
            "validate.model.divider",
            "predict.model.divider",
            "export.model.divider",
            "live.model.divider",
        )),
        actions,
    ]
    .spacing(super::FIELD_SPACING);
    let selector = crate::view::modal::layer(true, selector).on_key_press(move |key, focused| {
        (open && key == iced::keyboard::key::Named::Escape && focused().is_some())
            .then_some(Message::DismissPresets)
    });
    crate::view::shared::identified(selector_container_id(workflow), selector)
}

fn view_with<'a, M: Clone + 'a>(
    state: State<'a>,
    presets_open: bool,
    content: Option<Element<'a, M>>,
    map: fn(Message) -> M,
) -> Element<'a, M> {
    let card_id = stable_id(state.workflow);
    let progress: Element<'_, Message> = state.model.map_or_else(
        || status_text("Model state unavailable").size(12).into(),
        |model| {
            let progress = if !model.active
                && model.terminal.outcome == crate::generated::ModelSelectionOutcome::Accepted
            {
                crate::view::workflow::progress::Presentation::Hidden
            } else {
                crate::view::workflow::progress::model_presentation(Some(model))
            };
            crate::view::workflow::progress::presentation(progress)
        },
    );
    let action = if state.model.is_some_and(|model| model.active) {
        controls::action_cell("Stop", state.stop_enabled.then_some(Message::StopRequested))
    } else {
        controls::action_cell(
            "Prepare model",
            state.prepare_enabled.then_some(Message::PrepareRequested),
        )
        .style(crate::fluent_theme::button_primary)
    };
    let title = card_title(state.workflow);
    let body: Element<'a, Message> = if supported_workflow(state.workflow) {
        let selector = shared_selector(&state, presets_open);
        let details = column![selector];
        let details = if state.workflow == FeatureId::Live {
            details
        } else {
            details
                .push(status(state.model, state.workflow))
                .push(
                    container(progress)
                        .id(progress_id(state.workflow))
                        .padding(iced::Padding {
                            bottom: 1.0,
                            ..iced::Padding::ZERO
                        })
                        .width(Fill),
                )
                .push(action.id(selector_id(
                    state.workflow,
                    TRAIN_ACTION_ID,
                    "validate.model.action",
                    "predict.model.action",
                    "export.model.action",
                    "live.model.action",
                )))
        }
        .spacing(super::FIELD_SPACING);
        details.into()
    } else {
        status_text("Model workflow unavailable").into()
    };
    let mut body = column![body.map(map)].spacing(super::FIELD_SPACING);
    if let Some(content) = content {
        body = body.push(content);
    }
    crate::view::shared::identified(card_id, crate::view::shared::card(title, "", body))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view::settings::installed_settings_model;
    use crate::view_model::test_support::selected_model_dialog;

    #[test]
    fn unsupported_workflows_construct_the_unavailable_card() {
        let settings = installed_settings_model();
        for workflow in [FeatureId::Annotate, FeatureId::Explore] {
            let component = Component::new(workflow);
            let mut card = component.view(State::from_settings(
                workflow,
                settings.draft.as_ref(),
                None,
                true,
                false,
                false,
            ));
            let mut tree = iced::advanced::widget::Tree::new(&card);
            tree.diff(&mut card);
            assert!(!tree.children.is_empty());
        }
    }

    #[test]
    fn train_and_validate_have_the_same_common_selector_widget_shape() {
        fn shape(tree: &iced::advanced::widget::Tree, result: &mut Vec<usize>) {
            result.push(tree.children.len());
            for child in &tree.children {
                shape(child, result);
            }
        }
        let widget_shape = |workflow| {
            let settings = installed_settings_model();
            let state =
                State::from_settings(workflow, settings.draft.as_ref(), None, true, false, false);
            let mut card = shared_selector(&state, true);
            let mut tree = iced::advanced::widget::Tree::new(&card);
            tree.diff(&mut card);
            assert!(!tree.children.is_empty());
            let mut result = Vec::new();
            shape(&tree, &mut result);
            result
        };
        assert_eq!(
            widget_shape(FeatureId::Train),
            widget_shape(FeatureId::Validate)
        );
        assert_eq!(
            widget_shape(FeatureId::Train),
            widget_shape(FeatureId::Predict)
        );
        assert_eq!(
            widget_shape(FeatureId::Train),
            widget_shape(FeatureId::Export)
        );
        let workflows = [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
            FeatureId::Live,
        ];
        for (index, workflow) in workflows.iter().enumerate() {
            for other in &workflows[index + 1..] {
                assert_ne!(stable_id(*workflow), stable_id(*other));
                assert_ne!(artifact_id(*workflow), artifact_id(*other));
                assert_ne!(progress_id(*workflow), progress_id(*other));
                assert_ne!(
                    selector_container_id(*workflow),
                    selector_container_id(*other)
                );
            }
        }
    }

    #[test]
    fn only_open_preset_choices_participate_in_keyboard_traversal_and_rebase_preserves_the_choice()
    {
        use iced::advanced::{Layout, layout, renderer::Headless, widget};
        use iced::{Rectangle, Size};

        #[derive(Default)]
        struct Available(Vec<String>);
        impl widget::Operation for Available {
            fn focusable(
                &mut self,
                id: Option<&widget::Id>,
                _: Rectangle,
                _: &mut dyn widget::operation::Focusable,
            ) {
                if let Some(id) = id {
                    self.0.push(id.to_string());
                }
            }
            fn traverse(&mut self, f: &mut dyn FnMut(&mut dyn widget::Operation)) {
                f(self);
            }
        }
        let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("model chooser requires the container renderer");
        let model = crate::view_model::test_support::bootstrapped();
        let mut settings = installed_settings_model();
        let saved = settings.draft.clone();
        let mut card = Component::new(FeatureId::Train);
        let inventory =
            |card: &Component, settings: &crate::view::settings::SettingsModel, enabled| {
                let state = State::from_settings(
                    FeatureId::Train,
                    settings.draft.as_ref(),
                    None,
                    enabled,
                    false,
                    false,
                );
                let mut element = card.view(state);
                let mut tree = widget::Tree::new(&element);
                tree.diff(&mut element);
                let layout = element.as_widget_mut().layout(
                    &mut tree,
                    &renderer,
                    &layout::Limits::new(Size::ZERO, Size::new(245.0, 1600.0)),
                );
                let mut controls = Available::default();
                element.as_widget_mut().operate(
                    &mut tree,
                    Layout::new(&layout),
                    &renderer,
                    &mut controls,
                );
                controls.0
            };
        let choices: Vec<_> = crate::generated::RFDETR_PRESET_CATALOG
            .iter()
            .map(|entry| preset_id(FeatureId::Train, entry))
            .collect();
        let collapsed = inventory(&card, &settings, true);
        assert!(
            collapsed
                .iter()
                .any(|id| id == chooser_id(FeatureId::Train))
        );
        assert!(collapsed.iter().any(|id| id == TRAIN_CUSTOM_ID));
        assert!(choices.iter().all(|id| !collapsed.contains(id)));
        assert!(
            card.update(Message::TogglePresets, None, &mut settings)
                .unwrap()
                .is_none()
        );
        card.rebase(&model, FeatureId::Train);
        let opened = inventory(&card, &settings, true);
        assert!(choices.iter().all(|id| opened.contains(id)));
        let busy = inventory(&card, &settings, false);
        assert!(choices.iter().all(|id| !busy.contains(id)));
        assert!(!busy.iter().any(|id| id == TRAIN_CUSTOM_ID));
        assert!(
            card.update(Message::TogglePresets, None, &mut settings)
                .unwrap()
                .is_none()
        );
        assert_eq!(inventory(&card, &settings, true), collapsed);
        assert_eq!(settings.draft, saved);
        assert!(!settings.has_local_edits());
    }

    #[test]
    fn component_admits_only_its_current_settled_selection() {
        for workflow in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
        ] {
            let mut settings = installed_settings_model();
            let mut component = Component::new(workflow);
            let path = "/tmp/model.pt";
            let dialog = selected_model_dialog(settings.draft.as_ref().unwrap(), workflow, path, 7);
            let select = || Message::ArtifactSelected {
                path: path.into(),
                generation: 7,
            };
            let before = settings.draft.clone();
            let queued = settings.clone().take_request([true; 3]);
            for (case, invalid) in
                crate::view_model::test_support::inadmissible_model_dialogs(&dialog)
            {
                assert!(
                    component
                        .update(select(), invalid.as_ref(), &mut settings)
                        .is_err(),
                    "{case}"
                );
                assert_eq!(settings.draft, before, "{case}");
                assert_eq!(settings.clone().take_request([true; 3]), queued, "{case}");
                assert_eq!(component.applied_dialog_generation, 0, "{case}");
            }
            // Unavailable settings must leave the selection available for retry.
            settings.draft = None;
            assert!(
                component
                    .update(select(), Some(&dialog), &mut settings)
                    .is_err()
            );
            assert_eq!(component.applied_dialog_generation, 0);
            assert_eq!(settings.clone().take_request([true; 3]), queued);
            settings.draft = before;
            assert!(matches!(
                component
                    .update(select(), Some(&dialog), &mut settings)
                    .unwrap(),
                Some(Outcome::ArtifactSelected(_))
            ));
            let selected = settings.draft.clone();
            let edits = settings.clone().take_request([true; 3]);
            component.rebase(&crate::view_model::ApplicationModel::default(), workflow);
            assert!(
                component
                    .update(select(), Some(&dialog), &mut settings)
                    .is_err()
            );
            assert_eq!(component.applied_dialog_generation, 7);
            assert_eq!(settings.draft, selected);
            assert_eq!(settings.clone().take_request([true; 3]), edits);
        }
    }

    #[test]
    fn only_successful_selection_emits_the_distinct_selection_outcome() {
        for workflow in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
        ] {
            let mut component = Component::new(workflow);
            let mut settings = installed_settings_model();
            for generation in [1, 2] {
                assert!(matches!(
                    component
                        .update(
                            Message::ArtifactSelected {
                                path: "/tmp/same.pt".into(),
                                generation,
                            },
                            Some(&selected_model_dialog(
                                settings.draft.as_ref().unwrap(),
                                component.workflow,
                                "/tmp/same.pt",
                                generation
                            )),
                            &mut settings
                        )
                        .unwrap(),
                    Some(Outcome::ArtifactSelected(_))
                ));
            }
            let before = settings.draft.clone();
            let queued = settings.queued_len();
            assert!(
                component
                    .update(
                        Message::ArtifactSelected {
                            path: "/tmp/invalid.txt".into(),
                            generation: 4,
                        },
                        Some(&selected_model_dialog(
                            settings.draft.as_ref().unwrap(),
                            component.workflow,
                            "/tmp/invalid.txt",
                            4
                        )),
                        &mut settings
                    )
                    .is_err()
            );
            assert_eq!(settings.draft, before);
            assert_eq!(settings.queued_len(), queued);
            assert!(
                component
                    .update(
                        Message::ArtifactSelected {
                            path: "/tmp/stale.pt".into(),
                            generation: 2
                        },
                        Some(&selected_model_dialog(
                            settings.draft.as_ref().unwrap(),
                            component.workflow,
                            "/tmp/stale.pt",
                            2
                        )),
                        &mut settings
                    )
                    .is_err()
            );
            assert_eq!(settings.draft, before);
            assert_eq!(settings.queued_len(), queued);
        }
    }

    #[test]
    fn common_selector_infers_each_native_extension_without_companion_leakage() {
        for workflow in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
        ] {
            assert!(supported_workflow(workflow));
            assert_eq!(card_title(workflow), "RF-DETR Weights");
            let mut component = Component::new(workflow);
            let mut settings = installed_settings_model();
            let mut generation = 0;
            for row in compatibility(workflow).filter(|row| row.customallowed) {
                for pattern in row.dialogpattern.split_whitespace() {
                    generation += 1;
                    let path =
                        format!("/tmp/model{}", pattern.trim_start_matches('*')).to_uppercase();
                    let fields = projection(settings.draft.as_ref().unwrap(), workflow)
                        .unwrap()
                        .fields;
                    crate::generated::apply_settings_field(
                        settings.draft.as_mut().unwrap(),
                        fields.key_fields.classlayoutpath,
                        crate::generated::SettingsFieldValue::String("/old/classes.json".into()),
                    )
                    .unwrap();
                    component
                        .update(
                            Message::ArtifactSelected {
                                path: path.clone(),
                                generation,
                            },
                            Some(&selected_model_dialog(
                                settings.draft.as_ref().unwrap(),
                                component.workflow,
                                &path,
                                generation,
                            )),
                            &mut settings,
                        )
                        .unwrap();
                    let selected = projection(settings.draft.as_ref().unwrap(), workflow).unwrap();
                    assert_eq!(selected.selection.key.input, row.input);
                    assert_eq!(selected.selection.artifact, path);
                    assert!(selected.selection.key.classlayoutpath.is_empty());
                }
            }
            let fields = projection(settings.draft.as_ref().unwrap(), workflow)
                .unwrap()
                .fields;
            crate::generated::apply_settings_field(
                settings.draft.as_mut().unwrap(),
                fields.key_fields.classlayoutpath,
                crate::generated::SettingsFieldValue::String("/old/classes.json".into()),
            )
            .unwrap();
            assert!(matches!(
                component
                    .update(Message::PresetSelected(0), None, &mut settings)
                    .unwrap(),
                Some(Outcome::SettingsEdited(_))
            ));
            let preset = projection(settings.draft.as_ref().unwrap(), workflow).unwrap();
            assert_eq!(preset.selection.key.source, ModelSelectionSource::Canonical);
            assert!(preset.selection.key.classlayoutpath.is_empty());
            let before = settings.draft.clone();
            assert!(
                component
                    .update(
                        Message::ArtifactSelected {
                            path: "/tmp/model.txt".into(),
                            generation: 2
                        },
                        Some(&selected_model_dialog(
                            settings.draft.as_ref().unwrap(),
                            component.workflow,
                            "/tmp/model.txt",
                            2
                        )),
                        &mut settings
                    )
                    .is_err()
            );
            assert_eq!(settings.draft, before);
        }
        assert!(artifact_row(FeatureId::Train, "/model.onnx").is_err());
        for workflow in [FeatureId::Validate, FeatureId::Predict, FeatureId::Export] {
            assert!(artifact_row(workflow, "/run/session.json").is_err());
        }
        assert_eq!(
            artifact_row(FeatureId::Validate, "/MODEL.ONNX")
                .unwrap()
                .input,
            ModelArtifactInputKind::Onnx
        );
        assert!(supported_workflow(FeatureId::Predict));
        assert!(supported_workflow(FeatureId::Export));
    }

    #[test]
    fn workflow_choices_and_open_ended_progress_are_truthful() {
        assert_eq!(compatibility(FeatureId::Train).count(), 1);
        assert_eq!(compatibility(FeatureId::Export).count(), 2);
        let mut settings = crate::view::settings::SettingsModel::default();
        assert!(matches!(
            Component::new(FeatureId::Train).update(Message::PrepareRequested, None, &mut settings),
            Ok(Some(Outcome::PrepareRequested))
        ));
        assert_eq!(stable_id(FeatureId::Train), "train.card.model");
        assert_eq!(card_title(FeatureId::Train), "RF-DETR Weights");
    }

    #[test]
    fn train_custom_weights_uses_the_existing_typed_dialog_for_atomic_selection() {
        for path in ["/tmp/custom.pth", "/tmp/run/session.json"] {
            let mut settings = installed_settings_model();
            settings
                .draft
                .as_mut()
                .unwrap()
                .workflows
                .train
                .request
                .fromscratch = true;
            settings
                .draft
                .as_mut()
                .unwrap()
                .workflows
                .train
                .request
                .encoderweightspath = "/encoder.pt".into();
            let mut component = Component::new(FeatureId::Train);
            let browse = component
                .update(Message::BrowseRequested, None, &mut settings)
                .unwrap();
            assert!(matches!(
                browse,
                Some(Outcome::BrowseRequested(
                    crate::generated::FileDialogTarget::ModelArtifactTarget(_)
                ))
            ));
            component
                .update(
                    Message::ArtifactSelected {
                        path: path.into(),
                        generation: 1,
                    },
                    Some(&selected_model_dialog(
                        settings.draft.as_ref().unwrap(),
                        component.workflow,
                        path,
                        1,
                    )),
                    &mut settings,
                )
                .unwrap();
            let selected = projection(settings.draft.as_ref().unwrap(), FeatureId::Train).unwrap();
            assert_eq!(selected.selection.key.source, ModelSelectionSource::Custom);
            assert_eq!(
                selected.selection.key.input,
                ModelArtifactInputKind::Weights
            );
            assert_eq!(selected.selection.artifact, path);
            let request = &settings.draft.as_ref().unwrap().workflows.train.request;
            assert!(!request.fromscratch);
            assert!(request.encoderweightspath.is_empty());
            assert!(request.resumepath.is_empty());
        }
    }

    #[test]
    fn typed_model_outcomes_select_semantic_status_tones() {
        let mut model = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .find_map(|fact| match fact.value {
                crate::generated::ApplicationSnapshot::Model(value) => Some(value),
                _ => None,
            })
            .unwrap();
        for (outcome, tone) in [
            (
                crate::generated::ModelSelectionOutcome::Idle,
                StatusTone::Neutral,
            ),
            (
                crate::generated::ModelSelectionOutcome::Accepted,
                StatusTone::Ready,
            ),
            (
                crate::generated::ModelSelectionOutcome::Rejected,
                StatusTone::Neutral,
            ),
            (
                crate::generated::ModelSelectionOutcome::CancellationRequested,
                StatusTone::Active,
            ),
            (
                crate::generated::ModelSelectionOutcome::Cancelled,
                StatusTone::Neutral,
            ),
        ] {
            model.active = false;
            model.terminal.outcome = outcome;
            assert_eq!(status_presentation(Some(&model)).tone, tone);
        }
        model.active = true;
        assert_eq!(status_presentation(Some(&model)).tone, StatusTone::Active);
    }
    #[test]
    fn invalid_artifact_messages_preserve_draft_and_queue_exactly() {
        let configure = |settings: &mut crate::view::settings::SettingsModel,
                         row: &crate::generated::ModelSelectionCompatibility,
                         source| {
            let draft = settings.draft.as_mut().unwrap();
            let fields = projection(draft, row.workflow).unwrap().fields;

            crate::generated::apply_settings_field(
                draft,
                fields.key_fields.input,
                crate::generated::SettingsFieldValue::ModelArtifactInputKind(row.input),
            )
            .unwrap();
            crate::generated::apply_settings_field(
                draft,
                fields.key_fields.source,
                crate::generated::SettingsFieldValue::ModelSelectionSource(source),
            )
            .unwrap();
        };

        let canonical = crate::generated::MODEL_SELECTION_COMPATIBILITY_CATALOG
            .iter()
            .find(|row| row.canonicalallowed)
            .unwrap();
        let mut settings = installed_settings_model();
        configure(&mut settings, canonical, ModelSelectionSource::Canonical);
        if canonical.customallowed {
            Component::new(canonical.workflow)
                .update(
                    Message::ArtifactSelected {
                        path: "/tmp/model.pt".into(),
                        generation: 1,
                    },
                    Some(&selected_model_dialog(
                        settings.draft.as_ref().unwrap(),
                        canonical.workflow,
                        "/tmp/model.pt",
                        1,
                    )),
                    &mut settings,
                )
                .unwrap();
            let selected =
                projection(settings.draft.as_ref().unwrap(), canonical.workflow).unwrap();
            assert_eq!(selected.selection.key.source, ModelSelectionSource::Custom);
            assert_eq!(selected.selection.key.input, canonical.input);
            assert_eq!(selected.selection.artifact, "/tmp/model.pt");
        } else {
            let before = settings.draft.clone();
            let queued = settings.queued_len();
            assert!(
                Component::new(canonical.workflow)
                    .update(
                        Message::ArtifactSelected {
                            path: "/tmp/model".into(),
                            generation: 1,
                        },
                        Some(&selected_model_dialog(
                            settings.draft.as_ref().unwrap(),
                            canonical.workflow,
                            "/tmp/model",
                            1
                        )),
                        &mut settings,
                    )
                    .is_err()
            );
            assert_eq!(settings.draft, before);
            assert_eq!(settings.queued_len(), queued);
        }

        let custom = crate::generated::MODEL_SELECTION_COMPATIBILITY_CATALOG
            .iter()
            .find(|row| row.customallowed && row.workflow != FeatureId::Train)
            .unwrap();
        let mut settings = installed_settings_model();
        configure(&mut settings, custom, ModelSelectionSource::Custom);
        let input_field_id = projection(settings.draft.as_ref().unwrap(), custom.workflow)
            .unwrap()
            .fields
            .key_fields
            .input;
        crate::generated::apply_settings_field(
            settings.draft.as_mut().unwrap(),
            input_field_id,
            crate::generated::SettingsFieldValue::ModelArtifactInputKind(
                ModelArtifactInputKind::None,
            ),
        )
        .unwrap();
        let before = settings.draft.clone();
        let queued = settings.queued_len();
        assert!(
            Component::new(custom.workflow)
                .update(
                    Message::ArtifactSelected {
                        path: "/tmp/model".into(),
                        generation: 1,
                    },
                    Some(&selected_model_dialog(
                        settings.draft.as_ref().unwrap(),
                        custom.workflow,
                        "/tmp/model",
                        1
                    )),
                    &mut settings,
                )
                .is_err()
        );
        assert_eq!(settings.draft, before);
        assert_eq!(settings.queued_len(), queued);

        for unsupported in crate::generated::MODEL_SELECTION_COMPATIBILITY_CATALOG
            .iter()
            .filter(|row| !row.customallowed)
        {
            let mut settings = installed_settings_model();
            configure(&mut settings, unsupported, ModelSelectionSource::Custom);
            let before = settings.draft.clone();
            let queued = settings.queued_len();
            assert!(
                Component::new(unsupported.workflow)
                    .update(
                        Message::ArtifactSelected {
                            path: "/tmp/model".into(),
                            generation: 1,
                        },
                        Some(&selected_model_dialog(
                            settings.draft.as_ref().unwrap(),
                            unsupported.workflow,
                            "/tmp/model",
                            1
                        )),
                        &mut settings,
                    )
                    .is_err()
            );
            assert_eq!(settings.draft, before);
            assert_eq!(settings.queued_len(), queued);
        }
    }

    #[test]
    fn applied_dialog_generation_survives_settings_rebase_and_admits_newer_selections() {
        let row = crate::generated::MODEL_SELECTION_COMPATIBILITY_CATALOG
            .iter()
            .find(|row| row.workflow == FeatureId::Train && row.customallowed)
            .unwrap();
        let mut settings = installed_settings_model();
        let mut component = Component::new(FeatureId::Train);
        component
            .update(
                Message::ArtifactSelected {
                    path: "/tmp/model.pt".into(),
                    generation: 7,
                },
                Some(&selected_model_dialog(
                    settings.draft.as_ref().unwrap(),
                    component.workflow,
                    "/tmp/model.pt",
                    7,
                )),
                &mut settings,
            )
            .unwrap();
        component.rebase(
            &crate::view_model::ApplicationModel::default(),
            FeatureId::Train,
        );
        assert_eq!(component.applied_dialog_generation, 7);
        let snapshot = |generation, path: &str| {
            selected_model_dialog(
                settings.draft.as_ref().unwrap(),
                FeatureId::Train,
                path,
                generation,
            )
        };
        let settled = snapshot(7, "/tmp/model.pt");
        let target = &dialog_for_row(row).unwrap().target;
        assert!(
            pending_artifact_selection(Some(&settled), target, component.applied_dialog_generation)
                .is_none()
        );
        let newer = snapshot(8, "/tmp/newer-model.pth");
        assert_eq!(
            pending_artifact_selection(Some(&newer), target, component.applied_dialog_generation),
            Some(("/tmp/newer-model.pth", 8))
        );
        assert_eq!(row.input, ModelArtifactInputKind::Weights);
    }
}
