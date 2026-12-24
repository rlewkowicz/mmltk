use super::*;
use crate::application_codec::IntoApplicationValue;
use crate::generated::{
    ProviderGpuFamily, ProviderOffer, ProviderOfferIdentity, ProviderQueryOutcome,
    SettingsUpdateRequest, TrainFinalPolicy, TrainingIngredient, TrainingNormalization,
    TrainingSelection, TrainingTransport, update_workflowstrainrequesttransport,
    update_workflowstrainrequestworkerdevices,
};

#[test]
fn paired_workers_keep_device_order_and_route_transport_changes() {
    use TrainingTransport::{CudaStore, NativeMultiRank, Ordinary};
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
    let snapshot = app.model.settings_snapshot.as_mut().unwrap();
    snapshot.settingsstate.currentview = FeatureId::Train;
    let placement = &mut snapshot.settingsstate.workflows.train.request;
    placement.deviceids = vec![3, 1];
    placement.numanodes = vec![-1, -1];
    placement.workerdevices.clear();
    placement.rankbatches.clear();
    placement.rankcaps.clear();
    placement.normalization = TrainingNormalization::Global;
    placement.transport = Ordinary;
    app.settings.install(snapshot);
    let mut saved = snapshot.clone();
    for (id, workers, transport) in [
        ("train.gpu.paired", Some(vec![3, 3, 1, 1]), CudaStore),
        ("train.gpu.transport.NativeMultiRank", None, NativeMultiRank),
        ("train.gpu.paired", Some(Vec::new()), Ordinary),
    ] {
        shell.reveal(&mut app, id);
        shell.click(&mut app, id);
        let expected = &mut saved.settingsstate.workflows.train.request;
        let mut updates = Vec::new();
        if let Some(workers) = workers {
            expected.workerdevices = workers.clone();
            updates.push(update_workflowstrainrequestworkerdevices(workers));
        }
        expected.transport = transport;
        updates.push(update_workflowstrainrequesttransport(transport));
        let draft = &app.settings.draft().unwrap().workflows.train.request;
        assert_eq!(draft.deviceids, [3, 1]);
        assert_eq!(draft.workerdevices, expected.workerdevices);
        assert_eq!(draft.transport, transport);
        let correlation = expect_request(
            &mut capture,
            request::SettingsUpdate(SettingsUpdateRequest {
                updates,
                laneconfiguration: None,
                trainingmodelcount: None,
            }),
        );
        saved.revision += 1;
        app.reduce_reply(IntentReply {
            correlation,
            result: Ok(saved.clone().into_application_transport_value()),
        });
        assert!(!app.settings_unsettled());
        let order = if transport == Ordinary {
            "Rank order: 3, 1"
        } else {
            "Rank order: 3, 3, 1, 1"
        };
        assert!(shell.inspect(&app).texts().any(|text| text == order));
    }
}

#[test]
fn provider_rows_submit_the_chosen_offer_identity_after_reordering() {
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
    let offers = &mut app.model.workflow.training.as_mut().unwrap().offers;
    offers.outcome = ProviderQueryOutcome::Succeeded;
    offers.revision += 1;
    offers.offers = [(91, "Berlin"), (17, "Dublin")]
        .map(|(offerid, location)| ProviderOffer {
            offerid,
            gpuname: "H100".into(),
            gpucount: 4,
            gpuramgib: 80.0,
            hourlyprice: 7.25,
            reliability: 0.99,
            location: location.into(),
            family: ProviderGpuFamily::H100,
        })
        .into();
    const OFFER: &str = "train.offer.91";
    assert_eq!(shell.label(&app, OFFER), "H100 ×4 · $7.25/hr · Berlin");
    let offers = &mut app.model.workflow.training.as_mut().unwrap().offers;
    offers.revision += 1;
    offers.offers.swap(0, 1);
    shell.reveal(&mut app, OFFER);
    assert_eq!(shell.label(&app, OFFER), "H100 ×4 · $7.25/hr · Berlin");
    shell.click(&mut app, OFFER);
    expect_request(
        &mut capture,
        request::TrainingSelect(ProviderOfferIdentity { offerid: 91 }),
    );
    shell.reveal(&mut app, "train.offer.17");
    shell.click(&mut app, "train.offer.17");
    assert!(capture.try_recv().is_err());
}

