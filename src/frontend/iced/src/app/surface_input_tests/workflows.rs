use super::*;
use crate::generated::{self, ComputeOperationOutcome, ComputeUiState};
use crate::view::{explore, router, validate};

fn operation(app: &mut App) -> &mut ComputeUiState {
    match app.workspace.active() {
        FeatureId::Validate => &mut app.model.workflow.validation.as_mut().unwrap().operation,
        FeatureId::Predict => &mut app.model.predict_snapshot.as_mut().unwrap().operation,
        FeatureId::Export => app.model.workflow.export.as_mut().unwrap(),
        _ => unreachable!(),
    }
}

#[test]
fn deployment_backend_buttons_send_the_workflow_setting_and_block_reselection() {
    use generated::InferenceArtifactKind::{Onnx, TensorRt};

    let onnx = (Onnx, "deployment.backend.Onnx", "ONNX");
    let engine = (TensorRt, "deployment.backend.TensorRt", "TensorRT");
    for page in [FeatureId::Validate, FeatureId::Predict] {
        for ((from, selected, before), (to, target, after)) in [(engine, onnx), (onnx, engine)] {
            let (mut app, mut shell, mut capture) = fixture(page);
            let snapshot = app.model.settings_snapshot.as_mut().unwrap();
            let draft = &mut snapshot.settingsstate;
            let enabled = generated::deployment_enabled_binding(page, draft).unwrap();
            (enabled.deployment.edit)(draft, true);
            let change = match page {
                FeatureId::Validate => {
                    draft.workflows.validate.request.deploymentbackend = from;
                    generated::update_workflowsvalidaterequestdeploymentbackend(to)
                }
                FeatureId::Predict => {
                    // An unspecified prediction backend selects TensorRT.
                    draft.workflows.predict.request.backend = (from == Onnx).then_some(from);
                    generated::update_workflowspredictrequestbackend(Some(to))
                }
                _ => unreachable!(),
            };
            app.settings.install(snapshot);
            shell.reveal(&mut app, selected);
            assert_eq!(shell.label(&app, selected), format!("✓ {before}"));
            assert_eq!(shell.label(&app, target), after);
            assert!(shell.click(&mut app, selected).is_empty());
            assert!(!app.settings.has_local_edits());
            assert!(capture.try_recv().is_err());

            let messages = if to == Onnx {
                shell.click(&mut app, target)
            } else {
                shell.focus(&app, target);
                shell.key(&mut app, Named::Enter, false)
            };
            assert_eq!(messages.len(), 1);
            expect_request(
                &mut capture,
                request::SettingsUpdate(generated::SettingsUpdateRequest {
                    updates: vec![change],
                    laneconfiguration: None,
                    trainingmodelcount: None,
                }),
            );
            assert_eq!(shell.label(&app, selected), before);
            assert_eq!(shell.label(&app, target), format!("✓ {after}"));
            assert!(shell.click(&mut app, target).is_empty());
            operation(&mut app).active = true;
            assert!(shell.click(&mut app, selected).is_empty());
            assert_eq!(app.settings.state().queued_len(), 0);
            assert!(capture.try_recv().is_err());
        }
    }
}

#[test]
fn live_supplied_model_restores_the_artifact_precision_once() {
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Live);
    let snapshot = app.model.settings_snapshot.as_mut().unwrap();
    let draft = &mut snapshot.settingsstate;
    let live = &mut draft.workflows.live;
    live.modelsource = generated::ModelSelectionSource::Custom;
    live.modelinput = generated::ModelArtifactInputKind::Onnx;
    live.engine = generated::InferenceArtifactKind::Onnx;
    generated::edit_workflowsliverequestdeployment(draft, true);
    app.settings.install(snapshot);

    let id = "deployment.supplied";
    shell.reveal(&mut app, id);
    assert_eq!(shell.label(&app, id), "As supplied");
    assert_eq!(shell.click(&mut app, id).len(), 1);
    expect_request(
        &mut capture,
        request::SettingsUpdate(generated::SettingsUpdateRequest {
            updates: vec![generated::update_workflowsliverequestdeployment(false)],
            laneconfiguration: None,
            trainingmodelcount: None,
        }),
    );
    assert_eq!(shell.label(&app, id), "✓ As supplied");
    assert!(shell.click(&mut app, id).is_empty());
    assert!(capture.try_recv().is_err());
}

