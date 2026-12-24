use super::*;
use crate::application_codec::IntoApplicationValue;
use crate::generated::settings_access::field_workflows::field_train::field_request::field_epochs;
use iced::advanced::clipboard;
use iced_runtime::core::input_method;

fn select(shell: &mut Shell, app: &App, id: &widget::Id) {
    shell.focus(app, id.clone());
    shell.ui(app, |ui, renderer| {
        ui.operate(
            renderer,
            &mut widget::operation::text_input::select_all(id.clone()),
        )
    });
}

fn paste(shell: &mut Shell, app: &mut App, value: &str) {
    let modifiers = keyboard::Modifiers::CTRL;
    let key = keyboard::Key::Character("v".into());
    shell.event(
        app,
        Event::Keyboard(keyboard::Event::ModifiersChanged(modifiers)),
    );
    shell.event(
        app,
        Event::Keyboard(keyboard::Event::KeyPressed {
            modified_key: key.clone(),
            key,
            physical_key: keyboard::key::Physical::Code(keyboard::key::Code::KeyV),
            location: keyboard::Location::Standard,
            modifiers,
            text: None,
            repeat: false,
        }),
    );
    shell.event(
        app,
        Event::Clipboard(clipboard::Event::Read {
            target: Some(field_epochs::FIELD.id.to_string()),
            result: Ok(clipboard::Content::Text(value.to_owned()).into()),
        }),
    );
    shell.event(
        app,
        Event::Keyboard(keyboard::Event::ModifiersChanged(
            keyboard::Modifiers::empty(),
        )),
    );
}

fn expect_update(capture: &mut Capture, value: i32) -> u64 {
    expect_request(
        capture,
        crate::generated::request::SettingsUpdate(crate::generated::SettingsUpdateRequest {
            updates: vec![crate::generated::update_workflowstrainrequestepochs(value)],
            laneconfiguration: None,
            trainingmodelcount: None,
        }),
    )
}

#[test]
fn epochs_retains_typed_input_and_flushes_the_latest_value_before_start() {
    let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
    let id = widget::Id::from(field_epochs::FIELD.id.to_string());
    let current = |app: &App| app.settings.draft().unwrap().workflows.train.request.epochs;
    let initial = current(&app);
    select(&mut shell, &app, &id);
    assert_eq!(shell.focused(&app), [Some(id.clone())]);
    shell.key(&mut app, Named::Backspace, false);
    assert_eq!(shell.field(&app, id.clone()), "");
    for invalid in ["-", "0", "-1", "2147483648", "invalid"] {
        select(&mut shell, &app, &id);
        shell.event(
            &mut app,
            Event::InputMethod(input_method::Event::Commit(invalid.into())),
        );
        shell.key(&mut app, Named::Enter, false);
        assert_eq!(current(&app), initial);
        assert!(!app.settings.has_local_edits());
    }
    shell.focus(&app, model_card::chooser_id(FeatureId::Train));
    assert_eq!(current(&app), initial);
    select(&mut shell, &app, &id);
    paste(&mut shell, &mut app, "37");
    shell.key(&mut app, Named::Enter, false);
    assert_eq!(current(&app), 37);
    assert_eq!(shell.field(&app, id.clone()), "37");
    let Some((generation, 450)) = app.settings.state().debounce.pending() else {
        panic!("Epochs must use the settings owner's trailing deadline")
    };
    assert!(capture.try_recv().is_err());
    let mut saved = app.model.settings_snapshot.clone().unwrap();
    saved.revision += 1;
    saved.settingsstate = app.settings.draft().unwrap().clone();
    shell.reduce(
        &mut app,
        Message::Settings(settings::Message::DebounceElapsed(generation)),
    );
    let correlation = expect_update(&mut capture, 37);
    select(&mut shell, &app, &id);
    shell.type_char(&mut app, '4');
    shell.type_char(&mut app, '2');
    assert_eq!(current(&app), 42);
    assert!(app.settings.state().debounce.pending().is_some());
    shell.reduce(
        &mut app,
        Message::Workspace(crate::view::router::Message::Train(
            crate::view::train::Message::StartRequested,
        )),
    );
    assert!(app.model.primary_action_active(FeatureId::Train));
    assert!(app.settings.state().debounce.pending().is_none());
    assert!(capture.try_recv().is_err());
    app.reduce_reply(IntentReply {
        correlation,
        result: Ok(saved.into_application_transport_value()),
    });
    expect_update(&mut capture, 42);
    assert_eq!(current(&app), 42);
}

