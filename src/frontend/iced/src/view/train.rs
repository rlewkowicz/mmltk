use crate::fluent_theme::Element;
use crate::generated::ProviderOfferIdentity;
use crate::message::Message as AppMessage;
use crate::studio::{remote_training, train, train_dataset};
use crate::view::aspect_ratio;
use crate::view::settings::{EditSchedule, SettingsModel};
use crate::view_model::ApplicationModel;

pub(crate) mod advanced;
/// Presents training data selection and dataset compilation controls.
pub(crate) mod dataset;
mod lanes;
/// Shows run artifacts and manages training output choices.
pub mod output;
pub(crate) mod progress;

use crate::view_model::ContinuationMode;

/// Control group identity for advanced training fields.
pub(crate) const TRAINING_FIELDS_ID: &str = "train.advanced.training_fields";
/// Toggle identity for starting without pretrained weights.
pub const FROM_SCRATCH_ID: &str = "train.model.from_scratch";
/// Control identity for resuming a compatible checkpoint.
pub const RESUME_ID: &str = "train.model.resume";
/// Control identity for transfer learning from selected weights.
pub const TRANSFER_ID: &str = "train.model.transfer";

/// Container ID for the training dataset card.
pub const DATASET_CARD_ID: &str = "train.card.dataset";
/// Action ID for starting dataset compilation.
pub const COMPILE_DATASET_ID: &str = "train.compile_dataset";
/// Field identity for the source dataset directory.
pub const DATASET_SOURCE_ID: &str = "train.dataset.source";
/// Button identity for browsing training data sources.
pub const DATASET_BROWSE_ID: &str = "train.dataset.browse";
/// Field identity for the compiled dataset directory.
pub const COMPILED_DIRECTORY_ID: &str = "train.dataset.compiled_directory";
/// Container ID for compilation dimension choices.
pub const COMPILE_DIMENSIONS_ID: &str = "train.dataset.compile_dimensions";
/// Numeric field identity for the requested dataset resolution.
pub const COMPILE_RESOLUTION_ID: &str = "train.dataset.resolution";
/// Progress target for the dataset compile action.
pub const COMPILE_PROGRESS_ID: &str = "train.compile_dataset.progress";
/// Toggle identity for selecting a built-in benchmark dataset.
pub const BENCHMARK_OVERRIDE_ID: &str = "train.dataset.benchmark_override";
/// Choice identity for the COCO 2017 benchmark.
pub const BENCHMARK_COCO_ID: &str = "train.dataset.benchmark.coco";
/// Choice identity for a COCO mix with optional additional image sources.
pub const BENCHMARK_CUSTOM_ID: &str = "train.dataset.benchmark.custom";
/// Choice identity for the full COCONut dataset.
pub const BENCHMARK_COCONUT_ID: &str = "train.dataset.benchmark.coconut";
/// Validation choice for COCO and Objects365 with COCONut masks.
pub const COCONUT_VALIDATION_ID: &str = "train.dataset.validation.coconut";
/// Validation choice for original COCO validation masks.
pub const STOCK_VALIDATION_ID: &str = "train.dataset.validation.stock";
/// Validation choice for relabeled COCO validation images only.
pub const COCONUT_STOCK_ID: &str = "train.dataset.validation.coconut_stock";
/// Toggle identity for recovering missing COCONut masks.
pub const RECOVER_DROPPED_MASKS_ID: &str = "train.dataset.coconut.recover_dropped_masks";
/// Control group identity for match-free assignment settings.
pub const MATCH_FREE_ASSIGNMENT_ID: &str = "train.advanced.assignment.match_free";

/// Routes configuration, dataset, dashboard and execution interactions within Train.
#[derive(Debug, Clone)]
pub enum Message {
    /// Adjust the devices used for training.
    Gpu(
        /// Training GPU selection or ignored device interaction.
        crate::view::workflow::gpu::Message,
    ),
    /// Choose training initialization and checkpoint behavior.
    Continuation(
        /// Request scratch, transfer or resume initialization.
        train::Action,
    ),
    /// Change the proportions of the metrics workspace.
    AspectSelected(
        /// Requested aspect ratio shared with workspace preferences.
        crate::generated::WorkspaceAspectRatio,
    ),
    /// Ask to begin training with the configured inputs.
    StartRequested,
    /// Ask to stop the current training operation.
    TrainingStopRequested,
    /// Control provider offers or a remote training job.
    Remote(
        /// Typed remote training action forwarded to the application.
        remote_training::Action,
    ),
    /// Edit dataset settings or toggle the compilation options panel.
    Dataset(
        /// Dataset option, path or picker interaction.
        dataset::Action,
    ),
    /// Control compilation or choose the training learning profile.
    Compilation(
        /// Train dataset card action for profiles, compilation or cancellation.
        train_dataset::Action,
    ),
    /// Change training execution, worker or recipe settings.
    Advanced(
        /// Advanced settings interaction routed to the training editor.
        advanced::Action,
    ),
    /// Adjust plots, history sources or chart display.
    Metrics(
        /// Local dashboard input handled by retained metrics.
        crate::view::metrics::Message,
    ),
    /// Interact with training output management.
    Output(
        /// Output location or automatic naming action.
        output::Message,
    ),
}

