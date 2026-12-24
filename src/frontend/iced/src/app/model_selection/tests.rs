use super::*;
use crate::application_codec::IntoApplicationValue;
use crate::generated::{ModelSelectionCompatibility, SettingsFieldValue};
use crate::transport_connection::CapturedRecord;
use crate::view::settings::installed_settings_model;
use crate::view_model::test_support::{
    bootstrapped, dialog_completion, inadmissible_model_dialogs, selected_model_dialog,
};

const WORKFLOWS: [FeatureId; 5] = [
    FeatureId::Train,
    FeatureId::Validate,
    FeatureId::Predict,
    FeatureId::Export,
    FeatureId::Live,
];

fn complete(
    settings: &mut SettingsModel,
    selector: &mut model_card::Component,
    path: &str,
    generation: u64,
) -> Result<EditSchedule, String> {
    let installed = selected_model_dialog(
        settings.draft.as_ref().unwrap(),
        selector.workflow,
        path,
        generation,
    );
    apply_installed_artifact(settings, selector, Some(&installed), generation)
}

fn rows(workflow: FeatureId) -> impl Iterator<Item = &'static ModelSelectionCompatibility> {
    crate::generated::MODEL_SELECTION_COMPATIBILITY_CATALOG
        .iter()
        .filter(move |row| row.workflow == workflow)
}

#[test]
fn routed_model_selections_share_component_admission_and_reset() {
    for workflow in WORKFLOWS {
        for row in rows(workflow).filter(|row| row.customallowed) {
            let mut router = crate::view::router::Router::default();
            let mut model = bootstrapped();
            let mut settings = installed_settings_model();
            router.select(workflow);
            let path = format!(
                "/tmp/model{}",
                row.dialogpattern
                    .split_whitespace()
                    .next()
                    .unwrap()
                    .trim_start_matches('*')
            );
            let dialog =
                selected_model_dialog(settings.draft.as_ref().unwrap(), workflow, &path, 7);
            let before = settings.draft.clone();
            let queued = settings.clone().take_request([true; 3]);
            let selector = router.model_selector_mut(workflow).unwrap();
            for (case, invalid) in inadmissible_model_dialogs(&dialog) {
                assert!(
                    apply_installed_artifact(&mut settings, selector, invalid.as_ref(), 7).is_err(),
                    "{workflow:?} {case}"
                );
                assert_eq!(settings.draft, before, "{case}");
                assert_eq!(settings.clone().take_request([true; 3]), queued, "{case}");
                assert_eq!(selector.applied_dialog_generation, 0, "{case}");
            }
            // An unavailable draft cannot consume the generation.
            settings.draft = None;
            assert!(apply_installed_artifact(&mut settings, selector, Some(&dialog), 7).is_err());
            assert_eq!(selector.applied_dialog_generation, 0);
            assert_eq!(settings.clone().take_request([true; 3]), queued);
            settings.draft = before;
            assert!(matches!(
                apply_installed_artifact(&mut settings, selector, Some(&dialog), 7),
                Ok(EditSchedule::FlushNow)
            ));
            let selected = projection(&settings, workflow).unwrap();
            assert_eq!(selected.selection.key.input, row.input);
            assert_eq!(selected.selection.artifact, path);
            let draft = settings.draft.clone();
            let edits = settings.clone().take_request([true; 3]);
            router.rebase(workflow, &mut model);
            router.select(FeatureId::Explore);
            assert_eq!(
                router.model_selector_mut(workflow).is_none(),
                workflow == FeatureId::Live
            );
            router.select(workflow);
            let selector = router.model_selector_mut(workflow).unwrap();
            assert!(apply_installed_artifact(&mut settings, selector, Some(&dialog), 7).is_err());
            assert_eq!(selector.applied_dialog_generation, 7);
            assert_eq!(settings.draft, draft);
            assert_eq!(settings.clone().take_request([true; 3]), edits);
            // A deliberate second click on the same path is a new selection.
            assert!(matches!(
                complete(&mut settings, selector, &path, 8),
                Ok(EditSchedule::FlushNow)
            ));
            assert_eq!(selector.applied_dialog_generation, 8);
            assert!(complete(&mut settings, selector, "/tmp/invalid.txt", 9).is_err());
            assert!(complete(&mut settings, selector, "/tmp/stale.pt", 7).is_err());
            assert_eq!(selector.applied_dialog_generation, 8);
            assert_eq!(settings.draft, draft);
            assert_eq!(settings.clone().take_request([true; 3]), edits);
            selector.site.open = true;
            router.reset_transport(&model);
            let selector = router.model_selector_mut(workflow).unwrap();
            let retained = workflow == FeatureId::Live;
            assert_eq!(selector.site.open, retained);
            assert_eq!(
                selector.applied_dialog_generation,
                if retained { 8 } else { 0 }
            );
            assert_eq!(
                complete(&mut settings, selector, &path, 1).is_err(),
                retained
            );
        }
    }
}

