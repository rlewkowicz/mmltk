use crate::fluent_theme::Element;
use crate::generated::{
    FeatureId, WorkflowOutputBinding, WorkflowOutputFacts, workflow_output_binding,
};
use crate::studio::output;
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view_model::ApplicationModel;

/// Describes a change to a workflow's output location policy.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Message {
    /// Toggle automatic selection of the output directory.
    Auto(
        /// Whether the workflow should choose its output location.
        bool,
    ),
    /// Request a directory picker for manual output selection.
    Browse(
        /// Stable field ID of the workflow's directory setting.
        u64,
    ),
}

/// Presents requested output settings alongside the runtime's actual paths.
pub(crate) struct WorkflowOutput<'a> {
    /// Feature owning the output settings and picker.
    pub(crate) workflow: FeatureId,
    /// Whether automatic selection is active, defaulting to true without settings.
    pub(crate) automatic: bool,
    /// Whether general settings edits are currently available.
    pub(crate) editable: bool,
    /// Directory entered in the draft, empty when unavailable.
    pub(crate) manual: &'a str,
    /// Directory reported by the operation, empty before output facts arrive.
    pub(crate) directory: &'a str,
    /// Optional runtime output details borrowed for this render.
    pub(crate) facts: Option<&'a WorkflowOutputFacts>,
    /// Reported artifact paths distinguished by repeated occurrence.
    pub(crate) artifacts: Artifacts<'a>,
    /// Whether edits have settled and the registered directory picker may open.
    pub(crate) browse: bool,
    /// Stable field ID attached to the browse action.
    pub(crate) target: u64,
}

impl<'a> WorkflowOutput<'a> {
    /// Report whether generated output settings exist for this feature.
    pub(crate) const fn supports(feature: FeatureId) -> bool {
        WorkflowOutputBinding::supports(feature)
    }

    /// Check feature support for automatic output selection.
    pub(crate) const fn supports_auto(feature: FeatureId) -> bool {
        Self::supports(feature)
    }

    /// Check feature support for choosing an output directory.
    pub(crate) const fn supports_browse(feature: FeatureId) -> bool {
        Self::supports(feature)
    }

    /// Require a workflow with output bindings and enable browsing only for settled settings and an
    /// available picker.
    pub(crate) fn new(
        workflow: FeatureId,
        model: &ApplicationModel,
        settings: &'a SettingsModel,
        facts: Option<&'a WorkflowOutputFacts>,
    ) -> Self {
        debug_assert!(Self::supports_auto(workflow) && Self::supports_browse(workflow));
        let fields = workflow_output_binding(workflow, settings.draft.as_ref())
            .expect("workflow has no output settings");
        let target = fields.directory.constraint.stable_field_id;
        let browse = !settings.has_local_edits()
            && model
                .workflow
                .dialogs(workflow)
                .find(|fact| fact.stable_field_id == target)
                .is_some_and(|fact| model.file_dialog_open_available(fact, workflow));
        Self {
            workflow,
            automatic: fields.automatic.value.copied().unwrap_or(true),
            editable: model.settings_edit_available(),
            manual: fields.directory.value.map_or("", String::as_str),
            directory: facts.map_or("", |snapshot| &snapshot.directory),
            facts,
            artifacts: Artifacts(facts.map_or(&[][..], |snapshot| snapshot.artifacts.as_slice())),
            browse,
            target,
        }
    }
}

/// Native output paths can repeat. Distinguish their occurrences while keeping
/// unrelated insertions from changing the identity of an existing path.
pub(crate) struct Artifacts<'a>(
    /// Borrowed artifact paths in the order reported by the operation.
    &'a [String],
);

/// Distinguishes one reported occurrence of an output path.
pub(crate) struct Artifact<'a> {
    /// Artifact location borrowed from the output facts.
    pub(crate) path: &'a str,
    /// Zero-based repetition count for this path alone.
    pub(crate) occurrence: usize,
}

impl Artifacts<'_> {
    /// Enumerate repeated paths without changing their identities when unrelated artifacts are
    /// inserted.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Artifact<'_>> {
        crate::studio::keyed::occurrences(self.0, String::as_str)
            .map(|(path, occurrence)| Artifact { path, occurrence })
    }
}