fn assert_progress_fill(
    shell: &mut Shell,
    app: &mut App,
    id: &'static str,
    stage: &str,
    set_completed: impl Fn(&mut App, u64),
) {
    let bar = format!("{id}.bar");
    let [quarter, three_quarters] = [2, 6].map(|completed| {
        set_completed(app, completed);
        let expected = format!("{stage}{completed} / 8");
        assert!(shell.label(app, id).ends_with(&expected));
        shell.reveal(app, bar.clone());
        assert!(shell.inspect(app).within(&bar, id));
        let track = shell.measured(app, bar.clone().into());
        let bounds = track.visible().expect("progress bar is visible");
        assert!(track.target.is_within(&bounds.expand(0.001)));
        assert!(track.target.is_within(&shell.bounds(app, id).expand(0.001)));
        let y = bounds.center_y() as usize;
        let pixels = shell.screenshot(app);
        [0.125, 0.375, 0.625, 0.875].map(|fraction| {
            let x = bounds.x + fraction * bounds.width;
            let offset = 4 * (y * shell.width as usize + x as usize);
            <[u8; 4]>::try_from(&pixels[offset..offset + 4]).unwrap()
        })
    });
    let [filled, empty, ..] = quarter;
    assert_ne!(filled, empty);
    assert_eq!(quarter, [filled, empty, empty, empty]);
    assert_eq!(three_quarters, [filled, filled, filled, empty]);
}

#[test]
fn train_model_preparation_paints_measured_progress_before_cancellation() {
    let _renderer_cleanup = crate::presentation_surface::TestRendererCleanup;
    let (mut app, mut shell, _capture) = fixture(FeatureId::Train);
    let id = model_card::progress_id(FeatureId::Train);
    app.model.model_snapshot.as_mut().unwrap().active = true;
    assert_eq!(shell.label(&app, id), "Active");
    let progress = &mut app.model.model_snapshot.as_mut().unwrap().progress;
    progress.stage = generated::ModelProgressStage::Downloading;
    progress.totalknown = true;
    progress.total = 8;
    assert_progress_fill(&mut shell, &mut app, id, "Downloading", |app, completed| {
        app.model
            .model_snapshot
            .as_mut()
            .unwrap()
            .progress
            .completed = completed
    });
    let state = app.model.model_snapshot.as_mut().unwrap();
    state.terminal.outcome = generated::ModelSelectionOutcome::CancellationRequested;
    assert_eq!(shell.label(&app, id), "CancellationRequested");
}

#[test]
fn prediction_and_export_cards_show_active_work_and_paint_measured_progress() {
    for (page, card) in [
        (FeatureId::Predict, "predict.card.inputs"),
        (FeatureId::Export, "export.card.formats"),
    ] {
        let _renderer_cleanup = crate::presentation_surface::TestRendererCleanup;
        let (mut app, mut shell, _capture) = fixture(page);
        let state = operation(&mut app);
        state.active = true;
        state.terminal.outcome = ComputeOperationOutcome::Running;
        assert!(shell.label(&app, card).ends_with("Active"));
        let progress = &mut operation(&mut app).progress;
        progress.sequence = 1;
        progress.status = "Processing".into();
        progress.completed = 1;
        assert!(shell.label(&app, card).ends_with("Processing1 completed"));

        assert_progress_fill(
            &mut shell,
            &mut app,
            card,
            "Processing",
            |app, completed| {
                let progress = &mut operation(app).progress;
                progress.sequence += 1;
                progress.completed = completed;
                progress.total = 8;
            },
        );

        let state = operation(&mut app);
        state.active = false;
        state.terminal.outcome = ComputeOperationOutcome::Succeeded;
        state.terminal.output = "result".into();
        assert!(shell.label(&app, card).ends_with("Succeeded · result"));
    }
}

