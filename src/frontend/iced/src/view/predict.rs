/// Handles prediction save options and inspected dataset size limits.
pub(crate) mod output;
use crate::fluent_theme::Element;
use crate::generated::{self, FeatureId, SourceKind, settings_access::PredictDraft};
use crate::message::Message as AppMessage;
use crate::presentation_surface::Surface;
use crate::studio::{playback, predict, prediction_settings, prediction_workspace, workflow_setup};
use crate::view::settings::EditCadence;
use crate::view::shared::Choices;
use crate::view::workflow::fields;
use crate::view_model::ApplicationModel;

/// Presents supported source choices and the active path field.
pub(crate) struct PredictionSource<'a> {
    /// Generated input kinds marked with the current draft choice.
    pub(crate) kinds: Choices<SourceKind>,
    /// Resolved path control, absent without a draft or supported field.
    pub(crate) active: Option<SourcePath<'a>>,
    /// Whether the draft specifies a kind with no available path field.
    pub(crate) unsupported: bool,
    /// Whether workflow settings and the installed draft permit source changes.
    pub(crate) editable: bool,
}

/// Binds one prediction input kind to its path and native dialog.
pub(crate) struct SourcePath<'a> {
    /// Source choice retained to address delayed path edits correctly.
    pub(crate) kind: SourceKind,
    /// Stable field ID used for opening the corresponding picker.
    pub(crate) id: u64,
    /// Path text borrowed from this source's draft field.
    pub(crate) value: &'a str,
    /// Native picker caption when the field has a registered dialog.
    pub(crate) title: Option<&'static str>,
    /// Whether the registered source picker can currently open.
    pub(crate) available: bool,
}

impl crate::studio::Page for PredictionSource<'_> {
    /// Scope source selection and browsing to Predict.
    const FEATURE: FeatureId = FeatureId::Predict;
}

/// Provides video playback state and permitted actions.
pub(crate) struct PredictionPlayback {
    /// Whether prediction playback is currently paused.
    pub(crate) paused: bool,
    /// Whether a pause or resume request is allowed.
    pub(crate) available: bool,
    /// Whether the prediction operation can be stopped.
    pub(crate) stop: bool,
}

impl crate::studio::Page for PredictionPlayback {
    /// Bind video controls to the Predict workflow.
    const FEATURE: FeatureId = FeatureId::Predict;
}

/// Supplies source-specific controls and the current preview threshold.
pub(crate) struct PredictionPreview {
    /// Whether the draft selects a single image.
    pub(crate) still: bool,
    /// Draft confidence threshold, zero until settings arrive.
    pub(crate) threshold: f32,
}

impl crate::studio::Page for PredictionPreview {
    /// Apply preview adjustments within Predict.
    const FEATURE: FeatureId = FeatureId::Predict;
}

/// Carries input from prediction setup, execution and product inspection.
#[derive(Debug, Clone)]
pub enum Message {
    /// Change deployment settings or browse for a deployment file.
    Deployment(
        /// Shared deployment interaction scoped to prediction.
        crate::view::shared::deployment::Message,
    ),
    /// Act on the displayed prediction image.
    Product(
        /// Viewer action for upscaling or opening the product in Annotation.
        crate::view::image_viewer::ProductAction,
    ),
    /// Select a source, edit its path or open a picker.
    Input(
        /// Source action retaining the initiating kind for queued path changes.
        predict::Action,
    ),
    /// Change prediction device configuration.
    Gpu(
        /// GPU selection interaction, including ignored inputs.
        crate::view::workflow::gpu::Message,
    ),
    /// Edit prediction parameters or the preview threshold.
    Settings(
        /// Bound parameter edit or specialized prediction control change.
        prediction_settings::Action,
    ),
    /// Adjust output behavior or inspect a compiled dataset.
    Saving(
        /// Save panel action carrying an edit, path or output choice.
        output::Action,
    ),
    /// Control an active video prediction.
    Playback(
        /// Player request to pause, resume or stop.
        playback::Action,
    ),
    /// Request execution with the current prediction configuration.
    StartRequested,
    /// Request cancellation of prediction work.
    StopRequested,
    /// Accept workspace notifications that require no prediction outcome.
    Workspace,
}