#[test]
fn inspector_and_grouped_menu_edit_the_same_complete_chart_selection() {
    use crate::view::metrics::{Chart, Group};
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
    let count = |shell: &mut Shell, app: &App, n| {
        assert_eq!(
            shell.label(app, "train.metrics.charts"),
            format!("Charts ({n})")
        );
    };
    let toggle = |shell: &mut Shell, app: &mut App, id: String| {
        shell.reveal(app, id.clone());
        shell.click(app, id);
    };
    count(&mut shell, &app, 5);
    for chart in Chart::ALL.into_iter().filter(|chart| chart.main()) {
        toggle(&mut shell, &mut app, format!("train.plots.{chart:?}"));
    }
    count(&mut shell, &app, 0);
    assert!(
        shell
            .inspect(&app)
            .texts()
            .any(|text| text == "No charts selected")
    );
    shell.click(&mut app, "train.metrics.charts");
    for group in Group::ALL {
        toggle(
            &mut shell,
            &mut app,
            format!("train.metrics.group.{group:?}"),
        );
        for chart in Chart::ALL
            .into_iter()
            .filter(|chart| chart.group() == group)
        {
            toggle(
                &mut shell,
                &mut app,
                format!("train.metrics.visible.{chart:?}"),
            );
        }
    }
    count(&mut shell, &app, Chart::ALL.len());
    for (i, chart) in Chart::ALL.into_iter().enumerate() {
        toggle(&mut shell, &mut app, format!("train.plots.{chart:?}"));
        count(&mut shell, &app, Chart::ALL.len() - i - 1);
    }
    toggle(&mut shell, &mut app, "train.metrics.reset".into());
    count(&mut shell, &app, 5);
    assert!(
        shell
            .inspect(&app)
            .texts()
            .any(|text| text == "No training data yet")
    );
    assert!(capture.try_recv().is_err());
}

#[test]
fn chart_actions_follow_the_recorded_series_and_preserve_waiting_tiles() {
    use crate::view::metrics::{
        Chart,
        tests::{record, source_catalog},
    };
    const TITLE: &str = "train.metrics.expand.Loss";
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
    let training = app.model.workflow.training.as_mut().unwrap();
    training.sources.catalog = source_catalog();
    let mut sample = record();
    sample.progress.scalars.total = Some(0.32784);
    sample.progress.scalars.classification = Some(0.25);
    sample.progress.scalars.learningrate = Some(0.000036);
    training.metrics = Some(sample);
    app.workspace.sync_workflows(&mut app.model);
    shell.event(
        &mut app,
        Event::Window(iced::window::Event::RedrawRequested(
            iced::time::Instant::now(),
        )),
    );
    let plot = app
        .workspace
        .train
        .metrics()
        .visible_plot(Some(Chart::Loss))
        .unwrap();
    let legend = plot.legend_control_id();
    let help = plot.help_control_id();
    let [total, classification] = plot.series_ids()[..] else {
        panic!("two loss terms")
    };
    let total = plot.series_control_id(total);
    let classification = plot.series_control_id(classification);
    assert_eq!(shell.label(&app, TITLE), "Loss (epoch mean)0.3278");
    assert_eq!(
        shell.label(&app, "train.metrics.expand.LearningRate"),
        "Learning rates3.6e-5"
    );
    assert_eq!(
        shell.inspect(&app).text_under(&legend),
        Some("Total (epoch mean)")
    );
    shell.click(&mut app, legend.clone());
    for (entry, name, value) in [
        (&total, Some("Classification"), "0.25"),
        (&classification, None, ""),
        (&total, Some("Total (epoch mean)"), "0.3278"),
        (&classification, Some("Total (epoch mean)"), "0.3278"),
    ] {
        shell.reveal(&mut app, entry.clone());
        shell.click(&mut app, entry.clone());
        if let Some(name) = name {
            assert_eq!(shell.inspect(&app).text_under(&legend), Some(name));
        }
        assert_eq!(
            shell.label(&app, TITLE),
            format!("Loss (epoch mean){value}")
        );
    }
    shell.click(&mut app, legend);
    shell.click(&mut app, help.clone());
    assert!(shell.inspect(&app).texts().any(|text| text == "Controls"));
    shell.click(&mut app, help);
    for title in [TITLE, "train.metrics.expand.Ap"] {
        shell.focus(&app, title);
        shell.key(&mut app, Named::Enter, false);
        let expanded = shell.inspect(&app);
        assert!(expanded.region_width("train.metrics.back").is_some());
        assert!(
            expanded
                .region_width("train.metrics.chart.LearningRate")
                .is_none()
        );
        assert_eq!(
            expanded
                .texts()
                .any(|text| text == "Waiting for validation"),
            title != TITLE
        );
        shell.click(&mut app, "train.metrics.back");
    }
    assert!(capture.try_recv().is_err());
}