#[test]
fn a_field_edit_captured_before_dialog_reset_or_navigation_cannot_change_the_draft() {
    use crate::generated::settings_access::field_workflows::field_train::field_compiled_dataset_dir;
    use crate::view_model::notices::Origin;
    enum Interruption {
        Dialog,
        Reset,
        Navigation,
    }

    for interruption in [
        Interruption::Dialog,
        Interruption::Reset,
        Interruption::Navigation,
    ] {
        let (mut app, mut shell, mut capture) = fixture(FeatureId::Train);
        let before = app.settings.draft().unwrap().clone();
        select(
            &mut shell,
            &app,
            &widget::Id::from(field_epochs::FIELD.id.to_string()),
        );
        let input = Event::InputMethod(input_method::Event::Commit("37".into()));
        let messages = shell.widget_input(&app, &[(input, mouse::Cursor::Unavailable)]);
        let [edit @ Message::Workspace(crate::view::router::Message::Train(_))] =
            messages.as_slice()
        else {
            panic!("expected one captured Epochs edit, got {messages:?}");
        };
        match interruption {
            Interruption::Dialog => {
                app.open_dialog(field_compiled_dataset_dir::FIELD.id);
                assert!(
                    app.model
                        .has_pending(ApplicationIntentEndpoint::FileDialogOpen)
                );
                assert!(matches!(capture.try_recv(), Ok(CapturedRecord::Intent(_))));
            }
            Interruption::Reset => {
                assert!(
                    app.submit_intent(request::SettingsReset(SettingsResetRequest {}))
                        .is_some()
                );
                assert!(matches!(capture.try_recv(), Ok(CapturedRecord::Intent(_))));
            }
            Interruption::Navigation => {
                app.workspace.select(FeatureId::Validate);
                app.model.set_foreground_feature(FeatureId::Validate);
            }
        }
        let pending = app.model.pending_count();
        shell.reduce(&mut app, edit.clone());
        assert_eq!(app.settings.draft(), Some(&before));
        assert!(!app.settings.has_local_edits());
        assert_eq!(app.model.pending_count(), pending);
        assert!(capture.try_recv().is_err());
        assert_eq!(
            app.model.notices.latest().unwrap().origin,
            Origin::Editor(FeatureId::Train)
        );
    }
}

fn training_models() -> (App, Shell, Capture) {
    use crate::generated::{TrainLaneMode, TrainModelSettings};
    let (mut app, shell, capture) = fixture(FeatureId::Train);
    let snapshot = app.model.settings_snapshot.as_mut().unwrap();
    snapshot.settingsstate.currentview = FeatureId::Train;
    let request = &mut snapshot.settingsstate.workflows.train.request;
    request.lanes = 2;
    request.laneconfiguration.mode = TrainLaneMode::Independent;
    request.laneconfiguration.models = [7, 11]
        .map(|modelid| TrainModelSettings {
            modelid,
            seed: modelid,
            recipe: request.recipe.clone(),
            coefficient: 1.0,
        })
        .into();
    request.laneconfiguration.nextmodelid = 12;
    app.settings.install(snapshot);
    (app, shell, capture)
}

fn activate(shell: &mut Shell, app: &mut App, id: &'static str) {
    shell.reveal(app, id);
    shell.focus(app, id);
    assert_eq!(shell.focused(app), [Some(widget::Id::from(id))]);
    shell.key(app, Named::Enter, false);
}

