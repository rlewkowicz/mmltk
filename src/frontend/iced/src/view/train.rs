use crate::fluent_theme::Element;
use crate::generated::ProviderOfferIdentity;
use crate::view::settings::{EditSchedule, SettingsModel};
use crate::view::shared::controls::button;
use crate::view::shared::{controls, status_text};
use crate::view_model::ApplicationModel;
use iced::widget::{column, container, text};

mod advanced;
pub(crate) use advanced::RECIPE_OPTIONS_ID;
pub(crate) mod dataset;
pub(crate) mod lanes;
pub mod output;
pub(crate) mod progress;

use crate::view_model::ContinuationMode;

pub(crate) const TRAINING_FIELDS_ID: &str = "train.advanced.training_fields";
pub const FROM_SCRATCH_ID: &str = "train.model.from_scratch";
pub const CONTINUATION_ID: &str = "train.model.continuation";
pub const RESUME_ID: &str = "train.model.resume";
pub const TRANSFER_ID: &str = "train.model.transfer";

pub const DATASET_CARD_ID: &str = "train.card.dataset";
pub const COMPILE_DATASET_ID: &str = "train.compile_dataset";
pub const DATASET_SOURCE_ID: &str = "train.dataset.source";
pub const DATASET_BROWSE_ID: &str = "train.dataset.browse";
pub const COMPILED_DIRECTORY_ID: &str = "train.dataset.compiled_directory";
pub const COMPILE_DIMENSIONS_ID: &str = "train.dataset.compile_dimensions";
pub const COMPILE_RESOLUTION_ID: &str = "train.dataset.resolution";
pub const COMPILE_PROGRESS_ID: &str = "train.compile_dataset.progress";
pub const BENCHMARK_OVERRIDE_ID: &str = "train.dataset.benchmark_override";
pub const BENCHMARK_CUSTOM_ID: &str = "train.dataset.benchmark.custom";
pub const BENCHMARK_COCONUT_ID: &str = "train.dataset.benchmark.coconut";
pub const COCONUT_VALIDATION_ID: &str = "train.dataset.validation.coconut";
pub const STOCK_VALIDATION_ID: &str = "train.dataset.validation.stock";
pub const COCONUT_STOCK_ID: &str = "train.dataset.validation.coconut_stock";
pub const RECOVER_DROPPED_MASKS_ID: &str = "train.dataset.coconut.recover_dropped_masks";
pub const MATCH_FREE_ASSIGNMENT_ID: &str = "train.advanced.assignment.match_free";

#[derive(Debug, Clone)]
pub enum Message {
    Deployment(crate::view::shared::deployment::Message),
    Gpu(crate::view::workflow::gpu::Message),
    FromScratch(bool),
    Continuation(ContinuationMode),
    AspectSelected(crate::generated::WorkspaceAspectRatio),
    StartRequested,
    TrainingStopRequested,
    QueryOffersRequested,
    ClearOffersRequested,
    OfferSelected(ProviderOfferIdentity),
    StartRemoteRequested,
    StopRemoteRequested,
    RetryReconciliationRequested,
    Dataset(dataset::Message),
    Advanced(advanced::Message),
    Model(crate::view::workflow::model_card::Message),
    Metrics(crate::view::metrics::Message),
    Output(output::Message),
}

#[derive(Debug, Clone)]
pub enum Outcome {
    Continuation(ContinuationMode),
    // CLEANUP-IGNORE: Train's outcome begins with domain requests parallel to, but distinct from, raw messages.
    Output(output::Message),
    CompileRequested,
    StartRequested,
    DatasetStopRequested,
    TrainingStopRequested,
    QueryOffersRequested,
    ClearOffersRequested,
    OfferSelected(ProviderOfferIdentity),
    StartRemoteRequested,
    StopRemoteRequested,
    RetryReconciliationRequested,
    DialogRequested(u64),
    SettingsEdited(EditSchedule),
    Model(crate::view::workflow::model_card::Outcome),
}

