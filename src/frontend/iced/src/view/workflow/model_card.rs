use crate::fluent_theme::Element;
use crate::generated::{FeatureId, ModelUiState, model_selection_supported};
use crate::message::Message as AppMessage;
pub use crate::view_model::ModelSelectionState as State;

/// Reuses the compiled Studio model selector and its retained state.
pub(crate) use crate::studio::model_selector;
/// Reuses selector actions as workflow-scoped model selection input.
pub(crate) use crate::studio::model_selector::Action as Message;

/// Maintains one workflow's model card state and dialog application history.
pub struct Component {
    /// Feature receiving selection and preparation requests.
    pub(crate) workflow: FeatureId,
    /// Last applied dialog generation used to reject duplicate or older results.
    pub(crate) applied_dialog_generation: u64,
    /// Retained Studio selector state unmounted when leaving the page.
    pub(crate) site: model_selector::State,
}

impl Default for Component {
    /// Create a model selector initially bound to Train.
    fn default() -> Self {
        Self::new(FeatureId::Train)
    }
}

impl Component {
    /// Create fresh selector state for the supplied workflow with no applied dialog generation.
    pub fn new(workflow: FeatureId) -> Self {
        Self {
            workflow,
            applied_dialog_generation: 0,
            site: model_selector::State::default(),
        }
    }

    /// Rebind the card's workflow while retaining selector state.
    pub fn rebase(&mut self, _model: &crate::view_model::ApplicationModel, workflow: FeatureId) {
        self.workflow = workflow;
    }

    /// Project selection permissions and show checkpoint inspection only for matching Train
    /// settings without active preparation.
    pub(crate) fn state<'a>(
        &self,
        model: &'a crate::view_model::ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
    ) -> State<'a> {
        let workflow = self.workflow;
        let draft = settings.draft.as_ref();
        let preparation = workflow != FeatureId::Live;
        let mut state = State::from_settings(
            workflow,
            draft,
            model.model_snapshot.as_ref().filter(|_| preparation),
            draft.is_some() && model.model_edit_available(workflow),
            preparation
                && !settings.has_local_edits()
                && draft.is_some_and(|draft| model.model_selection_available(draft, workflow)),
            preparation && model.model_stop_available(),
        );
        // A previous weights preparation says nothing about a newly selected
        // session. Show inspection only for the current Train selection.
        let continuation = &model.workflow.train_continuation;
        if workflow == FeatureId::Train
            && !state.model.is_some_and(|model| model.active)
            && draft.is_some_and(|draft| continuation.matches(&draft.workflows.train))
        {
            state.inspection = Some(&continuation.capability);
        }
        state
    }

    /// Render the workflow's model card without extra option controls.
    pub fn view<'a>(&'a self, state: State<'a>) -> Element<'a, AppMessage> {
        self.view_with(state, None)
    }

    /// Render the matching model selector and optional workflow-specific controls.
    pub fn view_with<'a>(
        &'a self,
        state: State<'a>,
        options: impl Into<Option<Element<'a, AppMessage>>>,
    ) -> Element<'a, AppMessage> {
        debug_assert_eq!(self.workflow, state.workflow);
        view_with(state, &self.site, options.into())
    }
}

/// Return the page-specific model card identity or shared fallback.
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

/// Return the corresponding model preparation progress identity.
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

#[cfg(test)]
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

#[cfg(test)]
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

/// Stable container identity for the training model chooser.
pub const TRAIN_SELECTOR_ID: &str = "train.model.selector";
/// Divider identity within the training model selection area.
pub const TRAIN_DIVIDER_ID: &str = "train.model.divider";
/// Control identity for custom training weights.
pub const TRAIN_CUSTOM_ID: &str = "train.model.custom_weights";
/// Status identity for training model preparation or inspection.
pub const TRAIN_STATUS_ID: &str = "train.model.status";
/// Action identity for the training model card.
pub const TRAIN_ACTION_ID: &str = "train.model.action";

#[cfg(test)]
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

/// Indicates the visual emphasis appropriate for model preparation status.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum StatusTone {
    /// Use ordinary styling when no prepared status is confirmed.
    Neutral,
    /// Emphasize an accepted model or resumable session.
    Ready,
    /// Indicate ongoing preparation, inspection or cancellation.
    Active,
}

/// Combines model readiness copy with its visual emphasis.
pub(crate) struct StatusPresentation {
    /// Short preparation or inspection caption.
    pub label: String,
    /// Supplementary progress, class layout or artifact information.
    pub detail: String,
    /// Emphasis associated with this status.
    pub tone: StatusTone,
}

/// Override status for pending or failed inspection, or for a checkpoint supporting resume alone.
pub(crate) fn inspection_status(
    inspection: Option<&crate::view_model::CheckpointCapability>,
) -> Option<StatusPresentation> {
    use crate::view_model::CheckpointCapability;
    let (label, tone) = match inspection? {
        CheckpointCapability::Pending { .. } => ("Inspecting", StatusTone::Active),
        CheckpointCapability::Failed => ("Inspection failed", StatusTone::Neutral),
        CheckpointCapability::Ready(checkpoint)
            if checkpoint.resumable && !checkpoint.transferable =>
        {
            ("Session ready", StatusTone::Ready)
        }
        _ => return None,
    };
    Some(StatusPresentation {
        label: label.into(),
        detail: String::new(),
        tone,
    })
}

/// Describe model preparation and accepted class layout, including provenance for deployed
/// artifacts and suppressing rejection detail.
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

/// Return the chooser identity, panicking for Explore or Annotate.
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

