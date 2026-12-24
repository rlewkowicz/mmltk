use crate::fluent_theme::Element;
use crate::generated::ProviderOfferIdentity;
use crate::message::Message as AppMessage;
use crate::studio::{remote_training, train, train_dataset};
use crate::view::settings::{EditSchedule, SettingsModel};
use crate::view_model::ApplicationModel;

pub(crate) mod advanced;
pub(crate) use advanced::RECIPE_OPTIONS_ID;
pub(crate) mod dataset;
mod lanes;
pub mod output;
pub(crate) mod progress;

use crate::view_model::ContinuationMode;

pub(crate) const TRAINING_FIELDS_ID: &str = "train.advanced.training_fields";
pub const FROM_SCRATCH_ID: &str = "train.model.from_scratch";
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
pub const BENCHMARK_COCO_ID: &str = "train.dataset.benchmark.coco";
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
    Continuation(train::Action),
    AspectSelected(crate::generated::WorkspaceAspectRatio),
    StartRequested,
    TrainingStopRequested,
    Remote(remote_training::Action),
    Dataset(dataset::Action),
    Compilation(train_dataset::Action),
    Advanced(advanced::Action),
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
    Remote(remote_training::Action),
    DialogRequested(u64),
    SettingsEdited(EditSchedule),
}

#[derive(Default)]
pub struct Component {
    scroll: crate::view::workflow::EditorScroll,
    compile_options: bool,
    recipe_options: bool,
    pub(super) model_card: crate::view::workflow::model_card::Component,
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
    pub(crate) fn metrics(&self) -> &crate::view::metrics::Component {
        &self.metrics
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

pub(crate) struct TrainContinuationState<'a> {
    pub(crate) editable: bool,
    pub(crate) scratch: bool,
    pub(crate) transfer: bool,
    pub(crate) resume: bool,
    pub(crate) resuming: bool,
    pub(crate) pending: bool,
    pub(crate) checkpoint: Option<&'a crate::generated::TrainingCheckpointCapability>,
}

impl crate::studio::Page for TrainContinuationState<'_> {
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Train;
}

fn continuation_controls<'a>(
    model: &'a ApplicationModel,
    train: Option<&crate::generated::TrainViewState>,
    enabled: bool,
) -> Element<'a, Message> {
    let scratch = train.is_some_and(|train| train.request.fromscratch);
    let current = Some(&model.workflow.train_continuation)
        .filter(|selection| train.is_some_and(|train| selection.matches(train)));
    let checkpoint = current.and_then(|selection| selection.checkpoint());
    let transfer = enabled && !scratch;
    let facts = TrainContinuationState {
        editable: enabled,
        scratch,
        transfer,
        resume: transfer && checkpoint.is_some_and(|checkpoint| checkpoint.resumable),
        resuming: current.is_some_and(|selection| selection.mode == ContinuationMode::Resume),
        pending: current.is_some_and(|selection| {
            matches!(
                selection.capability,
                crate::view_model::CheckpointCapability::Pending { .. }
            )
        }),
        checkpoint,
    };
    train::view(&train::State::default(), &facts).map(Message::Continuation)
}

pub(crate) struct RemoteTraining<'a> {
    model: &'a ApplicationModel,
    settled: bool,
    pub(crate) has_offers: bool,
    pub(crate) find: bool,
    pub(crate) clear: bool,
    pub(crate) start: bool,
    pub(crate) stop: bool,
    pub(crate) retry: bool,
}

impl crate::studio::Page for RemoteTraining<'_> {
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Train;
}

pub(crate) struct RemoteOffer<'a> {
    pub(crate) offer: &'a crate::generated::ProviderOffer,
    pub(crate) identity: ProviderOfferIdentity,
    pub(crate) available: bool,
}