fn mounted(workflow: FeatureId) -> (App, crate::transport_connection::Capture) {
    let mut app = super::super::route_tests::installed_app();
    app.workspace.select(workflow);
    let (connection, capture) = Connection::test_channel();
    app.connection = Some(connection);
    (app, capture)
}

#[test]
fn selector_actions_require_the_current_uncovered_editor() {
    for workflow in WORKFLOWS {
        let cover: [fn(&mut App); 3] = [
            |app| app.workspace.select(FeatureId::Explore),
            |app| app.settings.open(),
            |app| {
                app.model.report_error(
                    Origin::Editor(app.workspace.active()),
                    UiError::invalid("Select a model."),
                );
                app.status.activate(
                    crate::view::status::Opening::Mouse,
                    !app.model.notices.is_empty(),
                );
            },
        ];
        for obscure in cover {
            let (mut app, mut capture) = mounted(workflow);
            let before = app.settings.draft().cloned();
            let message = Message::ModelSelection(workflow, Action::WeightsBrowse);
            obscure(&mut app);
            drop(super::super::update(&mut app, message));
            assert!(
                app.model.dialog_context().is_none(),
                "{workflow:?} {:?} {:?}",
                app.workspace.active(),
                app.modal_surface()
            );
            assert!(capture.try_recv().is_err());
            for action in [Action::ToggleList, Action::Choose(0)] {
                drop(super::super::update(
                    &mut app,
                    Message::ModelSelection(workflow, action),
                ));
            }
            assert!(capture.try_recv().is_err());
            assert_eq!(app.settings.draft(), before.as_ref());
            assert_eq!(app.settings.state().queued_len(), 0);
            app.workspace.select(workflow);
            assert!(
                !app.workspace
                    .model_selector_mut(workflow)
                    .unwrap()
                    .site
                    .open
            );
        }
    }
}

#[test]
fn chooser_dismisses_on_success_and_keeps_browse_and_preparation_guards_independent() {
    for workflow in WORKFLOWS {
        let (mut app, mut capture) = mounted(workflow);
        let before = app.settings.draft().cloned();
        drop(app.on_model_selection(workflow, Action::ToggleList));
        drop(app.on_model_selection(workflow, Action::Choose(usize::MAX)));
        assert_eq!(
            app.model.notices.latest().unwrap().origin,
            Origin::Editor(workflow)
        );
        assert_eq!(app.settings.draft(), before.as_ref());
        assert_eq!(app.settings.state().queued_len(), 0);
        assert!(capture.try_recv().is_err());
        // Focus restoration requires a previously open chooser and a successful edit.
        let focus = app.on_model_selection(workflow, Action::Choose(0));
        assert!(focus.units() > 0);
        assert_eq!(app.settings.state().queued_len(), 5);
        assert!(matches!(
            app.settings.state().debounce.pending(),
            Some((_, 450))
        ));
        assert_eq!(app.on_model_selection(workflow, Action::Dismiss).units(), 0);
        drop(app.on_model_selection(workflow, Action::WeightsBrowse));
        let notice = app.model.notices.latest().unwrap();
        assert_eq!(
            notice.origin,
            Origin::Admission(ApplicationIntentEndpoint::FileDialogOpen)
        );
        assert_eq!(notice.kind, crate::view_model::UiErrorKind::Busy);
        assert!(app.model.dialog_context().is_none());
        assert!(capture.try_recv().is_err());
        if workflow != FeatureId::Live {
            drop(app.on_model_selection(workflow, Action::WeightsPrepare));
            assert_eq!(
                app.model.notices.latest().unwrap().origin,
                Origin::Admission(ApplicationIntentEndpoint::ModelSelect)
            );
            assert!(capture.try_recv().is_err());
            app.model.model_snapshot.as_mut().unwrap().active = true;
            drop(app.on_model_selection(workflow, Action::WeightsStop));
            let CapturedRecord::Intent(stop) = capture.try_recv().unwrap() else {
                panic!("model stop")
            };
            assert_eq!(
                app.model.pending_intent(stop.correlation),
                Some(ApplicationIntentEndpoint::ModelStop)
            );
            assert!(capture.try_recv().is_err());
        }
    }
}