/// Derive a preset control identity from the workflow chooser and canonical preset name.
pub(crate) fn preset_id(
    workflow: FeatureId,
    preset: &crate::generated::PresetCatalogEntry,
) -> String {
    format!("{}.preset.{}", chooser_id(workflow), preset.presetname)
}

/// Mount the selector for supported workflows and route its messages with the originating feature.
fn view_with<'a>(
    state: State<'a>,
    site: &model_selector::State,
    content: Option<Element<'a, AppMessage>>,
) -> Element<'a, AppMessage> {
    let workflow = state.workflow;
    let selector = model_selection_supported(workflow).then(|| {
        model_selector::view(site, &crate::studio::Weights::new(&state))
            .map(move |message| AppMessage::ModelSelection(workflow, message))
    });
    crate::studio::model_frame::view(
        stable_id(workflow).to_owned(),
        workflow,
        selector.is_some(),
        selector,
        content,
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::gui_inspector::Snapshot;
    use crate::test_support::widgets::renderer;
    use crate::view::settings::installed_settings_model;
    use crate::view_model::test_support::{
        accepted_model_for, bootstrapped, encoder_pretraining, expected_lineage,
    };

    fn inspect(card: Element<'_, AppMessage>, renderer: &iced::Renderer) -> Snapshot {
        Snapshot::inspect(card, renderer, iced::Size::new(245.0, 1600.0))
    }

    #[test]
    fn unsupported_workflows_construct_the_unavailable_card() {
        let renderer = renderer();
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
            let display = inspect(card, &renderer);
            assert_eq!(
                display.texts().collect::<Vec<_>>(),
                ["RF-DETR Model", "Model workflow unavailable"],
                "{workflow:?}"
            );
        }
    }

    #[test]
    fn model_preparation_shows_progress_then_the_accepted_encoder_lineage() {
        use crate::generated::{ModelProgressStage, ModelSelectionOutcome};
        let renderer = renderer();
        let card = Component::new(FeatureId::Train);
        let mut app = bootstrapped();
        let mut settings = installed_settings_model();
        let draft = settings.draft.as_mut().unwrap();
        draft.workflows.train.request.fromscratch = true;
        let mut ready = accepted_model_for(&app, draft, card.workflow);
        let check = |app: &crate::view_model::ApplicationModel, expected: &[&str]| {
            let display = inspect(card.view(card.state(app, &settings)), &renderer);
            let preparation = display.texts().skip_while(|text| *text != "Status:");
            assert_eq!(preparation.collect::<Vec<_>>(), expected);
        };

        let mut loading = app.model_snapshot.take().unwrap();
        check(
            &app,
            &[
                "Status:",
                "Model state unavailable",
                "Model state unavailable",
                "Prepare model",
            ],
        );
        loading.active = true;
        loading.progress.stage = ModelProgressStage::Downloading;
        loading.progress.activity = "Fetching encoder".into();
        loading.progress.completed = 3;
        loading.progress.total = 8;
        loading.progress.totalknown = true;
        app.model_snapshot = Some(loading);
        check(
            &app,
            &[
                "Status:",
                "Preparing",
                "Fetching encoder",
                "Downloading",
                "Fetching encoder",
                "3 / 8",
                "Stop",
            ],
        );
        let progress = &mut app.model_snapshot.as_mut().unwrap().progress;
        progress.totalknown = false;
        progress.total = 0;
        progress.activity.clear();
        check(
            &app,
            &["Status:", "Preparing", "Downloading", "3 completed", "Stop"],
        );
        let cancelled = app.model_snapshot.as_mut().unwrap();
        cancelled.active = false;
        cancelled.terminal.outcome = ModelSelectionOutcome::Cancelled;
        cancelled.terminal.detail = "User request".into();
        check(
            &app,
            &[
                "Status:",
                "Cancelled",
                "User request",
                "Cancelled · User request",
                "Prepare model",
            ],
        );

        let lineage = encoder_pretraining();
        let [base, digest, revision] = expected_lineage(&lineage);
        ready.selection.encoderpretraining = Some(lineage);
        app.model_snapshot = Some(ready);
        check(
            &app,
            &[
                "Status:",
                "Ready",
                &base,
                &digest,
                &revision,
                "Prepare model",
            ],
        );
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
            let mut chooser = model_selector::State::default();
            chooser.open = true;
            let mut card = model_selector::view(&chooser, &crate::studio::Weights::new(&state));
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
        let renderer = renderer();
        let model = bootstrapped();
        let settings = installed_settings_model();
        let saved = settings.draft.clone();
        let mut card = Component::new(FeatureId::Train);
        let inventory =
            |card: &Component, settings: &crate::view::settings::SettingsModel, enabled| {
                let state = State::from_settings(
                    card.workflow,
                    settings.draft.as_ref(),
                    None,
                    enabled,
                    false,
                    false,
                );
                let controls = inspect(card.view(state), &renderer);
                assert_eq!(controls.first_text(), Some("Model"));
                controls.focusable_ids()
            };
        for page in [
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Live,
            FeatureId::Export,
        ] {
            inventory(&Component::new(page), &settings, true);
        }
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
        card.site.open = !card.site.open;
        card.rebase(&model, FeatureId::Train);
        let opened = inventory(&card, &settings, true);
        assert!(choices.iter().all(|id| opened.contains(id)));
        let busy = inventory(&card, &settings, false);
        assert!(choices.iter().all(|id| !busy.contains(id)));
        assert!(!busy.iter().any(|id| id == TRAIN_CUSTOM_ID));
        card.site.open = !card.site.open;
        assert_eq!(inventory(&card, &settings, true), collapsed);
        assert_eq!(settings.draft, saved);
        assert!(!settings.has_local_edits());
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
}