/// Render output fields and bind browse messages to the resolved directory target.
pub fn content<'a>(
    workflow: FeatureId,
    model: &ApplicationModel,
    settings: &SettingsModel,
    facts: Option<&WorkflowOutputFacts>,
) -> Element<'a, Message> {
    let owner = WorkflowOutput::new(workflow, model, settings, facts);
    let target = owner.target;
    output::view(&output::State::default(), &owner).map(move |action| match action {
        output::Action::OutputAuto(value) => Message::Auto(value),
        output::Action::OutputBrowse => Message::Browse(target),
    })
}

/// Wrap workflow output controls in a labeled folder card.
pub fn view<'a>(
    workflow: FeatureId,
    model: &'a ApplicationModel,
    settings: &'a SettingsModel,
    facts: Option<&'a WorkflowOutputFacts>,
) -> Element<'a, Message> {
    crate::studio::card::view(
        format!("{}.card.output", crate::studio::id_segment(&workflow)),
        "Output".into(),
        crate::view::shared::icons::Icon::Folder,
        content(workflow, model, settings, facts),
    )
}

/// Submit automatic output selection immediately or report unavailable bindings or settings.
pub fn automatic(
    settings: &mut SettingsModel,
    workflow: FeatureId,
    value: bool,
) -> Result<EditSchedule, String> {
    let fields = workflow_output_binding(workflow, None)
        .ok_or("Workflow output settings are unavailable")?;
    settings.edit(EditCadence::Immediate, |draft| {
        (fields.automatic.edit)(draft, value)
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::test_support::widgets::{pointer_event, renderer};
    use crate::view::settings::installed_settings_model;
    use crate::view_model::test_support;
    use iced::advanced::{mouse, widget};
    use iced::{Rectangle, Size};

    #[derive(Default)]
    struct Output {
        ids: Vec<String>,
        text: Vec<String>,
        bounds: Vec<Rectangle>,
        actions: Vec<Message>,
    }

    impl widget::Operation for Output {
        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
            visit(self);
        }

        fn container(&mut self, id: Option<&widget::Id>, _: Rectangle) {
            self.ids.extend(id.map(ToString::to_string));
        }

        fn text(&mut self, _: Option<&widget::Id>, bounds: Rectangle, text: &str) {
            self.text.push(text.to_owned());
            self.bounds.push(bounds);
        }
    }

    fn probe(
        renderer: &mut iced::Renderer,
        element: Element<'_, Message>,
        width: f32,
        heading: &[&str],
    ) -> Output {
        let mut ui = iced_runtime::UserInterface::build(
            element,
            Size::new(width, 640.0),
            Default::default(),
            renderer,
        );
        let mut observed = Output::default();
        ui.operate(renderer, &mut observed);
        let start = heading.len();
        assert_eq!(&observed.text[..start], heading);
        assert_eq!(
            &observed.text[start..start + 2],
            ["Auto output", "Browse output"]
        );
        for rect in &observed.bounds[start..start + 2] {
            let cursor = mouse::Cursor::Available(rect.center());
            let events =
                [true, false].map(|pressed| (pointer_event(pressed, false, rect.center()), cursor));
            ui.update(
                &iced::window::Headless,
                &iced_runtime::core::shell::Waker::noop(),
                &events,
                cursor,
                renderer,
                &mut observed.actions,
            );
        }
        observed
    }

    #[test]
    fn empty_auto_output_accepts_browse_and_local_edits_only_disable_browse() {
        let mut renderer = renderer();
        let model = test_support::bootstrapped();
        for &feature in crate::generated::FEATURE_ID_VALUES
            .iter()
            .filter(|&&page| WorkflowOutput::supports(page))
        {
            let mut settings = installed_settings_model();
            let output = WorkflowOutput::new(feature, &model, &settings, None);
            assert!(output.automatic && output.manual.is_empty());
            let target = output.target;
            let inspect = |renderer: &mut iced::Renderer, settings: &SettingsModel, width| {
                probe(
                    renderer,
                    content(feature, &model, settings, None),
                    width,
                    &[],
                )
            };
            let wide = inspect(&mut renderer, &settings, 330.0);
            let page = crate::studio::id_segment(&feature);
            assert_eq!(wide.ids, [format!("{page}.output.browse")]);
            assert_eq!(wide.text.len(), 2);
            assert!(wide.bounds[0].y + wide.bounds[0].height < wide.bounds[1].y);
            assert!(wide.bounds[1].x + wide.bounds[1].width <= 330.0);
            assert_eq!(
                wide.actions,
                [Message::Auto(false), Message::Browse(target)]
            );
            assert_eq!(
                automatic(&mut settings, feature, false).unwrap(),
                EditSchedule::FlushNow
            );
            let narrow = inspect(&mut renderer, &settings, 190.0);
            assert!(narrow.bounds[0].y + narrow.bounds[0].height < narrow.bounds[1].y);
            assert_eq!(narrow.actions, [Message::Auto(true)]);
            assert_eq!(settings.take_request([true; 3]).unwrap().updates.len(), 1);
            assert!(settings.update_in_flight());
            assert_eq!(
                inspect(&mut renderer, &settings, 256.0).actions,
                [Message::Auto(true)]
            );
        }
    }

    #[test]
    fn train_output_shares_controls_and_orders_only_the_selected_records() {
        use crate::generated::{
            DeploymentPrecision, EvaluatedWeights, TrainingDeployment, TrainingDeploymentStatus,
        };
        let mut renderer = renderer();
        let settings = installed_settings_model();
        let mut model = test_support::bootstrapped();
        let mut deployment = TrainingDeployment {
            status: TrainingDeploymentStatus::Pending,
            precision: DeploymentPrecision::Float16,
            artifact: None,
            onnxpath: "/model.onnx".into(),
            enginepath: "/model.plan".into(),
            detail: "Building".into(),
        };
        let mut record = crate::view::metrics::tests::record();
        record.progress.fullcheckpointpath = "/live/checkpoint".into();
        record.progress.checkpointpath = "/live/weights".into();
        let training = model.workflow.training.as_mut().unwrap();
        training.local.active = true;
        training.local.output.directory = "/live".into();
        training.sources.deployment = Some(deployment.clone());
        training.metrics = Some(record);
        let target = WorkflowOutput::new(FeatureId::Train, &model, &settings, None).target;
        let mut inspect = |model: &ApplicationModel| {
            let card = crate::view::train::output::view(model, &settings);
            let result = probe(&mut renderer, card, 512.0, &["Output"]);
            assert_eq!(
                result.ids,
                [
                    "train.card.output",
                    "train.output.browse",
                    "train.output.deployment"
                ]
            );
            assert_eq!(
                result.actions,
                [Message::Auto(false), Message::Browse(target)]
            );
            result.text
        };
        assert_eq!(
            &inspect(&model)[3..],
            [
                "/live",
                "Selected model deployment · FP16 · Pending",
                "Artifact precision · provenance unavailable",
                "/model.onnx",
                "/model.plan",
                "Building",
                "Full checkpoint: /live/checkpoint",
                "Selected / epoch weights: /live/weights",
            ]
        );
        let configuration = settings
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .request
            .clone();
        let mut opened = test_support::saved_training_run(configuration);
        opened.run.as_mut().unwrap().evaluatedweights = EvaluatedWeights::Soup;
        deployment.onnxpath.clear();
        deployment.detail.clear();
        opened.deployment = Some(deployment);
        model.workflow.output.select_saved(opened.directory.clone());
        model.workflow.output.saved_mut().unwrap().run = Some(opened);
        assert_eq!(
            &inspect(&model)[3..],
            [
                "saved · Soup weights",
                "Selected model deployment · FP16 · Pending (no terminal result recorded)",
                "/model.plan",
            ]
        );
    }

    #[test]
    fn current_next_and_repeated_artifacts_survive_a_stale_dialog_completion() {
        use crate::generated::{
            ApplicationEvent, ApplicationIntentEndpoint, ApplicationReply, FileDialogCompleted,
        };
        let mut renderer = renderer();
        let feature = FeatureId::Predict;
        let mut model = test_support::bootstrapped();
        let mut settings = installed_settings_model();
        let fields = workflow_output_binding(feature, None).unwrap();
        let draft = settings.draft.as_mut().unwrap();
        (fields.directory.edit)(draft, "/next".into());
        (fields.automatic.edit)(draft, false);
        let facts = WorkflowOutputFacts {
            directory: "/current".into(),
            artifacts: vec!["model".into(), "weights".into(), "model".into()],
            samplesdirectory: "frames".into(),
            completedsamples: 4,
            recentsample: "photo".into(),
            partialvideo: "partial".into(),
        };
        let inspect = |renderer: &mut iced::Renderer, model: &ApplicationModel| {
            probe(
                renderer,
                content(feature, model, &settings, Some(&facts)),
                320.0,
                &[],
            )
        };
        let before = inspect(&mut renderer, &model);
        assert_eq!(
            &before.text[2..],
            [
                "/current",
                "Next output: /next",
                "model",
                "weights",
                "model",
                "4 samples: frames",
                "photo",
                "Recoverable video: partial",
            ]
        );
        let [Message::Auto(true), Message::Browse(target)] = before.actions.as_slice() else {
            panic!("unavailable output actions");
        };
        let fact = model
            .workflow
            .dialogs(feature)
            .find(|fact| fact.stable_field_id == *target)
            .unwrap();
        model.register_dialog(fact, feature).unwrap();
        let request = model
            .begin_intent(ApplicationIntentEndpoint::FileDialogOpen)
            .unwrap();
        let admitted = test_support::settings_dialog_admission(fact, 3, 8);
        model.reduce_reply(
            request,
            Ok(ApplicationReply::FileDialogOpen(admitted.clone())),
        );
        model.reduce_event(ApplicationEvent::FileDialogFileDialogCompleted(
            FileDialogCompleted {
                snapshot: test_support::dialog_completion(
                    admitted.target.clone(),
                    2,
                    7,
                    Some("/stale"),
                ),
            },
        ));
        assert_eq!(model.dialog_context().unwrap().target, admitted.target);
        assert_eq!(model.file_dialog, Some(admitted));
        let during = inspect(&mut renderer, &model);
        assert_eq!(during.text, before.text);
        assert!(during.actions.is_empty());
    }

    #[test]
    fn output_dialog_identity_and_auto_edits_preserve_the_manual_directory() {
        for feature in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
            FeatureId::Explore,
        ] {
            let fields = workflow_output_binding(feature, None).unwrap();
            assert!(fields.directory.value.is_none());
            let dialog = crate::generated::FILE_DIALOGS
                .iter()
                .find(|fact| {
                    fact.workflows.contains(&feature)
                        && fact.field_path.ends_with(".output.directory")
                })
                .unwrap();
            assert_eq!(
                fields.directory.constraint.stable_field_id,
                dialog.stable_field_id
            );
            let mut settings = installed_settings_model();
            let selected =
                (fields.directory.edit)(settings.draft.as_mut().unwrap(), "remembered".into());
            assert_eq!(selected.field.path, dialog.field_path);
            for enabled in [false, true, false] {
                assert_eq!(
                    automatic(&mut settings, feature, enabled).unwrap(),
                    EditSchedule::FlushNow
                );
                let draft = workflow_output_binding(feature, settings.draft.as_ref()).unwrap();
                assert_eq!(draft.automatic.value.copied(), Some(enabled));
                assert_eq!(
                    draft.directory.value.map(String::as_str),
                    Some("remembered")
                );
            }
            let request = settings.take_request([true; 3]).unwrap();
            assert_eq!(request.updates.len(), 1);
            let parent = dialog.field_path.strip_suffix(".directory").unwrap();
            assert_eq!(request.updates[0].path, format!("{parent}.automatic"));
        }
    }

    #[test]
    fn workflows_without_output_settings_have_no_binding_or_auto_edit() {
        let mut settings = installed_settings_model();
        for feature in [FeatureId::Live, FeatureId::Annotate] {
            assert!(workflow_output_binding(feature, settings.draft.as_ref()).is_none());
            assert!(automatic(&mut settings, feature, false).is_err());
        }
        assert!(!settings.has_local_edits());
    }
}