#[test]
fn picker_completion_is_scoped_to_the_opening_workflow_and_only_live_requires_visibility() {
    for workflow in WORKFLOWS {
        for path in [None, Some("/tmp/new-model.pt")] {
            let (mut app, mut capture) = mounted(workflow);
            let before = app.settings.draft().cloned();
            let target = browse_target(app.settings.state(), workflow).unwrap();
            drop(app.on_model_selection(workflow, Action::WeightsBrowse));
            let CapturedRecord::Intent(open) = capture.try_recv().unwrap() else {
                panic!("model picker")
            };
            assert_eq!(
                app.model.pending_intent(open.correlation),
                Some(ApplicationIntentEndpoint::FileDialogOpen)
            );
            assert_eq!(app.model.dialog_context().unwrap().target, target);
            app.workspace.select(FeatureId::Explore);
            let dialog = dialog_completion(target, 7, 4, path);
            drop(app.on_transport(TransportEvent::IntentReply(IntentReply {
                correlation: open.correlation,
                result: Ok(dialog.clone().into_application_transport_value()),
            })));
            assert!(app.model.dialog_context().is_none());
            let expected = path.is_some() && workflow != FeatureId::Live;
            if expected {
                let CapturedRecord::Intent(save) = capture.try_recv().unwrap() else {
                    panic!("one immediate settings update")
                };
                assert_eq!(
                    app.model.pending_intent(save.correlation),
                    Some(ApplicationIntentEndpoint::SettingsUpdate)
                );
                assert_eq!(
                    projection(app.settings.state(), workflow)
                        .unwrap()
                        .selection
                        .artifact,
                    path.unwrap()
                );
            } else {
                assert_eq!(app.settings.draft(), before.as_ref());
            }
            assert!(capture.try_recv().is_err());
            app.workspace.select(workflow);
            drop(
                app.on_transport(TransportEvent::SystemEvent(Box::new(SystemEvent {
                    state_revision: 0,
                    delivery: crate::generated::EventDelivery::Critical,
                    event: crate::generated::ApplicationEvent::FileDialogFileDialogCompleted(
                        crate::generated::FileDialogCompleted { snapshot: dialog },
                    ),
                }))),
            );
            assert_eq!(
                app.workspace
                    .model_selector_mut(workflow)
                    .unwrap()
                    .applied_dialog_generation,
                if expected { 7 } else { 0 }
            );
            assert_eq!(app.settings.state().queued_len(), 0);
            assert!(capture.try_recv().is_err());
        }
    }
}

#[test]
fn common_selector_infers_each_native_extension_without_companion_leakage() {
    assert_eq!(rows(FeatureId::Train).count(), 1);
    assert_eq!(rows(FeatureId::Export).count(), 2);
    assert_eq!(model_card::stable_id(FeatureId::Train), "train.card.model");
    for workflow in WORKFLOWS {
        let mut selector = model_card::Component::new(workflow);
        let mut settings = installed_settings_model();
        let mut generation = 0;
        let class_layout = projection(&settings, workflow)
            .unwrap()
            .fields
            .key_fields
            .classlayoutpath;
        let install_layout = |settings: &mut SettingsModel| {
            crate::generated::apply_settings_field(
                settings.draft.as_mut().unwrap(),
                class_layout,
                SettingsFieldValue::String("/old/classes.json".into()),
            )
            .unwrap();
        };
        for row in rows(workflow).filter(|row| row.customallowed) {
            for pattern in row.dialogpattern.split_whitespace() {
                generation += 1;
                install_layout(&mut settings);
                let path = format!("/tmp/model{}", pattern.trim_start_matches('*')).to_uppercase();
                assert!(matches!(
                    complete(&mut settings, &mut selector, &path, generation),
                    Ok(EditSchedule::FlushNow)
                ));
                let selected = projection(&settings, workflow).unwrap();
                assert_eq!(selected.selection.key.input, row.input);
                assert_eq!(selected.selection.artifact, path);
                assert!(selected.selection.key.classlayoutpath.is_empty());
            }
        }
        install_layout(&mut settings);
        assert!(matches!(
            choose_preset(&mut settings, workflow, 0),
            Ok(EditSchedule::Debounce(_))
        ));
        let preset = projection(&settings, workflow).unwrap();
        assert_eq!(preset.selection.key.source, ModelSelectionSource::Canonical);
        assert_eq!(
            preset.selection.key.preset,
            crate::generated::RFDETR_PRESET_CATALOG[0].presetname
        );
        assert!(preset.selection.key.classlayoutpath.is_empty());
        let before = settings.draft.clone();
        assert!(
            complete(
                &mut settings,
                &mut selector,
                "/tmp/model.txt",
                generation + 1
            )
            .is_err()
        );
        assert_eq!(settings.draft, before);
    }
    assert!(model_artifact_dialog(FeatureId::Train, "/model.onnx").is_err());
    for workflow in [FeatureId::Validate, FeatureId::Predict, FeatureId::Export] {
        assert!(model_artifact_dialog(workflow, "/run/session.json").is_err());
    }
    assert_eq!(
        model_artifact_dialog(FeatureId::Validate, "/MODEL.ONNX")
            .unwrap()
            .target
            .input,
        ModelArtifactInputKind::Onnx
    );
}

