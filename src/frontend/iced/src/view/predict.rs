pub(crate) mod output;
use crate::fluent_theme::Element;
use crate::presentation_surface::Surface;
use crate::view::shared::status_text;
use crate::view::workflow::overlay_controls::{self, KeypointSettingsMessage};
use crate::view_model::ApplicationModel;
use iced::widget::{button, column, container};

#[derive(Debug, Clone)]
pub enum Message {
    Deployment(crate::view::shared::deployment::Message),
    Product(crate::view::image_viewer::ProductAction),
    Ignore,
    ResizeMethodChanged(crate::generated::RgbResizeMethod),
    Gpu(crate::view::workflow::gpu::Message),
    Saving(output::Message),
    Output(crate::view::workflow::output::Message),
    ReportChanged(bool),
    Loading(crate::view::workflow::loading::Message),
    Lanes(i32),
    StartRequested,
    StopRequested,
    PauseRequested(bool),
    Model(crate::view::workflow::model_card::Message),
    ThresholdChanged(f32),
    KeypointSettings(KeypointSettingsMessage),
    SourceChanged(crate::generated::SourceKind),
    CompiledPathChanged(String),
    ImagePathChanged(String),
    VideoPathChanged(String),
    DialogRequested(u64),
    Workspace(crate::view::workspace::Message),
}

#[derive(Debug, Clone)]
pub enum Outcome {
    Product(crate::view::image_viewer::ProductAction),
    Inspect(String),
    DialogRequested(u64),
    StartRequested,
    // CLEANUP-IGNORE: Predict retains its local domain outcome and workflow-bound child component ownership.
    StopRequested,
    PauseRequested(bool),
    // CLEANUP-IGNORE: Predict's local settings outcome precedes its distinct model-card outcomes.
    SettingsEdited(crate::view::settings::EditSchedule),
    Model(crate::view::workflow::model_card::Outcome),
}

pub struct Component {
    pub(crate) input: crate::workspace_input::Binding,
    model_card: crate::view::workflow::model_card::Component,
}

impl Default for Component {
    fn default() -> Self {
        Self {
            input: Default::default(),
            model_card: crate::view::workflow::model_card::Component::new(
                // CLEANUP-IGNORE: Predict binds the child owner to its generated feature.
                crate::generated::FeatureId::Predict,
            ),
        }
    }
}