#[derive(Default)]
pub struct Component {
    compile_options: bool,
    recipe_options: bool,
    model_card: crate::view::workflow::model_card::Component,
    metrics: crate::view::metrics::Component,
}

impl Component {
    pub(crate) fn compile_options_visible(&self) -> bool {
        self.compile_options
    }

    pub fn reset(&mut self, visible: bool) {
        self.model_card = Default::default();
        self.metrics.reset(visible);
    }
    pub(crate) fn chart_view(
        &self,
        chart: crate::view::metrics::Chart,
    ) -> Option<crate::view::metrics::ChartView> {
        self.metrics.chart_view(chart)
    }
    pub fn sync_metrics(&mut self, model: &mut ApplicationModel, visible: bool) {
        if model.connection != crate::view_model::ConnectionState::Connected {
            return;
        }
        self.metrics.rebase(model, visible);
        self.metrics.publish_conditions(&mut model.notices);
    }
    pub fn rebase(&mut self, model: &ApplicationModel) {
        self.model_card
            .rebase(model, crate::generated::FeatureId::Train);
    }
}

fn continuation_controls<'a>(
    model: &'a ApplicationModel,
    train: Option<&crate::generated::TrainViewState>,
    enabled: bool,
) -> Element<'a, Message> {
    let scratch = train.is_some_and(|train| train.request.fromscratch);
    let checkbox = controls::toggle_cell("From scratch", scratch, enabled, Message::FromScratch)
        .id(FROM_SCRATCH_ID);
    let mut initialization = column![checkbox].spacing(crate::view::workflow::FIELD_SPACING);
    if scratch {
        initialization = initialization
            .push(text("Pretrained base encoder; new RF-DETR detector weights.").size(12));
    }
    let enabled = enabled && !scratch;
    let current = train.is_some_and(|train| model.workflow.train_continuation.matches(train));
    let selected = if current {
        model.workflow.train_continuation.mode
    } else {
        ContinuationMode::Transfer
    };
    let resumable = current
        && model
            .workflow
            .train_continuation
            .checkpoint()
            .is_some_and(|checkpoint| checkpoint.resumable);
    let choices = controls::grid(85.0, 2)
        .push(controls::selected_cell(
            TRANSFER_ID,
            "Transfer",
            !scratch && selected == ContinuationMode::Transfer,
            enabled.then_some(Message::Continuation(ContinuationMode::Transfer)),
        ))
        .push(controls::selected_cell(
            RESUME_ID,
            "Resume",
            !scratch && selected == ContinuationMode::Resume,
            (enabled && resumable).then_some(Message::Continuation(ContinuationMode::Resume)),
        ));
    let mut controls = column![choices].spacing(crate::view::workflow::FIELD_SPACING);
    if current {
        match &model.workflow.train_continuation.capability {
            crate::view_model::CheckpointCapability::Pending { .. } => {
                controls = controls.push(status_text("Inspecting checkpoint…").size(12))
            }
            crate::view_model::CheckpointCapability::Ready(checkpoint) if !checkpoint.resumable => {
                controls = controls.push(
                    status_text(if checkpoint.resumeerror.is_empty() {
                        "No complete saved session is available for these weights. Use Transfer."
                    } else {
                        checkpoint.resumeerror.as_str()
                    })
                    .size(12),
                )
            }
            crate::view_model::CheckpointCapability::Ready(checkpoint) => {
                controls = controls.push(
                    status_text(format!(
                        "Resume uses the latest saved session: {}",
                        checkpoint.path
                    ))
                    .size(12),
                );
            }
            _ => {}
        }
    }
    if current
        && let Some(provenance) = model
            .workflow
            .train_continuation
            .checkpoint()
            .and_then(|checkpoint| checkpoint.encoderpretraining.as_ref())
    {
        controls = controls.push(crate::view::workflow::model_card::encoder_lineage(
            provenance,
        ));
    }
    initialization = initialization.push(container(controls).id(CONTINUATION_ID));
    initialization.into()
}

pub(crate) fn offer_identity(offer: &crate::generated::ProviderOffer) -> ProviderOfferIdentity {
    ProviderOfferIdentity {
        offerid: offer.offerid,
    }
}