impl RemoteTraining<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = RemoteOffer<'_>> {
        self.model
            .workflow
            .training
            .iter()
            .flat_map(|training| &training.offers.offers)
            .map(|offer| {
                let identity = offer_identity(offer);
                let available = self.settled && self.model.provider_select_available(&identity);
                RemoteOffer {
                    offer,
                    identity,
                    available,
                }
            })
    }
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
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let outcome = match message {
            Message::Gpu(crate::view::workflow::gpu::Message::Ignore) => return Ok(None),
            Message::Gpu(message) => Outcome::SettingsEdited(crate::view::workflow::gpu::update(
                crate::generated::FeatureId::Train,
                model,
                message,
            )?),
            Message::Dataset(dataset::Action::DataOptions) => {
                self.compile_options = !self.compile_options;
                return Ok(None);
            }
            Message::Continuation(train::Action::ContinuationFromScratch(value)) => {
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
            Message::Continuation(train::Action::ContinuationTransfer) => {
                Outcome::Continuation(ContinuationMode::Transfer)
            }
            Message::Continuation(train::Action::ContinuationResume) => {
                Outcome::Continuation(ContinuationMode::Resume)
            }
            Message::AspectSelected(aspect) => {
                Outcome::SettingsEdited(crate::view::workspace::edit_aspect(model, aspect)?)
            }
            Message::StartRequested => Outcome::StartRequested,
            Message::TrainingStopRequested => Outcome::TrainingStopRequested,
            Message::Remote(action) => Outcome::Remote(action),
            Message::Dataset(message) => match dataset::update(model, message)? {
                dataset::Outcome::Ignored => return Ok(None),
                dataset::Outcome::SettingsEdited(schedule) => Outcome::SettingsEdited(schedule),
                dataset::Outcome::Browse(id) => Outcome::DialogRequested(id),
            },
            Message::Compilation(action) => match action {
                train_dataset::Action::DatasetCompile => Outcome::CompileRequested,
                train_dataset::Action::DatasetStop => Outcome::DatasetStopRequested,
            },
            Message::Advanced(advanced::Action::TrainShowRecipe(open)) => {
                self.recipe_options = open;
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
    ) -> Element<'a, AppMessage> {
        let page = |message| AppMessage::Workspace(crate::view::router::Message::Train(message));
        let installed_train = settings
            .draft
            .as_ref()
            .map(|settings| &settings.workflows.train);
        let settings_edit_available = settings.draft.is_some() && model.settings_edit_available();
        let execution_edit_available = settings_edit_available
            && !model.primary_action_active(crate::generated::FeatureId::Train);
        let settings_settled = !settings.has_local_edits();
        let remote = RemoteTraining {
            model,
            settled: settings_settled,
            has_offers: model
                .workflow
                .training
                .as_ref()
                .is_some_and(|training| !training.offers.offers.is_empty()),
            find: settings_settled && model.provider_query_available(),
            clear: model.provider_clear_available(),
            start: settings_settled && model.remote_start_available(),
            stop: model.remote_stop_available(),
            retry: model.remote_retry_available(),
        };
        let setup = crate::studio::workflow_setup::view(
            self.model_card.view_with(
                self.model_card.state(model, settings),
                continuation_controls(model, installed_train, execution_edit_available).map(page),
            ),
            None,
            dataset::view(installed_train, model, settings_settled)
                .map(Message::Compilation)
                .map(page),
            dataset::options(
                installed_train,
                model,
                settings_edit_available,
                self.compile_options,
            )
            .map(Message::Dataset)
            .map(page),
            advanced::basics(settings, execution_edit_available)
                .map(|fields| fields.map(Message::Advanced).map(page)),
        );
        let chart_width =
            (crate::view::workflow::Composition::new(crate::generated::FeatureId::Train, width)
                .center_width()
                - 2.0 * crate::view::workflow::work_padding())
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
        let charts = self.metrics.view(toolbar_width, chart_width, chart_height);
        let workspace = crate::studio::train_workspace::view(
            crate::view::aspect_ratio::selector(
                aspect,
                settings_edit_available,
                Message::AspectSelected,
            ),
            charts.workspace.map(Message::Metrics),
            active_training
                .and_then(|run| progress::TrainProgress::current(&run.local, run.metrics.as_ref()))
                .map(|facts| facts.view()),
        );
        let editable = execution_edit_available;
        let advanced = crate::studio::train_advanced::view(
            settings.recipe_model,
            advanced::view(settings, editable, model, self.recipe_options).map(Message::Advanced),
            crate::view::shared::deployment::view(
                crate::generated::FeatureId::Train,
                settings,
                editable,
            )
            .map(Message::Deployment),
        );
        let diagnostics = remote_training::view(&remote_training::State::default(), &remote)
            .map(Message::Remote)
            .map(page);
        crate::view::workflow::Run {
            setup,
            workspace,
            advanced,
            output: output::view(model, settings).map(Message::Output),
            summary: Some(charts.inspector.map(Message::Metrics)),
            tools: Some(diagnostics),
            feature: crate::generated::FeatureId::Train,
            start: Message::StartRequested,
            stop: Message::TrainingStopRequested,
            gpu: Message::Gpu,
        }
        .render(model, settings, page, width, &self.scroll)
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
                component.update(
                    &mut settings,
                    Message::Continuation(train::Action::ContinuationFromScratch(checked))
                ),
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
                .update(
                    &mut settings,
                    Message::Continuation(train::Action::ContinuationFromScratch(true))
                )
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
        let train = component.view_with(
            state(crate::generated::FeatureId::Train),
            continuation_controls(
                &model,
                settings.draft.as_ref().map(|draft| &draft.workflows.train),
                true,
            )
            .map(|input| AppMessage::Workspace(crate::view::router::Message::Train(input))),
        );
        let validation = crate::view::workflow::model_card::Component::new(
            crate::generated::FeatureId::Validate,
        );
        let validate = validation.view(state(crate::generated::FeatureId::Validate));
        use iced::advanced::renderer::Headless;
        let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("model card renderer");
        let inspect = |element| {
            crate::gui_inspector::Snapshot::inspect(
                element,
                &renderer,
                iced::Size::new(245.0, 1600.0),
            )
        };
        let train = inspect(train);
        let validate = inspect(validate);
        let train_id =
            crate::view::workflow::model_card::stable_id(crate::generated::FeatureId::Train);
        let validation_id =
            crate::view::workflow::model_card::stable_id(crate::generated::FeatureId::Validate);
        assert!(train.within("train.model.selector", train_id));
        assert!(validate.within("validate.model.selector", validation_id));
        let continuation = "train.model.continuation";
        for id in [FROM_SCRATCH_ID, continuation, TRANSFER_ID, RESUME_ID] {
            assert!(train.within(id, train_id), "missing {id}");
            assert!(!validate.within(id, validation_id), "unexpected {id}");
        }
        assert!(train.within(TRANSFER_ID, continuation));
        assert!(train.within(RESUME_ID, continuation));
        assert!(!train.within(FROM_SCRATCH_ID, continuation));
    }

    #[test]
    fn train_messages_emit_specific_domain_outcomes() {
        let mut model = installed_settings_model();
        let mut component = Component::default();
        assert!(matches!(
            component.update(
                &mut model,
                Message::Compilation(train_dataset::Action::DatasetCompile)
            ),
            Ok(Some(Outcome::CompileRequested))
        ));

        assert!(matches!(
            component.update(
                &mut model,
                Message::Remote(remote_training::Action::RemoteClear)
            ),
            Ok(Some(Outcome::Remote(remote_training::Action::RemoteClear)))
        ));
        assert!(matches!(
            component.update(
                &mut model,
                Message::Remote(remote_training::Action::RemoteRetry)
            ),
            Ok(Some(Outcome::Remote(remote_training::Action::RemoteRetry)))
        ));
    }
}