impl Component {
    // CLEANUP-IGNORE: Predict owns this local view entry point.
    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        surface: Option<Surface>,
        width: f32,
    ) -> Element<'a, Message> {
        let settings_edit_available = settings.draft.is_some()
            && model.workflow_settings_edit_available(crate::generated::FeatureId::Predict);
        let settings_settled = !settings.has_local_edits();
        let draft = settings
            .draft
            .as_ref()
            .map(|settings| &settings.workflows.predict);
        let operation = model
            .predict_snapshot
            .as_ref()
            .map(|snapshot| &snapshot.operation);
        let setup: Element<'a, Message> = column![
            self.model_card
                .view(crate::view::workflow::model_card::State::from_settings(
                    crate::generated::FeatureId::Predict,
                    settings.draft.as_ref(),
                    model.model_snapshot.as_ref(),
                    settings_edit_available,
                    settings_settled
                        && settings.draft.as_ref().is_some_and(|draft| {
                            model.model_selection_available(
                                draft,
                                crate::generated::FeatureId::Predict,
                            )
                        }),
                    model.model_stop_available(),
                ))
                .map(Message::Model),
            crate::view::shared::deployment::view(
                crate::generated::FeatureId::Predict,
                settings,
                settings_edit_available
            )
            .map(Message::Deployment),
            model
                .predict_snapshot
                .as_ref()
                .filter(|s| s.execution.admittedcapacity > 0)
                .map(|s| crate::view::shared::status_text(
                    crate::view::shared::deployment::provenance(s.deployment.as_ref())
                )),
            crate::view::shared::identified(
                "predict.card.inputs",
                crate::view::shared::card(
                    "Prediction",
                    "Select a compiled dataset, image, or local video file.",
                    column![
                        container(button("Compiled dataset").on_press_maybe(
                            settings_edit_available.then_some(Message::SourceChanged(
                                crate::generated::SourceKind::CompiledDataset
                            ))
                        ))
                        .id("predict.source.compiled"),
                        container(button("Single image").on_press_maybe(
                            settings_edit_available.then_some(Message::SourceChanged(
                                crate::generated::SourceKind::SingleImage
                            ))
                        ))
                        .id("predict.source.image"),
                        container(button("Video file").on_press_maybe(
                            settings_edit_available.then_some(Message::SourceChanged(
                                crate::generated::SourceKind::VideoFile
                            ))
                        ))
                        .id("predict.source.video"),
                        status_text(draft.map_or("", |value| match value.source.kind {
                            crate::generated::SourceKind::CompiledDataset =>
                                "Source: compiled dataset",
                            crate::generated::SourceKind::SingleImage => "Source: single image",
                            crate::generated::SourceKind::VideoFile => "Source: local video file",
                            _ => "Select a supported prediction source",
                        })),
                        crate::view::shared::disclosure(
                            "predict.resampling",
                            draft.is_some_and(|value| value.source.kind
                                == crate::generated::SourceKind::SingleImage),
                            crate::view::workflow::fields::rgb_resize_method(
                                "predict.resampling",
                                draft.map_or(crate::generated::RgbResizeMethod::Native, |value| {
                                    value.request.resizemethod
                                }),
                                None,
                                settings_edit_available,
                                |method, _| Message::ResizeMethodChanged(method),
                                Message::Ignore,
                            ),
                        ),
                        crate::view::workflow::fields::text_field(
                            "Compiled dataset",
                            crate::generated::constraint_workflowspredictsourcecompiledpath()
                                .stable_field_id,
                            draft.map_or("", |value| value.source.compiledpath.as_str()),
                            settings_edit_available,
                            Message::CompiledPathChanged,
                        ),
                        crate::view::workflow::fields::text_field(
                            "Image",
                            crate::generated::constraint_workflowspredictsourcesingleimagepath()
                                .stable_field_id,
                            draft.map_or("", |value| value.source.singleimagepath.as_str()),
                            settings_edit_available,
                            Message::ImagePathChanged,
                        ),
                        crate::view::workflow::fields::text_field(
                            "Video file",
                            crate::generated::constraint_workflowspredictsourcevideofilepath()
                                .stable_field_id,
                            draft.map_or("", |value| value.source.videofilepath.as_str()),
                            settings_edit_available,
                            Message::VideoPathChanged,
                        ),
                        model
                            .workflow
                            .dialogs(crate::generated::FeatureId::Predict)
                            .filter(|fact| [
                                crate::generated::constraint_workflowspredictsourcecompiledpath()
                                    .stable_field_id,
                                crate::generated::constraint_workflowspredictsourcesingleimagepath(
                                )
                                .stable_field_id,
                                crate::generated::constraint_workflowspredictsourcevideofilepath()
                                    .stable_field_id
                            ]
                            .contains(&fact.stable_field_id))
                            .fold(column![], |column, fact| column.push(
                                button(fact.title).on_press_maybe(
                                    model
                                        .file_dialog_open_available(
                                            fact,
                                            crate::generated::FeatureId::Predict
                                        )
                                        .then_some(Message::DialogRequested(fact.stable_field_id))
                                )
                            )),
                        crate::view::workflow::progress::compute(operation),
                    ]
                    .spacing(crate::view::workflow::FIELD_SPACING),
                )
            ),
            crate::view::workflow::primary_action(
                crate::generated::FeatureId::Predict,
                model.primary_action_active(crate::generated::FeatureId::Predict),
                settings
                    .draft
                    .as_ref()
                    .is_some_and(|draft| {
                        model.compute_start_available(draft, crate::generated::FeatureId::Predict)
                    })
                    .then_some(Message::StartRequested),
                model
                    .compute_stop_available(crate::generated::FeatureId::Predict)
                    .then_some(Message::StopRequested),
            ),
        ]
        .spacing(crate::view::workflow::SECTION_SPACING)
        .into();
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
            settings_edit_available,
            crate::generated::FeatureId::Predict,
            width,
            Message::Workspace,
            self.input
                .for_source(crate::generated::PresentationSourceKind::Predict, 0, None),
        );
        let workspace = column![
            workspace,
            crate::view::image_viewer::product_actions(
                crate::generated::FeatureId::Predict,
                model.annotation_import_available()
                    && model
                        .viewer_annotation_request(crate::generated::FeatureId::Predict)
                        .is_some(),
                model.displayed_upscale_kernel(),
                model
                    .requested_upscale
                    .as_ref()
                    .map(|request| request.kernel),
                model.upscale_start_available(),
            )
            .map(Message::Product)
        ]
        .spacing(8)
        .into();
        let advanced = crate::view::shared::card(
            "Advanced",
            "Prediction thresholds and preview behavior.",
            column![
                crate::view::shared::identified(
                    "predict.keypoints",
                    crate::view::workflow::fields::toggle(
                        "Skeletons",
                        draft.is_none_or(|value| value.showkeypoints),
                        settings_edit_available,
                        |value| Message::KeypointSettings(KeypointSettingsMessage::Keypoints(
                            value
                        ))
                    )
                ),
                crate::view::shared::identified(
                    "predict.uncertainty",
                    crate::view::workflow::fields::toggle(
                        "Joint uncertainty",
                        draft.is_some_and(|value| value.showuncertainty),
                        settings_edit_available,
                        |value| Message::KeypointSettings(KeypointSettingsMessage::Uncertainty(
                            value
                        ))
                    )
                ),
                crate::view::workflow::loading::view(
                    crate::generated::FeatureId::Predict,
                    settings,
                    settings_edit_available
                )
                .map(Message::Loading),
                crate::view::workflow::fields::numeric_grid()
                    .push(crate::view::workflow::fields::read_only(
                        "Batch size",
                        "predict.batch_size",
                        "1".into()
                    ))
                    .push(crate::view::workflow::fields::effective_batch(
                        crate::generated::FeatureId::Predict,
                        false,
                        model,
                        settings
                    ))
                    .push(crate::view::workflow::fields::number_i32(
                        "Predict lanes",
                        draft.map_or(1, |value| value.request.lanes),
                        crate::generated::constraint_workflowspredictrequestlanes(),
                        settings_edit_available,
                        Message::Lanes
                    )),
                crate::view::workflow::fields::number_f32(
                    "Preview threshold",
                    draft.map_or(0.0, |value| value.request.threshold),
                    crate::generated::constraint_workflowspredictrequestthreshold(),
                    settings_edit_available,
                    Message::ThresholdChanged,
                ),
                container(
                    button(
                        if model
                            .predict_snapshot
                            .as_ref()
                            .is_some_and(|snapshot| snapshot.paused)
                        {
                            "Resume"
                        } else {
                            "Pause"
                        }
                    )
                    .on_press_maybe(model.predict_pause_available().then(
                        || {
                            Message::PauseRequested(
                                !model
                                    .predict_snapshot
                                    .as_ref()
                                    .is_some_and(|snapshot| snapshot.paused),
                            )
                        }
                    ))
                )
                .id("predict.pause"),
                container(
                    button("Stop").on_press_maybe(
                        model
                            .compute_stop_available(crate::generated::FeatureId::Predict)
                            .then_some(Message::StopRequested),
                    )
                )
                .id("predict.stop"),
            ]
            .spacing(crate::view::workflow::FIELD_SPACING),
        );
        let output_card = crate::view::shared::identified(
            "predict.card.output",
            crate::view::shared::card(
                "Output",
                "",
                column![
                    Element::from(crate::view::workflow::output::content(
                        crate::generated::FeatureId::Predict,
                        model,
                        settings,
                        model
                            .predict_snapshot
                            .as_ref()
                            .map(|snapshot| &snapshot.operation.output),
                    ))
                    .map(Message::Output),
                    output::view(model, draft, settings_edit_available).map(Message::Saving),
                    crate::view::shared::disclosure(
                        "predict.save.json",
                        draft
                            .is_none_or(|value| value.source.kind
                                != crate::generated::SourceKind::VideoFile),
                        crate::view::workflow::fields::toggle(
                            "Save prediction JSON",
                            draft.is_none_or(|value| value.writereportjson),
                            settings_edit_available,
                            Message::ReportChanged,
                        ),
                    ),
                ]
                .spacing(crate::view::workflow::FIELD_SPACING),
            ),
        );
        crate::view::workflow::Regions::new(
            // CLEANUP-IGNORE: Predict supplies its generated page identity to the shared compositor.
            crate::generated::FeatureId::Predict,
            // CLEANUP-IGNORE: Predict supplies local regions through the shared workflow compositor.
            setup,
            workspace,
            advanced,
            None,
        )
        // CLEANUP-IGNORE: The shared compositor ends this view; the match crosses its independent reducer signature and local message arms.
        .with_run_cards(model, settings, output_card, Message::Gpu)
        .render(width)
    }

    pub fn update(
        &mut self,
        settings: &mut crate::view::settings::SettingsModel,
        file_dialog: Option<&crate::generated::FileDialogSnapshot>,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let outcome = match message {
            Message::Product(action) => Outcome::Product(action),
            Message::Ignore => return Ok(None),
            Message::KeypointSettings(message) => Outcome::SettingsEdited(
                overlay_controls::update_keypoint_settings(settings, message)?,
            ),
            Message::ResizeMethodChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowspredictrequestresizemethod(draft, value)
                })?,
            ),
            Message::Gpu(crate::view::workflow::gpu::Message::Ignore) => return Ok(None),
            Message::Gpu(message) => Outcome::SettingsEdited(crate::view::workflow::gpu::update(
                crate::generated::FeatureId::Predict,
                settings,
                message,
            )?),
            Message::Saving(output::Message::Ignore) => return Ok(None),
            Message::Saving(output::Message::Inspect(path)) => Outcome::Inspect(path),
            Message::Saving(message) => Outcome::SettingsEdited(output::update(settings, message)?),
            Message::ReportChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                    crate::generated::edit_workflowspredictwritereportjson(draft, value)
                })?,
            ),
            Message::Output(crate::view::workflow::output::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Output(crate::view::workflow::output::Message::Auto(value)) => {
                Outcome::SettingsEdited(crate::view::workflow::output::automatic(
                    settings,
                    crate::generated::FeatureId::Predict,
                    value,
                )?)
            }
            Message::Lanes(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowspredictrequestlanes(draft, value)
                })?,
            ),
            Message::Loading(message) => {
                Outcome::SettingsEdited(crate::view::workflow::loading::update(
                    crate::generated::FeatureId::Predict,
                    settings,
                    message,
                )?)
            }
            Message::StartRequested => Outcome::StartRequested,
            // CLEANUP-IGNORE: Predict's Stop arm precedes its distinct child-domain reduction.
            Message::StopRequested => Outcome::StopRequested,
            // CLEANUP-IGNORE: Predict has its own typed outcomes; the model-card implementation is already shared.
            Message::PauseRequested(paused) => Outcome::PauseRequested(paused),
            // CLEANUP-IGNORE: Predict maps the model-card child outcome into its local domain.
            Message::Deployment(crate::view::shared::deployment::Message::Browse(id)) => {
                Outcome::DialogRequested(id)
            }
            Message::Deployment(message) => {
                Outcome::SettingsEdited(crate::view::shared::deployment::update(
                    crate::generated::FeatureId::Predict,
                    settings,
                    message,
                )?)
            }
            Message::Model(message) => {
                let Some(outcome) = self.model_card.update(message, file_dialog, settings)? else {
                    return Ok(None);
                };
                Outcome::Model(outcome)
            }
            Message::ThresholdChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                    crate::generated::edit_workflowspredictrequestthreshold(draft, value)
                })?,
            ),
            Message::SourceChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                    crate::generated::edit_workflowspredictsourcekind(draft, value)
                })?,
            ),
            Message::CompiledPathChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowspredictsourcecompiledpath(draft, value)
                })?,
            ),
            Message::ImagePathChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowspredictsourcesingleimagepath(draft, value)
                })?,
            ),
            Message::VideoPathChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowspredictsourcevideofilepath(draft, value)
                })?,
            ),
            // CLEANUP-IGNORE: This local outcome mapping and adjacent test scaffolding have no shared product policy with Export.
            Message::DialogRequested(id) => Outcome::DialogRequested(id),
            // CLEANUP-IGNORE: Predict alone converts its child workspace result into its local outcome.
            Message::Workspace(message) => {
                let Some(schedule) = crate::view::workflow::update_workspace(settings, message)?
                else {
                    return Ok(None);
                };
                Outcome::SettingsEdited(schedule)
            }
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
        for method in [
            RgbResizeMethod::TorchBilinear,
            RgbResizeMethod::TorchBilinearAntialias,
            RgbResizeMethod::Native,
        ] {
            component
                .update(&mut settings, None, Message::ResizeMethodChanged(method))
                .unwrap();
            for source in [
                SourceKind::SingleImage,
                SourceKind::CompiledDataset,
                SourceKind::VideoFile,
                SourceKind::SingleImage,
            ] {
                component
                    .update(&mut settings, None, Message::SourceChanged(source))
                    .unwrap();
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
            edit.path,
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
                .update(&mut settings, None, Message::Deployment(Enabled(true)))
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
                    .update(&mut settings, None, Message::Deployment(Backend(kind)))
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
                None,
                Message::StopRequested
            ),
            Ok(Some(Outcome::StopRequested))
        ));
    }
}