#[test]
fn train_custom_weights_uses_the_existing_typed_dialog_for_atomic_selection() {
    for path in [
        "/tmp/custom.pth",
        "/tmp/run/session.json",
        "/tmp/selected-model.safetensors",
    ] {
        let mut settings = installed_settings_model();
        let request = &mut settings.draft.as_mut().unwrap().workflows.train.request;
        request.fromscratch = true;
        request.encoderweightspath = "/encoder.pt".into();
        request.resumepath = "/old/checkpoint".into();
        let mut selector = model_card::Component::new(FeatureId::Train);
        let target = browse_target(&settings, FeatureId::Train).unwrap();
        assert!(matches!(target, FileDialogTarget::ModelArtifactTarget(_)));
        let installed = dialog_completion(target, 1, 4, Some(path));
        assert!(matches!(
            apply_installed_artifact(&mut settings, &mut selector, Some(&installed), 1),
            Ok(EditSchedule::FlushNow)
        ));
        let selected = projection(&settings, FeatureId::Train).unwrap();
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
        assert_eq!(request.weightspath, path);
        assert_eq!(settings.queued_len(), 7);
    }
}

#[test]
fn invalid_artifact_selections_preserve_draft_and_queue_exactly() {
    let configure = |settings: &mut SettingsModel,
                     row: &ModelSelectionCompatibility,
                     input,
                     source| {
        let fields = projection(settings, row.workflow).unwrap().fields;
        for (field, value) in [
            (
                fields.key_fields.input,
                SettingsFieldValue::ModelArtifactInputKind(input),
            ),
            (
                fields.key_fields.source,
                SettingsFieldValue::ModelSelectionSource(source),
            ),
        ] {
            crate::generated::apply_settings_field(settings.draft.as_mut().unwrap(), field, value)
                .unwrap();
        }
    };
    let catalog = crate::generated::MODEL_SELECTION_COMPATIBILITY_CATALOG;
    let canonical = catalog.iter().find(|row| row.canonicalallowed).unwrap();
    let custom = catalog
        .iter()
        .find(|row| row.customallowed && row.workflow != FeatureId::Train)
        .unwrap();
    let mut settings = installed_settings_model();
    configure(
        &mut settings,
        canonical,
        canonical.input,
        ModelSelectionSource::Canonical,
    );
    if canonical.customallowed {
        let mut selector = model_card::Component::new(canonical.workflow);
        complete(&mut settings, &mut selector, "/tmp/model.pt", 1).unwrap();
        let selected = projection(&settings, canonical.workflow).unwrap();
        assert_eq!(selected.selection.key.source, ModelSelectionSource::Custom);
        assert_eq!(selected.selection.key.input, canonical.input);
        assert_eq!(selected.selection.artifact, "/tmp/model.pt");
    }
    for row in catalog
        .iter()
        .filter(|row| !row.customallowed)
        .chain([custom])
    {
        let mut settings = installed_settings_model();
        let mut selector = model_card::Component::new(row.workflow);
        let input = if row.customallowed {
            ModelArtifactInputKind::None
        } else {
            row.input
        };
        configure(&mut settings, row, input, ModelSelectionSource::Custom);
        let before = settings.draft.clone();
        let queued = settings.queued_len();
        assert!(complete(&mut settings, &mut selector, "/tmp/model", 1).is_err());
        assert_eq!(settings.draft, before);
        assert_eq!(settings.queued_len(), queued);
        assert_eq!(selector.applied_dialog_generation, 0);
    }
}