/// Describes application work remaining after a training interaction.
#[derive(Debug, Clone)]
pub enum Outcome {
    /// Request a change to checkpoint continuation policy.
    Continuation(
        /// Requested transfer or resume mode.
        ContinuationMode,
    ),
    // CLEANUP-IGNORE: Train's outcome begins with domain requests parallel to, but distinct from, raw messages.
    /// Delegate output handling to the application.
    Output(
        /// Training output action awaiting application dispatch.
        output::Message,
    ),
    /// Submit the configured dataset for compilation.
    CompileRequested,
    /// Submit the configured training operation.
    StartRequested,
    /// Request cancellation of active dataset compilation.
    DatasetStopRequested,
    /// Request cancellation of active training.
    TrainingStopRequested,
    /// Dispatch a provider or remote training request.
    Remote(
        /// Remote action selected in the training tools.
        remote_training::Action,
    ),
    /// Open a registered training field picker.
    DialogRequested(
        /// Stable settings field ID for the requested dialog.
        u64,
    ),
    /// Arrange persistence after a successful training settings change.
    SettingsEdited(
        /// Timing for dispatching the accepted training edit.
        EditSchedule,
    ),
}

/// Retains Train panel state, the model selector and metrics.
#[derive(Default)]
pub struct Component {
    /// Persistent scroll positions used by training editor panes.
    scroll: crate::view::workflow::EditorScroll,
    /// Whether the detailed compilation options are expanded.
    compile_options: bool,
    /// Train-scoped model selection state.
    pub(super) model_card: crate::view::workflow::model_card::Component,
    /// Dashboard owner retaining live and saved histories.
    metrics: crate::view::metrics::Component,
}

impl Component {
    /// Report whether the compile settings panel is expanded.
    pub(crate) fn compile_options_visible(&self) -> bool {
        self.compile_options
    }

    /// Recreate model controls and refresh visible metrics without retiring retained histories.
    pub fn reset(&mut self, visible: bool) {
        self.model_card = Default::default();
        self.metrics.reset(visible);
    }
    /// Borrow the dashboard for inspecting chart and run state.
    pub(crate) fn metrics(&self) -> &crate::view::metrics::Component {
        &self.metrics
    }
    /// Reconcile training history and publish conditions only while connected.
    pub fn sync_metrics(&mut self, model: &mut ApplicationModel, visible: bool) {
        if model.connection != crate::view_model::ConnectionState::Connected {
            return;
        }
        self.metrics.rebase(model, visible);
        self.metrics.publish_conditions(&mut model.notices);
    }
    /// Refresh the Train model card against application selection state.
    pub fn rebase(&mut self, model: &ApplicationModel) {
        self.model_card
            .rebase(model, crate::generated::FeatureId::Train);
    }
}

/// Presents training initialization options for the current checkpoint selection.
pub(crate) struct TrainContinuationState<'a> {
    /// Whether execution settings are currently changeable.
    pub(crate) editable: bool,
    /// Whether the draft requests initialization from scratch.
    pub(crate) scratch: bool,
    /// Whether editable nonscratch training allows weight transfer.
    pub(crate) transfer: bool,
    /// Whether editable nonscratch training permits checkpoint continuation.
    pub(crate) resume: bool,
    /// Whether the matching selection currently requests resume.
    pub(crate) resuming: bool,
    /// Whether checkpoint capability inspection is pending for the matching selection.
    pub(crate) pending: bool,
    /// Inspected capability for the current draft's checkpoint, if resolved.
    pub(crate) checkpoint: Option<&'a crate::generated::TrainingCheckpointCapability>,
}

impl crate::studio::Page for TrainContinuationState<'_> {
    /// Bind continuation controls to Train.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Train;
}

/// Render initialization controls using only selection facts matching the current draft.
fn continuation_controls<'a>(
    model: &'a ApplicationModel,
    train: Option<&crate::generated::TrainViewState>,
    enabled: bool,
) -> Element<'a, Message> {
    let scratch = train.is_some_and(|train| train.request.fromscratch);
    let current = Some(&model.workflow.train_continuation)
        .filter(|selection| train.is_some_and(|train| selection.matches(train)));
    let checkpoint = current.and_then(|selection| selection.checkpoint());
    let allowed = |mode| {
        enabled
            && !scratch
            && train.is_some_and(|train| model.workflow.train_continuation.allows(train, mode))
    };
    let facts = TrainContinuationState {
        editable: enabled,
        scratch,
        transfer: allowed(ContinuationMode::Transfer),
        resume: allowed(ContinuationMode::Resume),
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

/// Reports provider offer and remote job actions available in Train.
pub(crate) struct RemoteTraining<'a> {
    /// Borrowed session model supplying current provider offers.
    model: &'a ApplicationModel,
    /// Whether the latest training snapshot contains offers.
    pub(crate) has_offers: bool,
    /// Whether settings have settled and a provider query is permitted.
    pub(crate) find: bool,
    /// Whether provider offers can be cleared.
    pub(crate) clear: bool,
    /// Whether settled settings and remote availability permit a new job.
    pub(crate) start: bool,
    /// Whether the current remote job accepts a stop request.
    pub(crate) stop: bool,
    /// Whether retry is available for remote training.
    pub(crate) retry: bool,
}