impl Component {
    pub fn update(
        &mut self,
        model: &mut SettingsModel,
        file_dialog: Option<&crate::generated::FileDialogSnapshot>,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let outcome = match message {
            Message::Gpu(crate::view::workflow::gpu::Message::Ignore) => return Ok(None),
            Message::Gpu(message) => Outcome::SettingsEdited(crate::view::workflow::gpu::update(
                crate::generated::FeatureId::Train,
                model,
                message,
            )?),
            Message::Dataset(dataset::Message::Options) => {
                self.compile_options = !self.compile_options;
                return Ok(None);
            }
            Message::FromScratch(value) => {
                use crate::generated::{
                    ModelArtifactInputKind, ModelSelectionSource, SettingsFieldValue as Value,
                };
                let schedule = model.edit_fields(
                    crate::view::settings::EditCadence::Immediate,
                    [
                        (
                            crate::generated::constraint_workflowstrainrequestfromscratch()
                                .stable_field_id,
                            Value::Bool(value),
                        ),
                        (
                            crate::generated::constraint_workflowstrainmodelsource()
                                .stable_field_id,
                            Value::ModelSelectionSource(ModelSelectionSource::Canonical),
                        ),
                        (
                            crate::generated::constraint_workflowstrainmodelinput().stable_field_id,
                            Value::ModelArtifactInputKind(ModelArtifactInputKind::Weights),
                        ),
                        (
                            crate::generated::constraint_workflowstrainrequestweightspath()
                                .stable_field_id,
                            Value::String(String::new()),
                        ),
                        (
                            crate::generated::constraint_workflowstrainrequestencoderweightspath()
                                .stable_field_id,
                            Value::String(String::new()),
                        ),
                        (
                            crate::generated::constraint_workflowstrainrequestresumepath()
                                .stable_field_id,
                            Value::String(String::new()),
                        ),
                        (
                            crate::generated::constraint_workflowstrainrequestclasslayoutpath()
                                .stable_field_id,
                            Value::String(String::new()),
                        ),
                    ],
                )?;
                Outcome::SettingsEdited(schedule)
            }
            Message::Continuation(mode) => Outcome::Continuation(mode),
            Message::AspectSelected(aspect) => {
                Outcome::SettingsEdited(crate::view::workspace::edit_aspect(model, aspect)?)
            }
            Message::StartRequested => Outcome::StartRequested,
            Message::TrainingStopRequested => Outcome::TrainingStopRequested,
            Message::QueryOffersRequested => Outcome::QueryOffersRequested,
            Message::ClearOffersRequested => Outcome::ClearOffersRequested,
            Message::OfferSelected(identity) => Outcome::OfferSelected(identity),
            Message::StartRemoteRequested => Outcome::StartRemoteRequested,
            Message::StopRemoteRequested => Outcome::StopRemoteRequested,
            Message::RetryReconciliationRequested => Outcome::RetryReconciliationRequested,
            Message::Dataset(message) => match dataset::update(model, message)? {
                dataset::Outcome::Ignored => return Ok(None),
                dataset::Outcome::SettingsEdited(schedule) => Outcome::SettingsEdited(schedule),
                dataset::Outcome::Browse(id) => Outcome::DialogRequested(id),
                dataset::Outcome::Compile => Outcome::CompileRequested,
                dataset::Outcome::Stop => Outcome::DatasetStopRequested,
            },
            Message::Advanced(advanced::Message::RecipeOptions) => {
                self.recipe_options = !self.recipe_options;
                return Ok(None);
            }
            Message::Advanced(message) => {
                let Some(schedule) = advanced::update(model, message)? else {
                    return Ok(None);
                };
                Outcome::SettingsEdited(schedule)
            }
            Message::Deployment(crate::view::shared::deployment::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Deployment(message) => {
                Outcome::SettingsEdited(crate::view::shared::deployment::update(
                    crate::generated::FeatureId::Train,
                    model,
                    message,
                )?)
            }
            Message::Model(message) => {
                let Some(outcome) = self.model_card.update(message, file_dialog, model)? else {
                    return Ok(None);
                };
                Outcome::Model(outcome)
            }
            Message::Metrics(message) => {
                self.metrics.update(message);
                return Ok(None);
            }
            Message::Output(message) => Outcome::Output(message),
        };
        Ok(Some(outcome))
    }
}

impl Component {
    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        width: f32,
        body_height: f32,
    ) -> Element<'a, Message> {
        let installed_train = settings
            .draft
            .as_ref()
            .map(|settings| &settings.workflows.train);
        let settings_edit_available = settings.draft.is_some() && model.settings_edit_available();
        let execution_edit_available = settings_edit_available
            && !model.primary_action_active(crate::generated::FeatureId::Train);
        let settings_settled = !settings.has_local_edits();
        let offers = model
            .workflow
            .training
            .as_ref()
            .into_iter()
            .flat_map(|training| training.offers.offers.iter())
            .fold(column![].spacing(6), |column, offer| {
                column.push(
                    button(text(format!(
                        "{} ×{} · ${:.2}/hr · {}",
                        offer.gpuname, offer.gpucount, offer.hourlyprice, offer.location
                    )))
                    .focusable()
                    .id(format!("train.offer.{}", offer.offerid))
                    .on_press_maybe(
                        (settings_settled
                            && model.provider_select_available(&offer_identity(offer)))
                        .then_some(Message::OfferSelected(offer_identity(offer))),
                    ),
                )
            });