/// Describes work the application must perform after reducing prediction input.
#[derive(Debug, Clone)]
pub enum Outcome {
    /// Delegate an image product operation to the application.
    Product(
        /// Requested operation on the displayed prediction.
        crate::view::image_viewer::ProductAction,
    ),
    /// Request counting of a compiled source.
    Inspect(
        /// Dataset path whose inspection should supply a save limit.
        String,
    ),
    /// Ask the application to open a registered field picker.
    DialogRequested(
        /// Stable ID of the chosen prediction dialog field.
        u64,
    ),
    /// Dispatch the requested prediction run.
    StartRequested,
    // CLEANUP-IGNORE: Predict retains its local domain outcome and workflow-bound child component ownership.
    /// Stop prediction from either run controls or the video player.
    StopRequested,
    /// Set the requested playback pause state.
    PauseRequested(
        /// True to pause video prediction and false to resume.
        bool,
    ),
    // CLEANUP-IGNORE: Predict's local settings outcome precedes its distinct model-card outcomes.
    /// Schedule persistence of a successful prediction settings edit.
    SettingsEdited(
        /// Dispatch timing returned by the settings editor.
        crate::view::settings::EditSchedule,
    ),
}

/// Retains prediction editor, input and model controls across renders.
pub struct Component {
    /// Persistent scroll state of the prediction workflow panels.
    scroll: crate::view::workflow::EditorScroll,
    /// Workspace input connection for the prediction surface.
    pub(crate) input: crate::workspace_input::Binding,
    /// Model selection component scoped to Predict.
    pub(super) model_card: crate::view::workflow::model_card::Component,
}

impl Default for Component {
    /// Create a Predict model card with fresh viewport input and scroll state.
    fn default() -> Self {
        Self {
            scroll: Default::default(),
            input: Default::default(),
            model_card: crate::view::workflow::model_card::Component::new(
                // CLEANUP-IGNORE: Predict binds the child owner to its generated feature.
                FeatureId::Predict,
            ),
        }
    }
}