#[test]
fn periodic_averaging_admits_round_edits_only_for_the_selected_cadence() {
    use crate::generated::{
        SettingsUpdateRequest, TrainLaneMode, TrainMergeCadence,
        constraint_trainlaneconfigurationmergerounds,
    };
    let (mut app, mut shell, mut capture) = training_models();
    let mut saved = app.model.settings_snapshot.clone().unwrap();
    let mut accept = |app: &mut App, cadence, rounds| {
        let lanes = &mut saved
            .settingsstate
            .workflows
            .train
            .request
            .laneconfiguration;
        lanes.mode = TrainLaneMode::PeriodicAveraging;
        lanes.mergecadence = cadence;
        lanes.mergerounds = rounds;
        assert_eq!(
            app.settings
                .draft()
                .unwrap()
                .workflows
                .train
                .request
                .laneconfiguration,
            *lanes
        );
        let correlation = expect_request(
            &mut capture,
            crate::generated::request::SettingsUpdate(SettingsUpdateRequest {
                updates: vec![],
                laneconfiguration: Some(lanes.clone()),
                trainingmodelcount: None,
            }),
        );
        saved.revision += 1;
        app.reduce_reply(IntentReply {
            correlation,
            result: Ok(saved.clone().into_application_transport_value()),
        });
        assert!(!app.settings.has_local_edits());
    };
    let rounds = constraint_trainlaneconfigurationmergerounds()
        .stable_field_id
        .to_string();
    let id = widget::Id::from(rounds.clone());
    let before = shell.inspect(&app);
    assert!(before.region_width("train.merge.Rounds").is_none());
    assert!(before.private_field_bounds(Some(&rounds)).is_none());

    activate(&mut shell, &mut app, "train.mode.PeriodicAveraging");
    accept(&mut app, TrainMergeCadence::Epoch, 1);
    assert_eq!(shell.label(&app, "train.merge.Epoch"), "Each epoch");
    assert_eq!(shell.label(&app, "train.merge.Rounds"), "Every N rounds");
    shell.reveal(&mut app, id.clone());
    select(&mut shell, &app, &id);
    shell.type_char(&mut app, '4');
    assert!(!app.settings.has_local_edits());
    assert_eq!(shell.field(&app, id.clone()), "1");

    activate(&mut shell, &mut app, "train.merge.Rounds");
    accept(&mut app, TrainMergeCadence::Rounds, 1);
    select(&mut shell, &app, &id);
    shell.type_char(&mut app, '7');
    accept(&mut app, TrainMergeCadence::Rounds, 7);
    activate(&mut shell, &mut app, "train.merge.Epoch");
    accept(&mut app, TrainMergeCadence::Epoch, 7);
    assert_eq!(shell.field(&app, id), "7");
}

#[test]
fn recipe_scope_keeps_optimizer_toggles_and_reset_on_the_selected_model() {
    use crate::generated::TrainOptimizerKind;
    fn request(app: &App) -> &crate::generated::TrainRequest {
        &app.settings.draft().unwrap().workflows.train.request
    }
    let (mut app, mut shell, _capture) = training_models();
    let global = request(&app).recipe.clone();
    crate::gui_inspector::parity::at_sample(std::time::Duration::from_secs(1), || {
        activate(&mut shell, &mut app, "train.recipe.options");
        activate(&mut shell, &mut app, "train.recipe.model.11");
        assert_eq!(app.settings.state().recipe_model, Some(11));
        activate(&mut shell, &mut app, "train.recipe.optimizer.SGD");
        activate(&mut shell, &mut app, "train.recipe.nesterov");
        let models = &request(&app).laneconfiguration.models;
        assert_eq!(models[0].recipe, global);
        assert_eq!(models[1].recipe.optimizer, TrainOptimizerKind::SGD);
        assert!(models[1].recipe.nesterov);
        activate(&mut shell, &mut app, "train.recipe.reset");
        assert!(!request(&app).laneconfiguration.models[1].recipe.nesterov);
        activate(&mut shell, &mut app, "train.recipe.global");
        assert_eq!(app.settings.state().recipe_model, None);
        assert_eq!(request(&app).recipe, global);
    });
}

#[test]
fn tensor_storage_exposes_the_raw_backend_and_each_shard_destination() {
    use crate::generated::{
        CompileBackend, CompileFormat, constraint_workflowstraincompileoutputdestinations,
    };
    const RAW: &str = "train.dataset.tensor.raw";
    let (mut app, mut shell, _capture) = fixture(FeatureId::Train);
    let snapshot = app.model.settings_snapshot.as_mut().unwrap();
    let storage = &mut snapshot.settingsstate.workflows.train.compileoutput;
    storage.format = CompileFormat::Legacy12;
    storage.backend = CompileBackend::File;
    storage.shards = 2;
    app.settings.install(snapshot);
    crate::gui_inspector::parity::at_sample(std::time::Duration::from_secs(1), || {
        activate(&mut shell, &mut app, "train.dataset.options");
        assert!(shell.inspect(&app).region_width(RAW).is_none());
        activate(&mut shell, &mut app, "train.dataset.tensor");
        activate(&mut shell, &mut app, RAW);
        let storage = &app.settings.draft().unwrap().workflows.train.compileoutput;
        assert_eq!(storage.format, CompileFormat::Tensor13);
        assert_eq!(storage.backend, CompileBackend::RawRegion);
        let display = shell.inspect(&app);
        let field = constraint_workflowstraincompileoutputdestinations().stable_field_id;
        for index in 0..=2 {
            let id = format!("{field}.{index}");
            assert_eq!(display.private_field_bounds(Some(&id)).is_some(), index < 2);
        }
        assert!(
            display
                .texts()
                .any(|text| text.contains("/dev/mmltk-nvme-"))
        );
    });
}