impl crate::studio::Page for RemoteTraining<'_> {
    /// Route provider and remote controls through the Train workspace.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Train;
}

/// Combines a provider listing with a typed selection identity.
pub(crate) struct RemoteOffer<'a> {
    /// Offer borrowed from the current training snapshot.
    pub(crate) offer: &'a crate::generated::ProviderOffer,
    /// Native identity attached to the offer action.
    pub(crate) identity: ProviderOfferIdentity,
    /// Whether the provider query gate also permits this offer action.
    pub(crate) available: bool,
}

impl RemoteTraining<'_> {
    /// Enumerate current offers with identities and the shared query availability flag.
    pub(crate) fn iter(&self) -> impl Iterator<Item = RemoteOffer<'_>> {
        self.model
            .workflow
            .training
            .iter()
            .flat_map(|training| &training.offers.offers)
            .map(|offer| {
                let identity = offer_identity(offer);
                let available = self.find;
                RemoteOffer {
                    offer,
                    identity,
                    available,
                }
            })
    }
}

/// Extract the provider's offer ID into the native selection type.
pub(crate) fn offer_identity(offer: &crate::generated::ProviderOffer) -> ProviderOfferIdentity {
    ProviderOfferIdentity {
        offerid: offer.offerid,
    }
}

impl Component {
    /// Handle local dashboard and panel changes, applying coupled scratch settings together and
    /// returning dispatch work or edit errors.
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
                train_dataset::Action::ProfilesInvoke(profile) => Outcome::SettingsEdited(
                    model.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                        crate::generated::edit_workflowstrainlearningprofile(draft, profile)
                    })?,
                ),
            },
            Message::Advanced(message) => {
                let Some(schedule) = advanced::update(model, message)? else {
                    return Ok(None);
                };
                Outcome::SettingsEdited(schedule)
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
    /// Render training controls and constrain chart sizing to the measured center width after
    /// padding and scrollbar allocation.
    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        width: f32,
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
        let aspect = aspect_ratio::selected(settings.draft.as_ref());
        let charts = self.metrics.dashboard();
        let inspector = charts.inspector().map(Message::Metrics);
        // The center scrolls vertically. Its slot already excludes the actual
        // work padding and any visible scrollbar, even in custom layouts.
        let center =
            crate::view::workflow::Composition::new(crate::generated::FeatureId::Train, width)
                .center_width();
        let dashboard = crate::view::shared::tooltip::responsive(move |size| {
            // Bound Studio's intrinsic width probe before the slot is assigned.
            let (width, height) = aspect_ratio::extent_for_width(size.width.min(center), aspect);
            charts.workspace(width, height).map(Message::Metrics)
        })
        .height(iced::Length::Shrink);
        let active_training = model
            .workflow
            .training
            .as_ref()
            .filter(|run| run.local.active);
        let workspace = crate::studio::train_workspace::view(
            aspect_ratio::selector(aspect, settings_edit_available, Message::AspectSelected),
            dashboard.into(),
            active_training
                .and_then(|run| progress::TrainProgress::current(&run.local, run.metrics.as_ref()))
                .map(|facts| facts.view()),
        );
        let advanced = crate::studio::train_advanced::view(
            settings.recipe_model,
            advanced::view(settings, execution_edit_available, model).map(Message::Advanced),
        );
        let diagnostics = remote_training::view(&remote_training::State::default(), &remote)
            .map(Message::Remote)
            .map(page);
        crate::view::workflow::Run {
            setup,
            workspace,
            advanced,
            output: output::view(model, settings).map(Message::Output),
            summary: Some(inspector),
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
        let renderer = crate::test_support::widgets::renderer();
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
        let profile = String::from("scope");
        assert!(matches!(
            component.update(
                &mut model,
                Message::Compilation(train_dataset::Action::ProfilesInvoke(profile.clone()))
            ),
            Ok(Some(Outcome::SettingsEdited(EditSchedule::FlushNow)))
        ));
        let mut available = crate::generated::ExecutionSettingsMask::default();
        assert!(model.take_request(available).is_none());
        available[crate::generated::TRAIN_EXECUTION_SLOT] = true;
        assert_eq!(
            model.take_request(available).unwrap().updates,
            [crate::generated::update_workflowstrainlearningprofile(
                profile
            )]
        );
    }
}