impl Component {
    // CLEANUP-IGNORE: Predict owns this local view entry point.
    /// Compose prediction setup, drawable results, playback and output controls for the available
    /// width.
    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        surface: Option<Surface>,
        width: f32,
    ) -> Element<'a, AppMessage> {
        let page = |message| AppMessage::Workspace(crate::view::router::Message::Predict(message));
        let settings_edit_available =
            settings.draft.is_some() && model.workflow_settings_edit_available(FeatureId::Predict);
        let draft = settings
            .draft
            .as_ref()
            .map(|settings| &settings.workflows.predict);
        let operation = model
            .predict_snapshot
            .as_ref()
            .map(|snapshot| &snapshot.operation);
        let source = draft.map(|value| value.source.kind);
        let active = settings.draft.as_ref().and_then(|state| {
            let kind = state.workflows.predict.source.kind;
            let field = generated::prediction_source_field(state, kind)?;
            let id = field.constraint.stable_field_id;
            let dialog = model
                .workflow
                .dialogs(FeatureId::Predict)
                .find(|fact| fact.stable_field_id == id);
            Some(SourcePath {
                kind,
                id,
                value: field.value,
                title: dialog.map(|fact| fact.title),
                available: dialog
                    .is_some_and(|fact| model.file_dialog_open_available(fact, FeatureId::Predict)),
            })
        });
        let inputs = PredictionSource {
            kinds: Choices::new(generated::PREDICTION_SOURCE_KINDS, source),
            unsupported: source.is_some() && active.is_none(),
            active,
            editable: settings_edit_available,
        };
        let setup = workflow_setup::view(
            self.model_card.view(self.model_card.state(model, settings)),
            model
                .predict_snapshot
                .as_ref()
                .filter(|s| s.execution.admittedcapacity > 0)
                .map(|s| crate::view::shared::deployment::provenance(s.deployment.as_ref())),
            predict::view(
                &predict::State::default(),
                &inputs,
                crate::view::workflow::progress::compute(operation),
            )
            .map(Message::Input)
            .map(page),
            crate::view::shared::deployment::view(
                FeatureId::Predict,
                settings,
                settings_edit_available,
            )
            .map(Message::Deployment)
            .map(page),
            None,
        );
        let prediction = surface.and_then(crate::presentation_surface::drawable_prediction);
        let surface = prediction.as_ref().map(|(surface, _)| *surface).or(surface);
        let labels = prediction.map_or(
            crate::presentation_surface::labels::Source::Hidden,
            |(_, prediction)| crate::presentation_surface::labels::Source::Prediction(prediction),
        );
        let workspace = crate::view::workflow::workspace(
            surface,
            labels,
            settings,
            FeatureId::Predict,
            width,
            |_| Message::Workspace,
            self.input
                .for_source(crate::generated::PresentationSourceKind::Predict, 0, None),
            surface.is_some_and(|surface| surface.frame.is_some())
                && (model
                    .predict_snapshot
                    .as_ref()
                    .is_some_and(|s| s.operation.active && !s.paused)
                    || model.viewer_upscale_busy()),
        );
        let prediction = model.predict_snapshot.as_ref();
        let paused = prediction.is_some_and(|snapshot| snapshot.paused);
        let video = source == Some(SourceKind::VideoFile)
            || prediction.is_some_and(|snapshot| snapshot.video && snapshot.operation.active);
        let playback = video.then(|| {
            let player = PredictionPlayback {
                paused,
                available: model.predict_pause_available(),
                stop: model.compute_stop_available(FeatureId::Predict),
            };
            playback::view(&playback::State::default(), &player).map(Message::Playback)
        });
        let [scale, annotate] = crate::view::image_viewer::product_controls(
            "predict.annotate",
            "Open in Annotation",
            model.annotation_import_available()
                && model
                    .viewer_annotation_request(FeatureId::Predict)
                    .is_some(),
            crate::view::image_viewer::UpscaleOptions::new(
                crate::view::image_viewer::PREDICT_UPSCALE,
                model.displayed_upscale_kernel(),
                model
                    .requested_upscale
                    .as_ref()
                    .map(|request| request.kernel),
                model.upscale_start_available(),
                None,
            ),
        );
        let products = crate::studio::image_tools::view(scale, annotate).map(Message::Product);
        let workspace = prediction_workspace::view(workspace, playback, products);
        let input = PredictDraft::optional(
            settings.draft.as_ref(),
            settings_edit_available,
            settings.scope(),
        );
        let preview = PredictionPreview {
            still: source == Some(SourceKind::SingleImage),
            // A disconnected preview reports no threshold until settings arrive.
            threshold: draft.map_or(0.0, |value| value.request.threshold),
        };
        let resize = fields::ResizeOptions::new(
            "predict.resampling",
            draft.map_or(generated::RgbResizeMethod::Native, |value| {
                value.request.resizemethod
            }),
            None,
            settings_edit_available,
        );
        let advanced = prediction_settings::view(
            &prediction_settings::State::default(),
            &preview,
            &input,
            &resize,
            generated::default_workflowspredictrequestbatchsize()
                .expect("native prediction batch size"),
            fields::execution_facts(FeatureId::Predict, false, model, settings),
        )
        .map(Message::Settings);
        let output_card = output::view(model, settings, &input).map(Message::Saving);
        crate::view::workflow::Run {
            setup,
            workspace,
            advanced,
            output: output_card,
            summary: None,
            tools: None,
            // CLEANUP-IGNORE: Predict binds its own Message enum to Run before its unrelated product reducer.
            feature: FeatureId::Predict,
            start: Message::StartRequested,
            stop: Message::StopRequested,
            gpu: Message::Gpu,
        }
        .render(model, settings, page, width, &self.scroll)
    }

    /// Reduce prediction input, applying queued path edits to their original kind and propagating
    /// settings errors.
    pub fn update(
        &mut self,
        settings: &mut crate::view::settings::SettingsModel,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let outcome = match message {
            Message::Product(action) => Outcome::Product(action),
            Message::Settings(prediction_settings::Action::Edit(cadence, edit))
            | Message::Saving(output::Action::Edit(cadence, edit)) => Outcome::SettingsEdited(
                settings.edit_bound_fields(FeatureId::Predict, cadence, vec![edit?])?,
            ),
            Message::Settings(prediction_settings::Action::ResizeInvoke(value, _perceptual)) => {
                Outcome::SettingsEdited(settings.edit(EditCadence::Debounced, |draft| {
                    generated::edit_workflowspredictrequestresizemethod(draft, value)
                })?)
            }
            Message::Gpu(crate::view::workflow::gpu::Message::Ignore) => return Ok(None),
            Message::Gpu(message) => Outcome::SettingsEdited(crate::view::workflow::gpu::update(
                FeatureId::Predict,
                settings,
                message,
            )?),
            Message::Saving(output::Action::SaveInspect(path)) => Outcome::Inspect(path),
            Message::Saving(output::Action::SaveCompiledMode(value)) => {
                Outcome::SettingsEdited(settings.edit(EditCadence::Immediate, |draft| {
                    generated::edit_workflowspredictsavingcompiledmode(draft, value)
                })?)
            }
            Message::Saving(output::Action::SaveVideoMode(value)) => {
                Outcome::SettingsEdited(settings.edit(EditCadence::Immediate, |draft| {
                    generated::edit_workflowspredictsavingvideomode(draft, value)
                })?)
            }
            Message::Saving(output::Action::SaveOutput(
                crate::view::workflow::output::Message::Browse(id),
            )) => Outcome::DialogRequested(id),
            Message::Saving(output::Action::SaveOutput(
                crate::view::workflow::output::Message::Auto(value),
            )) => Outcome::SettingsEdited(crate::view::workflow::output::automatic(
                settings,
                FeatureId::Predict,
                value,
            )?),
            Message::StartRequested => Outcome::StartRequested,
            // CLEANUP-IGNORE: Predict's Stop arm precedes its distinct child-domain reduction.
            Message::StopRequested | Message::Playback(playback::Action::PlayerStop) => {
                Outcome::StopRequested
            }
            // CLEANUP-IGNORE: Predict has its own typed outcomes; the model-card implementation is already shared.
            Message::Playback(playback::Action::PlayerPause(paused)) => {
                Outcome::PauseRequested(paused)
            }
            // CLEANUP-IGNORE: Predict maps the model-card child outcome into its local domain.
            Message::Deployment(crate::view::shared::deployment::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Deployment(message) => Outcome::SettingsEdited(
                crate::view::shared::deployment::update(FeatureId::Predict, settings, message)?,
            ),
            Message::Settings(prediction_settings::Action::PreviewThresholdChanged(value)) => {
                Outcome::SettingsEdited(
                    settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                        crate::generated::edit_workflowspredictrequestthreshold(draft, value)
                    })?,
                )
            }
            Message::Input(predict::Action::SourceChoose(value)) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                    crate::generated::edit_workflowspredictsourcekind(draft, value)
                })?,
            ),
            Message::Input(predict::Action::SourcePath(kind, value)) => {
                // Preserve the initiating field if the user changes source
                // before the queued input is delivered.
                let state = settings
                    .draft
                    .as_ref()
                    .ok_or("settings draft is not installed")?;
                let edit = generated::prediction_source_field(state, kind)
                    .ok_or("The selected prediction source is unavailable.")?
                    .edit;
                Outcome::SettingsEdited(
                    settings.edit(EditCadence::Debounced, |draft| edit(draft, value))?,
                )
            }
            Message::Input(predict::Action::SourceBrowse(id)) => Outcome::DialogRequested(id),
            Message::Workspace => return Ok(None),
        };
        Ok(Some(outcome))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn image_resampling_selection_survives_source_changes() {
        use crate::generated::{RgbResizeMethod, SourceKind};
        let mut settings = crate::view::settings::installed_settings_model();
        let mut component = Component::default();
        let kinds = [
            SourceKind::CompiledDataset,
            SourceKind::SingleImage,
            SourceKind::VideoFile,
        ];
        assert_eq!(generated::PREDICTION_SOURCE_KINDS, kinds);
        let [dataset, image, video] = kinds;
        for change in [
            Message::Input(predict::Action::SourcePath(dataset, "dataset.bin".into())),
            Message::Input(predict::Action::SourceChoose(SourceKind::SingleImage)),
            Message::Input(predict::Action::SourcePath(image, "draft.png".into())),
            Message::Input(predict::Action::SourceChoose(SourceKind::VideoFile)),
            Message::Input(predict::Action::SourcePath(image, "image.png".into())),
            Message::Input(predict::Action::SourcePath(video, "video.mkv".into())),
        ] {
            component.update(&mut settings, change).unwrap();
        }
        for kind in [SourceKind::ImageFolder, SourceKind::VideoStream] {
            component
                .update(
                    &mut settings,
                    Message::Input(predict::Action::SourceChoose(kind)),
                )
                .unwrap();
            assert!(
                generated::prediction_source_field(settings.draft.as_ref().unwrap(), kind)
                    .is_none()
            );
        }
        for method in [
            RgbResizeMethod::TorchBilinear,
            RgbResizeMethod::TorchBilinearAntialias,
            RgbResizeMethod::Native,
        ] {
            component
                .update(
                    &mut settings,
                    Message::Settings(prediction_settings::Action::ResizeInvoke(method, false)),
                )
                .unwrap();
            for source in [
                SourceKind::SingleImage,
                SourceKind::CompiledDataset,
                SourceKind::VideoFile,
                SourceKind::SingleImage,
            ] {
                component
                    .update(
                        &mut settings,
                        Message::Input(predict::Action::SourceChoose(source)),
                    )
                    .unwrap();
                let paths = &settings.draft.as_ref().unwrap().workflows.predict.source;
                assert_eq!(
                    (
                        paths.compiledpath.as_str(),
                        paths.singleimagepath.as_str(),
                        paths.videofilepath.as_str()
                    ),
                    ("dataset.bin", "image.png", "video.mkv")
                );
                assert_eq!(
                    settings
                        .draft
                        .as_ref()
                        .unwrap()
                        .workflows
                        .predict
                        .request
                        .resizemethod,
                    method
                );
            }
        }
    }

    #[test]
    fn deployment_bindings_read_native_defaults_and_edit_optional_ancestors() {
        use crate::generated::{self, FeatureId, SettingsFieldValue};

        let mut settings = crate::view::settings::installed_settings_model();
        let draft = settings.draft.as_mut().unwrap();
        let feature = FeatureId::Predict;
        let default_build = generated::default_deploymentbuild().unwrap();
        let default_calibration = generated::default_deploymentcalibration().unwrap();
        let enabled = generated::deployment_enabled_binding(feature, draft)
            .unwrap()
            .deployment;
        let build = generated::deployment_build_binding(feature, draft).unwrap();
        let calibration = generated::calibration_binding(feature, draft).unwrap();
        assert!(!enabled.value);
        assert_eq!(build.precision.value, default_build.precision);
        assert_eq!(build.batchsize.value, default_build.batchsize);
        assert_eq!(calibration.source.value, default_calibration.source);
        assert_eq!(calibration.imagelimit.value, default_calibration.imagelimit);
        let id = calibration.path.constraint.stable_field_id;
        assert_eq!(
            generated::read_settings_field(draft, id),
            Ok(SettingsFieldValue::String(default_calibration.path))
        );
        assert!(draft.workflows.predict.request.deployment.is_none());

        let path = SettingsFieldValue::String("/calibration/edited.npy".into());
        let edit = generated::apply_settings_field(draft, id, path.clone()).unwrap();
        assert_eq!(
            edit.field.path,
            "workflows.predict.request.deployment.calibration.path"
        );
        (build.batchsize.edit)(draft, 3);
        (enabled.edit)(draft, true);
        (build.calibration.edit)(draft, true);
        assert_eq!(generated::read_settings_field(draft, id), Ok(path));
        assert_eq!(
            generated::calibration_binding(feature, draft)
                .unwrap()
                .path
                .value,
            "/calibration/edited.npy"
        );
        assert_eq!(
            generated::deployment_build_binding(feature, draft)
                .unwrap()
                .batchsize
                .value,
            3
        );
        (build.calibration.edit)(draft, false);
        assert!(
            draft
                .workflows
                .predict
                .request
                .deployment
                .as_ref()
                .unwrap()
                .calibration
                .is_none()
        );
        (enabled.edit)(draft, false);
        assert!(draft.workflows.predict.request.deployment.is_none());
    }

    #[test]
    fn deployment_targets_preserve_the_selected_input_and_prediction_settings() {
        use crate::generated::{
            self,
            InferenceArtifactKind::{Onnx, TensorRt, Weights},
        };
        use crate::view::shared::deployment::Message::{Backend, Enabled};

        for (stored, enabled_target) in [
            (Some(Onnx), Some(Onnx)),
            (Some(Weights), Some(TensorRt)),
            (None, None),
        ] {
            let mut settings = crate::view::settings::installed_settings_model();
            let draft = settings.draft.as_mut().unwrap();
            generated::edit_workflowspredictrequestbackend(draft, stored);
            let original = draft.workflows.predict.clone();
            let mut component = Component::default();
            component
                .update(&mut settings, Message::Deployment(Enabled(true)))
                .unwrap();
            // CLEANUP-IGNORE: This checks backend selection; the other field-chain match checks resampling through source changes.
            assert_eq!(
                settings
                    .draft
                    .as_ref()
                    .unwrap()
                    .workflows
                    .predict
                    .request
                    .backend,
                enabled_target
            );
            for kind in [TensorRt, Onnx] {
                component
                    .update(&mut settings, Message::Deployment(Backend(kind)))
                    .unwrap();
                let predict = &settings.draft.as_ref().unwrap().workflows.predict;
                assert_eq!(predict.request.backend, Some(kind));
                assert!(predict.request.deployment.is_some());
                assert_eq!(predict.modelinput, original.modelinput);
                assert_eq!(predict.request.weightspath, original.request.weightspath);
                assert_eq!(predict.request.threshold, original.request.threshold);
            }
        }
    }

    #[test]
    fn prediction_stop_is_a_domain_outcome() {
        assert!(matches!(
            Component::default().update(
                &mut crate::view::settings::SettingsModel::default(),
                Message::StopRequested
            ),
            Ok(Some(Outcome::StopRequested))
        ));
    }
}