#[test]
fn validation_detail_fit_and_original_stay_local_to_the_selected_sample() {
    use crate::presentation_surface as surface;
    use crate::view_model::test_support::{product_surface, select_validation_detail};
    use validate::samples::Message::{Fit, Original};

    surface::reset_test_releases();
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Validate);
    let image = select_validation_detail(app.model.workflow.validation.as_mut().unwrap());
    let selected = image.selected.clone();
    let product = image.frame.clone();
    let encoded =
        surface::metadata::encode_product(generated::ApplicationSystem::Validation, image);
    let shown = product_surface(&product, encoded, None, 11);
    let frame = shown.frame.unwrap();
    assert!(surface::accept_publication(frame));
    shell.surface = Some(shown);

    let fit = "validate.detail.fit";
    assert!(matches!(
        shell.click(&mut app, fit).as_slice(),
        [Message::Workspace(router::Message::Validate(
            validate::Message::Samples(Fit)
        ))]
    ));
    shell.focus(&app, "validate.detail.original");
    assert!(matches!(
        shell.key(&mut app, Named::Enter, false).as_slice(),
        [Message::Workspace(router::Message::Validate(
            validate::Message::Samples(Original(false))
        ))]
    ));
    assert_eq!(
        app.model.workflow.validation.as_ref().unwrap().selected,
        selected
    );
    assert!(!app.settings.has_local_edits());
    assert!(capture.try_recv().is_err());
    shell.surface = None;
    surface::retire_publication(frame);
    assert!(shell.inspect(&app).region_width(fit).is_none());
}

#[test]
fn explore_cancel_export_sends_once_until_the_operation_settles() {
    use generated::{ApplicationReply, ExploreExportChanged, ExploreExportStatus};

    let (mut app, mut shell, mut capture) = fixture(FeatureId::Explore);
    let snapshot = app.model.explore.snapshot.as_mut().unwrap();
    snapshot.ready = true;
    snapshot.dataset.classnames.push(generated::ClassName {
        value: "flower".into(),
    });
    snapshot.dataset.imagecount = 9;
    snapshot.order.matchingcount = 9;
    snapshot.overlay.showboxes = true;
    let mut state = snapshot.datasetexport.clone();
    state.revision += 1;
    state.status = ExploreExportStatus::Running;
    state.total = 9;
    state.processed = 4;
    state.written = 2;
    app.model
        .reduce_event(ApplicationEvent::ExploreExploreExportChanged(
            ExploreExportChanged {
                snapshot: state.clone(),
            },
        ));
    let cancel = "explore.export.cancel";
    shell.reveal(&mut app, cancel);
    assert_eq!(
        shell.label(&app, explore::EXPORT_STATUS_ID),
        "Exporting · 4 of 9 checked · 2 images written"
    );
    assert!(shell.click(&mut app, explore::EXPORT_ID).is_empty());
    let messages = shell.click(&mut app, cancel);
    assert!(matches!(
        messages.as_slice(),
        [Message::Workspace(router::Message::Explore(
            explore::Message::Details(explore::details::Message::CancelExport)
        ))]
    ));
    let correlation = expect_request(&mut capture, request::ExploreCancelExport);
    let endpoint = ApplicationIntentEndpoint::ExploreCancelExport;
    assert!(app.model.has_pending(endpoint));
    assert!(shell.click(&mut app, cancel).is_empty());
    shell.reduce(&mut app, messages[0].clone());
    assert!(capture.try_recv().is_err());

    state.revision += 1;
    state.status = ExploreExportStatus::Cancelling;
    let _ = app.model.reduce_reply(
        correlation,
        Ok(ApplicationReply::ExploreCancelExport(state.clone())),
    );
    assert!(!app.model.has_pending(endpoint));
    assert_eq!(
        shell.label(&app, explore::EXPORT_STATUS_ID),
        "Cancelling · 4 of 9 checked · 2 images written"
    );
    assert!(shell.click(&mut app, cancel).is_empty());
    state.revision += 1;
    state.status = ExploreExportStatus::Cancelled;
    app.model
        .reduce_event(ApplicationEvent::ExploreExploreExportChanged(
            ExploreExportChanged { snapshot: state },
        ));
    assert_eq!(
        shell.label(&app, explore::EXPORT_STATUS_ID),
        "Export cancelled."
    );
    assert!(shell.inspect(&app).region_width(cancel).is_none());
    assert!(capture.try_recv().is_err());
}