        let setup: Element<'a, Message> = column![
            self.model_card.view_with(
                crate::view::workflow::model_card::State::from_settings(
                    crate::generated::FeatureId::Train,
                    settings.draft.as_ref(),
                    model.model_snapshot.as_ref(),
                    execution_edit_available,
                    settings_settled
                        && settings.draft.as_ref().is_some_and(|draft| {
                            model.model_selection_available(
                                draft,
                                crate::generated::FeatureId::Train,
                            )
                        }),
                    model.model_stop_available(),
                ),
                continuation_controls(model, installed_train, execution_edit_available),
                Message::Model
            ),
            dataset::view(installed_train, model, settings_settled,).map(Message::Dataset),
            crate::view::workflow::primary_action(
                crate::generated::FeatureId::Train,
                model.primary_action_active(crate::generated::FeatureId::Train),
                settings
                    .draft
                    .as_ref()
                    .is_some_and(|draft| {
                        model.compute_start_available(draft, crate::generated::FeatureId::Train)
                    })
                    .then_some(Message::StartRequested),
                model
                    .training_stop_available()
                    .then_some(Message::TrainingStopRequested),
            ),
            dataset::options(
                installed_train,
                model,
                settings_edit_available,
                self.compile_options
            )
            .map(Message::Dataset),
        ]
        .spacing(crate::view::workflow::SECTION_SPACING)
        .into();
        let chart_width =
            (crate::view::workflow::Composition::new(crate::generated::FeatureId::Train, width)
                .center_width()
                - 2.0 * crate::view::workflow::CARD_PADDING)
                .max(1.0);
        let aspect = settings.draft.as_ref().map_or(
            crate::generated::WorkspaceAspectRatio::Widescreen,
            |draft| draft.ui.workspaceaspectratio,
        );
        let active_training = model
            .workflow
            .training
            .as_ref()
            .filter(|run| run.local.active);
        // Keep the established body-to-plot allocation, including height-limited
        // portrait aspects. Opening a selector only reflows surrounding controls.
        const DASHBOARD_HEIGHT_RESERVE: f32 = 140.0;
        let available_height = (body_height
            - DASHBOARD_HEIGHT_RESERVE
            - if active_training.is_some() {
                220.0
            } else {
                0.0
            })
        .max(1.0);
        let toolbar_width = chart_width;
        let (chart_width, chart_height) =
            crate::view::aspect_ratio::fit_extent(chart_width, available_height, aspect);
        let mut center = column![
            crate::view::aspect_ratio::selector(
                aspect,
                settings_edit_available,
                Message::AspectSelected
            ),
            self.metrics
                .view(toolbar_width, chart_width, chart_height)
                .map(Message::Metrics),
        ]
        .spacing(crate::view::workflow::SECTION_SPACING)
        .align_x(iced::Center);
        if let Some(run) = active_training {
            center = center.push(progress::view(&run.local, run.metrics.as_ref()));
        }
        let workspace = center.into();
        let editable = execution_edit_available;
        let advanced = crate::view::shared::identified(
            "train.card.advanced",
            iced::widget::keyed_column([(
                settings.recipe_model,
                column![
                    advanced::view(
                        installed_train,
                        settings,
                        editable,
                        model,
                        self.recipe_options
                    )
                    .map(Message::Advanced),
                    crate::view::shared::deployment::view(
                        crate::generated::FeatureId::Train,
                        settings,
                        editable
                    )
                    .map(Message::Deployment)
                ]
                .into(),
            )]),
        );
        let diagnostics = Some(crate::view::shared::identified(
            "train.card.remote",
            crate::view::shared::card(
                "Remote training",
                "",
                column![
                    controls::grid(96.0, 2)
                        .push(
                            controls::action_cell(
                                "Find offers",
                                (settings_settled && model.provider_query_available())
                                    .then_some(Message::QueryOffersRequested)
                            )
                            .id("train.offers.find")
                        )
                        .push(
                            controls::action_cell(
                                "Clear offers",
                                model
                                    .provider_clear_available()
                                    .then_some(Message::ClearOffersRequested)
                            )
                            .id("train.offers.clear")
                        ),
                    offers,
                    controls::grid(96.0, 2)
                        .push(
                            controls::action_cell(
                                "Start remote",
                                (settings_settled && model.remote_start_available())
                                    .then_some(Message::StartRemoteRequested)
                            )
                            .id("train.remote.start")
                        )
                        .push(
                            controls::action_cell(
                                "Stop remote",
                                model
                                    .remote_stop_available()
                                    .then_some(Message::StopRemoteRequested)
                            )
                            .id("train.remote.stop")
                        ),
                    controls::action_cell(
                        "Retry reconciliation",
                        model
                            .remote_retry_available()
                            .then_some(Message::RetryReconciliationRequested)
                    )
                    .id("train.remote.retry_reconciliation"),
                ]
                .spacing(crate::view::workflow::FIELD_SPACING),
            ),
        ));
        crate::view::workflow::Regions::new(
            crate::generated::FeatureId::Train,
            setup,
            workspace,
            advanced,
            diagnostics,
        )
        .with_run_cards(
            model,
            settings,
            output::view(model, settings).map(Message::Output),
            Message::Gpu,
        )
        .render(width)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view::settings::installed_settings_model;

    #[test]
    fn scratch_choice_atomically_clears_detector_resume_and_layout_inputs() {
        let mut settings = installed_settings_model();
        let train = &mut settings.draft.as_mut().unwrap().workflows.train;
        assert!(!train.request.fromscratch);
        train.modelsource = crate::generated::ModelSelectionSource::Custom;
        train.request.weightspath = "/saved/session.json".into();
        train.request.resumepath = train.request.weightspath.clone();
        train.request.classlayoutpath = "/saved/classes.json".into();
        train.request.encoderweightspath = "/stale/base.safetensors".into();
        let preset = train.request.presetname.clone();
        let mut component = Component::default();
        for checked in [true, false] {
            assert!(matches!(
                component.update(&mut settings, None, Message::FromScratch(checked)),
                Ok(Some(Outcome::SettingsEdited(EditSchedule::FlushNow)))
            ));
            let train = &settings.draft.as_ref().unwrap().workflows.train;
            assert_eq!(train.request.fromscratch, checked);
            assert_eq!(
                train.modelsource,
                crate::generated::ModelSelectionSource::Canonical
            );
            assert_eq!(train.request.presetname, preset);
            assert!(
                train.request.weightspath.is_empty()
                    && train.request.resumepath.is_empty()
                    && train.request.classlayoutpath.is_empty()
                    && train.request.encoderweightspath.is_empty()
            );
        }
    }

    #[test]
    fn admitted_training_locks_scratch_choice_atomically() {
        let mut settings = installed_settings_model();
        settings.execution_edit_locked[0] = true;
        let before = settings.draft.clone();
        assert!(
            Component::default()
                .update(&mut settings, None, Message::FromScratch(true))
                .is_err()
        );
        assert_eq!(settings.draft, before);
        assert_eq!(settings.queued_len(), 0);
    }

    #[test]
    fn only_train_installs_continuation_controls_inside_the_weights_card() {
        let model = crate::view_model::test_support::bootstrapped();
        let settings = crate::view::settings::installed_settings_model();
        let state = |feature| {
            crate::view::workflow::model_card::State::from_settings(
                feature,
                settings.draft.as_ref(),
                None,
                true,
                true,
                false,
            )
        };
        let component = crate::view::workflow::model_card::Component::default();
        let mut train = component.view_with(
            state(crate::generated::FeatureId::Train),
            continuation_controls(
                &model,
                settings.draft.as_ref().map(|draft| &draft.workflows.train),
                true,
            ),
            Message::Model,
        );
        let validation = crate::view::workflow::model_card::Component::new(
            crate::generated::FeatureId::Validate,
        );
        let mut validate = validation.view(state(crate::generated::FeatureId::Validate));
        let mut train_tree = iced::advanced::widget::Tree::new(&train);
        let mut validate_tree = iced::advanced::widget::Tree::new(&validate);
        train_tree.diff(&mut train);
        validate_tree.diff(&mut validate);
        let body = |tree: &iced::advanced::widget::Tree| tree.children[1].children.len();
        assert_eq!(body(&train_tree), 2);
        assert_eq!(body(&validate_tree), 1);
        assert_eq!(train_tree.children[1].children[1].children.len(), 2);
    }

    #[test]
    fn train_messages_emit_specific_domain_outcomes() {
        let mut model = installed_settings_model();
        let mut component = Component::default();
        assert!(matches!(
            component.update(
                &mut model,
                None,
                Message::Dataset(dataset::Message::Compile)
            ),
            Ok(Some(Outcome::CompileRequested))
        ));
        assert!(matches!(
            component.update(
                &mut model,
                None,
                Message::Model(crate::view::workflow::model_card::Message::PrepareRequested)
            ),
            Ok(Some(Outcome::Model(
                crate::view::workflow::model_card::Outcome::PrepareRequested
            )))
        ));
        assert!(matches!(
            component.update(&mut model, None, Message::ClearOffersRequested),
            Ok(Some(Outcome::ClearOffersRequested))
        ));
        assert!(matches!(
            component.update(&mut model, None, Message::RetryReconciliationRequested),
            Ok(Some(Outcome::RetryReconciliationRequested))
        ));
    }

    #[test]
    fn generated_model_controls_emit_typed_updates_and_keep_draft_local() {
        let mut model = installed_settings_model();
        let mut component = Component::default();
        let preset = crate::generated::RFDETR_PRESET_CATALOG
            .first()
            .expect("generated preset catalog");
        assert!(matches!(
            component.update(
                &mut model,
                None,
                Message::Model(crate::view::workflow::model_card::Message::PresetSelected(
                    0,
                )),
            ),
            Ok(Some(Outcome::Model(
                crate::view::workflow::model_card::Outcome::SettingsEdited(EditSchedule::Debounce(
                    _
                ))
            )))
        ));
        assert_eq!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .presetname,
            preset.presetname
        );

        let draft = "/tmp/selected-model.safetensors".to_owned();
        let dialog = crate::view_model::test_support::selected_model_dialog(
            model.draft.as_ref().unwrap(),
            crate::generated::FeatureId::Train,
            &draft,
            1,
        );
        component
            .update(
                &mut model,
                Some(&dialog),
                Message::Model(
                    crate::view::workflow::model_card::Message::ArtifactSelected {
                        path: draft.clone(),
                        generation: 1,
                    },
                ),
            )
            .unwrap();
        assert_eq!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .weightspath,
            draft
        );
    }
}