#[test]
fn plot_outlier_choice_persists_across_panel_switches_without_a_settings_request() {
    use crate::view::{metrics, router, train};

    const DISPLAY: &str = "train.metrics.display";
    const OUTLIERS: &str = "train.metrics.ignore_outliers";
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
    for enabled in [true, false] {
        shell.click(&mut app, DISPLAY);
        shell.focus(&app, OUTLIERS);
        let messages = shell.key(&mut app, Named::Enter, false);
        assert!(matches!(
            messages.as_slice(),
            [Message::Workspace(router::Message::Train(train::Message::Metrics(
                metrics::Message::IgnoreOutliers(value)
            )))] if *value == enabled
        ));
        shell.click(&mut app, "train.metrics.charts");
        assert!(shell.inspect(&app).region_width(OUTLIERS).is_none());
    }
    assert!(!app.settings.has_local_edits());
    assert!(capture.try_recv().is_err());
}

#[test]
fn source_chooser_switches_between_selected_output_and_model_charts_locally() {
    use crate::integration_control::training_fixture::metric_source;
    use crate::view::metrics::tests::{evaluation, record};
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
    let training = app.model.workflow.training.as_mut().unwrap();
    let model = metric_source(7);
    let mut validation = evaluation();
    let mut mask = validation.bbox.clone();
    mask.ap = 0.31;
    validation.mask = Some(mask);
    let mut current = record();
    current.progress.modelid = model.modelid;
    current.evaluatedweights = model.weights;
    let artifact = current.progress.artifact.as_mut().unwrap();
    artifact.modelid = model.modelid;
    artifact.weights = model.weights;
    artifact.path = "selected-7.pt".into();
    artifact.evaluation = Some(validation.clone());
    let artifact = artifact.clone();
    training.metrics = Some(current);
    training.sources.catalog.defaultsource = Some(metric_source(0));
    training.sources.catalog.available = vec![metric_source(0), model];
    training.sources.selected = Some(TrainingSelection {
        formatversion: 1,
        method: TrainFinalPolicy::Off,
        ingredients: vec![TrainingIngredient {
            modelid: artifact.modelid,
            sha256: artifact.sha256.clone(),
            coefficient: 1.0,
        }],
        artifact,
        validation,
        bestindividualmetric: 0.42,
    });
    app.workspace.sync_workflows(&mut app.model);
    const MENU: &str = "train.metrics.sources";
    assert_eq!(
        shell.label(&app, MENU),
        "Current run · Synchronized · Ordinary"
    );
    shell.click(&mut app, MENU);
    shell.click(&mut app, "train.metrics.selected_output");
    assert_eq!(shell.label(&app, MENU), "Current run · Selected output");
    let summary = shell.inspect(&app);
    for line in [
        "selected-7.pt",
        "Validation box AP: 0.4200",
        "Validation mask AP: 0.3100",
        "Model 7 · coefficient 1.0000 · digest",
    ] {
        assert!(summary.texts().any(|text| text == line), "missing {line}");
    }
    shell.click(&mut app, "train.metrics.source.Model.7.Ema");
    assert_eq!(shell.label(&app, MENU), "Current run · Model 7 · EMA");
    let charts = shell.inspect(&app);
    assert!(!charts.texts().any(|text| text == "selected-7.pt"));
    assert!(capture.try_recv().is_err());
}
