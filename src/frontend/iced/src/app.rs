use iced::{Subscription, Task};

use crate::fluent_theme::{Element, Theme};
#[cfg(test)]
use crate::generated::VisualExtent;
use crate::generated::{
    AnnotationOpen, AnnotationSave, ExploreNavigate, ExploreNavigation, ExploreOpen, ExploreSelect,
    ExploreViewportUpdate, FeatureId, FileDialogOpen, SettingsResetRequest, Train, request,
};
use crate::message::Message;
use crate::presentation_surface::{FrameReady, Surface};
#[cfg(test)]
use crate::protocol::client_records::Intent;
use crate::protocol::{Bootstrap, IntentReply, SystemEvent};
use crate::transport::{TransportConfig, TransportEvent};
use crate::transport_connection::Connection;
use crate::view::settings::{EditCadence, EditSchedule};
use crate::view_model::{ApplicationIntentEndpoint, ApplicationModel, UiError};

/// Admission and settlement of image imports and annotation review actions.
mod annotation;
/// Reconciliation of Explore edits, viewer navigation and viewport delivery.
mod explore;
/// Model artifact selection and preparation shared across workflows.
pub(crate) mod model_selection;
/// Window and surface transitions for retained frames and gallery handoffs.
pub mod presentation;
#[cfg(test)]
mod request_tests;
/// Settings synchronization, edit scheduling and picker admission.
mod settings;
/// Modal arbitration and application status interactions.
mod status;
#[cfg(test)]
mod surface_input_tests;
/// Peer lifecycle, intent submission and reduction of incoming messages.
mod transport;
/// Workflow preparation, execution and cancellation from workspace actions.
mod workflows;

/// Iced application state shared by the event reducer, subscriptions and view.
pub struct App {
    /// Page-supplied transport and diagnostic options captured at startup.
    config: TransportConfig,
    /// Current outbound peer, absent until a connection is installed.
    connection: Option<Connection>,
    /// Generation identifying which connection may settle asynchronous callbacks.
    peer_generation: u64,
    /// Application state projected from native replies, events and pending interactions.
    pub model: ApplicationModel,
    /// Owner of displayed surfaces and pending frame transitions.
    presentation: presentation::Controller,
    /// Whether a phone start is waiting for its prerequisites.
    phone_start_pending: bool,
    /// Pending annotation import waiting for a matching held Live image.
    live_annotation: Option<annotation::LiveImport>,
    /// Retained feature components and current workspace route.
    workspace: crate::view::router::Router,
    /// Local settings draft, layout preferences and scheduling state.
    settings: crate::view::settings::Component,
    /// File chooser state shared by settings and artifact selection.
    picker: crate::view::file_dialog::Component,
    /// Retained UI state for diagnostic controls.
    diagnostics: crate::view::diagnostics::Component,
    /// Status panel and modal interaction state.
    status: crate::view::status::Component,
    /// Interaction version observed by integration control.
    interaction_revision: u64,
    /// Optional driver for automated interaction with the running application.
    integration: Option<crate::integration_control::Controller>,
}

/// Initialize diagnostics and disconnected application state, leaving initial work to
/// subscriptions.
pub fn boot() -> (App, Task<Message>) {
    let config = TransportConfig::from_page();
    #[cfg(target_arch = "wasm32")]
    if config.inspector {
        crate::gui_inspector::parity::configure();
    }
    crate::presentation_surface::initialize_diagnostics(config.surface_trace, config.pixel_trace);
    #[cfg(target_arch = "wasm32")]
    std::panic::set_hook(Box::new(|panic| {
        if crate::presentation_surface::surface_trace_enabled() {
            if let Ok(message) =
                js_sys::JSON::stringify(&wasm_bindgen::JsValue::from_str(&panic.to_string()))
                && let Some(message) = message.as_string()
            {
                crate::presentation_surface::emit_surface_trace(&format!(
                    "{{\"event\":\"iced.panic\",\"message\":{message}}}"
                ));
                return;
            }
        }
        web_sys::console::error_1(&wasm_bindgen::JsValue::from_str(&format!(
            "fatal: Iced panic: {panic}"
        )));
    }));
    crate::integration_control::initialize_reporting(
        (config.integration && config.surface_trace)
            || crate::gui_inspector::parity::elapsed().is_some(),
        config.integration_pixel_fixture,
    );
    let integration = config.integration.then(|| {
        let mut controller = crate::integration_control::Controller::new(
            true,
            config.integration_window_close,
            config.integration_dataset_source.clone(),
            config.integration_compiled_directory.clone(),
            config.integration_resolution.clone(),
            config.integration_viewer_scenario.clone(),
        );
        controller.configure_session(
            &config.integration_viewer_scenario,
            config.integration_square_source.clone(),
            config.integration_square_compiled.clone(),
        );
        controller
    });
    (
        App {
            config,
            connection: None,
            peer_generation: 0,
            model: ApplicationModel::default(),
            presentation: presentation::Controller::default(),
            phone_start_pending: false,
            live_annotation: None,
            workspace: crate::view::router::Router::default(),
            settings: crate::view::settings::Component::default(),
            picker: Default::default(),
            diagnostics: crate::view::diagnostics::Component::default(),
            status: crate::view::status::Component::default(),
            interaction_revision: 0,
            integration,
        },
        Task::none(),
    )
}

/// Activate the settings layout and choose the draft theme, defaulting to dark.
pub fn theme(app: &App) -> Theme {
    app.settings.activate_layout();
    crate::fluent_theme::app_theme(
        app.settings
            .draft()
            .as_ref()
            .is_none_or(|draft| draft.ui.darkmode),
    )
}

/// Return the currently applied UI scale factor.
pub fn scale_factor(app: &App) -> f32 {
    app.settings.applied_scale()
}

/// Combine application event sources and feature-specific input while leaving redraws in the window
/// loop.
pub fn subscription(app: &App) -> Subscription<Message> {
    Subscription::batch([
        app.settings.state().subscription().map(Message::Settings),
        if app.workspace.active() == FeatureId::Live {
            app.workspace
                .live()
                .subscription()
                .map(crate::view::router::Message::Live)
                .map(Message::Workspace)
        } else {
            Subscription::none()
        },
        crate::gui_inspector::subscription(app.config.inspector).map(Message::Inspector),
        crate::view::status::environment::subscription().map(Message::Status),
        crate::transport::subscription(app.config.clone()).map(Message::Transport),
        iced::window::events().filter_map(|(_, event)| {
            // Retained workspace cadence stays in the widget/window loop.
            // A browser redraw does not coordinate with native snapshots.
            (!matches!(event, iced::window::Event::RedrawRequested(_)))
                .then_some(Message::Window(event))
        }),
        crate::presentation_surface::subscription()
            .map(presentation::Message::Surface)
            .map(Message::Presentation),
        app.integration
            .as_ref()
            .map_or_else(Subscription::none, |integration| {
                integration.subscription().map(Message::Integration)
            }),
        if app.workspace.active() == crate::generated::FeatureId::Annotate
            && !app.modal_active()
            && !app.status.open
        {
            crate::view::annotation::shortcuts().map(|message| {
                Message::Workspace(crate::view::router::Message::Annotation(message))
            })
        } else {
            Subscription::none()
        },
    ])
}

/// Reduce one application message and return any resulting Iced tasks.
///
/// Pass the same application state to the next update and view. Run the returned
/// task through Iced so follow-up messages re-enter the same update loop.
pub fn update(app: &mut App, message: Message) -> Task<Message> {
    let previous_interaction = (app.status.open, app.modal_surface(), app.workspace.active());
    let previous_surface = app.presentation.surface();
    let background_live_update = matches!(
        &message,
        Message::Presentation(presentation::Message::Surface(
            crate::presentation_surface::Notification::Drawn
        ))
    ) || matches!(
        &message,
        Message::Transport(TransportEvent::SystemEvent(record))
            if matches!(record.event, crate::generated::ApplicationEvent::LiveLiveTelemetry(_))
    );
    let mut task = Task::none();
    match message {
        Message::Transport(event) => task = app.on_transport(event),
        Message::Window(event) => task = app.on_window(event),
        Message::Presentation(message) => task = app.on_presentation(message),
        Message::ExploreWritable {
            peer_generation,
            result,
        } => task = app.on_explore_writable(peer_generation, result),
        Message::Workspace(message) => {
            if let Some(integration) = app.integration.as_ref() {
                integration.observe_workspace_message(|| (&message, app.workspace.active()));
            }
            task = app.on_workspace(message);
        }
        Message::ModelSelection(workflow, action) => {
            task = app.on_model_selection(workflow, action)
        }
        Message::FileDialog(message) => task = app.on_file_dialog(message),
        Message::Settings(message) => task = app.on_settings(message),
        Message::SystemInfo(message) => task = app.on_system_info(message),
        Message::Status(message) => task = app.on_status(message),
        Message::DuplicateKey { component, site } => {
            app.model.notices.blocked_list(component, site)
        }
        Message::Diagnostics(message) => {
            if app.settings.state().diagnostics_visible() && !app.modal_active() && !app.status.open
            {
                app.diagnostics.update(message);
            }
        }
        Message::Integration(message) => {
            if app
                .integration
                .as_ref()
                .is_none_or(|integration| !integration.accepts_message(&message))
            {
                return Task::none();
            }
            if let Some(integration) = app.integration.as_mut()
                && let Some(message) = integration.update(message)
            {
                task = app.on_workspace(crate::view::router::Message::Train(message));
            }
        }
        Message::Inspector(message) => {
            return if app.config.inspector {
                crate::gui_inspector::update(
                    message,
                    app.settings.applied_scale(),
                    app.interaction_revision,
                    &app.model,
                )
                .map(Message::Inspector)
            } else {
                Task::none()
            };
        }
    }
    if previous_interaction.1 == crate::view::modal::Surface::Page && app.modal_active() {
        app.status.close();
        app.status.focus = None;
    }
    if matches!(app.modal_surface(), crate::view::modal::Surface::FileDialog) {
        app.picker.observe(app.model.file_dialog.as_ref());
    } else {
        app.picker.observe(None);
    }
    if !app.settings.state().diagnostics_visible() {
        app.diagnostics.unmount();
    }
    let prediction_settings_task = app.settle_prediction_total();
    app.advance_start();
    app.reconcile_surface_frame();
    let surface = app.presentation.surface();
    let presentation_task = app
        .presentation
        .redraw(previous_surface)
        .map(Message::Presentation);
    let integration_task = if let Some(integration) = app.integration.as_mut() {
        let task = integration.advance(
            &app.model,
            app.settings.state(),
            app.settings.applied_scale(),
            &app.workspace,
            app.workspace.active(),
            surface,
            app.status.open,
        );
        if let Some(connection) = app.connection.as_mut() {
            integration.publish_control(connection);
        }
        task
    } else {
        Task::none()
    };
    let model = displayed_model(&app.model, app.integration.as_ref());
    let notices = &model.notices;
    if let Some(control) = app.status.sync(notices) {
        app.interaction_revision = app.interaction_revision.saturating_add(1);
        task = Task::batch([task, iced::widget::operation::focus(control.id())]);
    }
    let interaction = (app.status.open, app.modal_surface(), app.workspace.active());
    if interaction != previous_interaction {
        app.interaction_revision = app.interaction_revision.saturating_add(1);
    }
    let foreground = app.status.foreground(model, &app.settings);
    crate::view::status::environment::sync(&app.status, notices, foreground);
    let task = Task::batch([
        task,
        prediction_settings_task,
        presentation_task,
        integration_task,
    ]);
    if background_live_update
        && app.workspace.active() == FeatureId::Live
        && surface.is_some_and(|surface| surface.frame.is_some())
        && surface == previous_surface
        && interaction == previous_interaction
        && app.model.live_snapshot.as_ref().is_some_and(|state| {
            state.running
                && !state.cancellationrequested
                && state.hold == crate::generated::LiveHoldPhase::Following
        })
    {
        // A newer offer can share this update's layout pass. If capture
        // pauses, still present the updated UI within two 60 Hz frames.
        task.with_redraw_request(iced::window::RedrawRequest::At(
            iced::time::Instant::now() + std::time::Duration::from_millis(33),
        ))
    } else {
        task
    }
}
#[cfg(test)]
mod route_tests {
    use super::*;
    use crate::application_codec::IntoApplicationValue;

    #[test]
    fn ambiguous_list_identity_reaches_the_surface_owner() {
        let mut app = installed_app();
        let _ = update(
            &mut app,
            Message::DuplicateKey {
                component: "Table",
                site: 7,
            },
        );
        assert!(app.model.notices.rows().any(|notice| notice.origin
            == crate::view_model::notices::Origin::Presentation
            && notice.detail.contains("Table list 7")));
    }

    pub(super) fn installed_app() -> App {
        let (mut app, task) = boot();
        drop(task);
        let snapshots = crate::generated::application_snapshot_defaults()
            .expect("generated defaults")
            .into_iter()
            .map(|fact| fact.value)
            .collect();
        app.model
            .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, snapshots)
            .expect("bootstrap");
        let settings = app.model.settings_snapshot.as_ref().expect("Settings");
        app.settings.install(settings);
        app.workspace.bootstrap_components(&app.model);
        app.workspace
            .rebase(settings.settingsstate.currentview, &mut app.model);
        app
    }

    #[test]
    fn navigation_reduces_to_domain_page_outcomes() {
        use crate::view::router::Message as Action;
        use crate::view::status::{Control, Message as StatusMessage, Opening};
        let mut app = installed_app();
        let (connection, mut capture) = Connection::test_channel();
        app.connection = Some(connection);
        for feature in crate::generated::FEATURE_ID_VALUES {
            app.workspace.select(*feature);
            let revision = app.interaction_revision;
            drop(app.on_workspace(Action::Navigation(*feature)));
            assert_eq!(app.workspace.active(), *feature);
            assert_eq!(app.interaction_revision, revision);
            assert!(!app.settings.has_local_edits());
            capture.expect_empty();
        }
        app.workspace.select(FeatureId::Train);
        drop(app.on_status(StatusMessage::Activate(
            Control::Settings,
            Opening::Keyboard,
        )));
        assert!(app.settings.is_open());
        drop(app.on_workspace(Action::Navigation(FeatureId::Explore)));
        assert_eq!(app.workspace.active(), FeatureId::Train);
        drop(app.on_settings(crate::view::settings::Message::Close));
        drop(app.on_workspace(Action::Navigation(FeatureId::Explore)));
        assert_eq!(app.workspace.active(), FeatureId::Explore);
        assert_eq!(
            app.settings.draft().unwrap().currentview,
            FeatureId::Explore
        );
    }

    #[test]
    fn delivered_edits_rearm_only_their_editor_and_inactive_live_remains_silent() {
        use crate::view::{live, router::Message as Action, validate};
        use crate::view_model::notices::Origin;
        let mut app = installed_app();
        app.workspace.select(FeatureId::Validate);
        let rejected = |app: &mut App| {
            for editor in [FeatureId::Validate, FeatureId::Live] {
                app.model.report_error(
                    Origin::Editor(editor),
                    UiError::invalid("invalid editor field"),
                );
            }
        };
        rejected(&mut app);
        app.model.notices.dismiss_all();
        let before = app
            .settings
            .draft()
            .unwrap()
            .workflows
            .live
            .display
            .confidence;
        drop(
            app.on_workspace(Action::Live(live::Message::Confidence(if before == 0.25 {
                0.5
            } else {
                0.25
            }))),
        );
        assert_eq!(
            app.settings
                .draft()
                .unwrap()
                .workflows
                .live
                .display
                .confidence,
            before
        );
        assert!(!app.settings.has_local_edits());
        use crate::generated::settings_access::{
            ValidateDraft, field_workflows::field_validate::field_request::field_lanes,
        };
        let input = ValidateDraft::new(
            app.settings.draft().unwrap(),
            true,
            app.settings.state().scope(),
        );
        let action = crate::studio::validation_settings::Action::Edit(
            crate::view::settings::EditCadence::Debounced,
            input.bind(field_lanes::FIELD).edit(2),
        );
        drop(app.on_workspace(Action::Validate(validate::Message::Settings(action))));
        assert_eq!(
            app.settings
                .draft()
                .unwrap()
                .workflows
                .validate
                .request
                .lanes,
            2
        );
        rejected(&mut app);
        assert_eq!(app.model.notices.len(), 1);
        assert_eq!(
            app.model.notices.latest().unwrap().origin,
            Origin::Editor(FeatureId::Validate)
        );
    }

    fn settings_event(app: &mut App, snapshot: crate::generated::SettingsUiState) {
        app.reduce_event(SystemEvent {
            state_revision: 0,
            delivery: crate::generated::EventDelivery::Critical,
            event: crate::generated::ApplicationEvent::SettingsSettingsChanged(
                crate::generated::SettingsChanged { snapshot },
            ),
        });
    }

    fn reset_ordering_fixture(app: &mut App) -> (u64, crate::generated::SettingsUiState) {
        let mut current = app.model.settings_snapshot.clone().expect("Settings");
        current.revision += 1;
        let constraint = crate::generated::constraint_uiuiscale();
        let minimum = constraint.minimum.unwrap() as f32;
        let maximum = constraint.maximum.unwrap() as f32;
        current.settingsstate.ui.uiscale = minimum;
        settings_event(app, current);
        assert_eq!(scale_factor(app), minimum);

        drop(app.on_settings(crate::view::settings::Message::UiScaleChanged(maximum)));
        assert_eq!(app.settings.draft().unwrap().ui.uiscale, maximum);
        assert_eq!(scale_factor(app), minimum);

        let correlation = app
            .model
            .begin_intent(ApplicationIntentEndpoint::SettingsReset)
            .unwrap();
        let mut reset = app.model.settings_snapshot.clone().expect("Settings");
        reset.revision += 1;
        reset.settingsstate.ui.uiscale = 1.0;
        (correlation, reset)
    }

    fn settings_reply(
        app: &mut App,
        correlation: u64,
        snapshot: crate::generated::SettingsUiState,
    ) {
        app.reduce_reply(IntentReply {
            correlation,
            result: Ok(snapshot.into_application_transport_value()),
        });
    }

    #[test]
    fn obsolete_integration_message_cannot_advance_the_current_scenario() {
        let mut app = installed_app();
        app.model.window_width = 640;
        app.model.window_height = 480;
        app.integration = Some(crate::integration_control::Controller::new(
            true,
            false,
            "source".into(),
            "compiled".into(),
            "512".into(),
            "atlas".into(),
        ));
        let task = update(
            &mut app,
            Message::Integration(crate::integration_control::Message::Scoped {
                generation: 0,
                receipt: None,
                message: Box::new(crate::integration_control::Message::Advance),
            }),
        );
        assert_eq!(task.units(), 0);
        // A current continuation does have work: the obsolete one must not run it.
        let task = update(
            &mut app,
            Message::Integration(crate::integration_control::Message::Advance),
        );
        assert!(task.units() > 0);
    }

    fn fps_app() -> App {
        let mut app = installed_app();
        let mut settings = app.model.settings_snapshot.clone().unwrap();
        settings.revision += 1;
        settings.settingsstate.ui.showworkspaceperformance = true;
        settings_event(&mut app, settings);
        app.integration = Some(crate::integration_control::Controller::new(
            false,
            false,
            String::new(),
            String::new(),
            String::new(),
            String::new(),
        ));
        app
    }

    fn fps_outcome(
        message: &mut crate::integration_control::Message,
        outcome: crate::integration_control::FpsPixelOutcome,
    ) {
        use crate::integration_control::Message as Integration;
        let Integration::Scoped { message, .. } = message else {
            panic!("scenario completion");
        };
        let Integration::ProbeCompleted { message, .. } = message.as_mut() else {
            panic!("owned completion");
        };
        **message = Integration::WorkspaceFpsPixels(outcome);
    }

    fn apply_fps_restoration(app: &mut App, task: Task<Message>, baseline: bool) {
        use iced::futures::StreamExt;
        let mut actions =
            iced_runtime::task::into_stream(task).expect("completion must schedule restoration");
        let action = iced::futures::executor::block_on(actions.next()).unwrap();
        let iced_runtime::Action::Output(Message::Settings(message)) = action else {
            panic!("completion must directly return the ordinary settings operation");
        };
        assert!(
            matches!(message, crate::view::settings::Message::PerformanceChanged(value) if value == baseline)
        );
        // Process the returned application task, without another redraw or input.
        drop(update(app, Message::Settings(message)));
        assert_eq!(
            app.settings.draft().unwrap().ui.showworkspaceperformance,
            baseline
        );
        assert!(app.settings.state().has_local_edits());
    }

    #[test]
    fn fps_canvas_completion_drives_restoration_through_the_application_guard() {
        use crate::integration_control::{FpsPixelOutcome, ProbeFixture};
        for baseline in [false, true] {
            for failed in [false, true] {
                let mut app = fps_app();
                let mut fixture = ProbeFixture::new("square");
                let mut completion = fixture
                    .prepare_app_fps(&app.model, app.settings.state(), baseline, true)
                    .unwrap();
                if failed {
                    fps_outcome(&mut completion, FpsPixelOutcome::Failed);
                }
                std::mem::swap(app.integration.as_mut().unwrap(), &mut fixture.controller);
                let task = update(&mut app, Message::Integration(completion));
                apply_fps_restoration(&mut app, task, baseline);
            }
        }
    }

    #[test]
    fn disabling_fps_diagnostics_wakes_restoration_with_or_without_a_capture() {
        use crate::integration_control::{self, FpsPixelOutcome, ProbeFixture};
        for baseline in [false, true] {
            // Deliver either cancellation first to prove exactly one restoration.
            for callback_first in [None, Some(false), Some(true)] {
                let mut app = fps_app();
                let mut fixture = ProbeFixture::new("square");
                let mut callback = fixture.prepare_app_fps(
                    &app.model,
                    app.settings.state(),
                    baseline,
                    callback_first.is_some(),
                );
                let stale_pixels = callback.clone();
                if let Some(message) = &mut callback {
                    fps_outcome(message, FpsPixelOutcome::Cancelled);
                }
                std::mem::swap(app.integration.as_mut().unwrap(), &mut fixture.controller);
                integration_control::initialize_reporting(false, false);
                // This is the real disable notification, captured before diagnostic
                // receipt retirement. No synthetic Advance rescues the driver.
                let disabled = fixture
                    .receiver
                    .try_recv()
                    .expect("disable must wake the scenario");
                if let Some(stale_pixels) = stale_pixels {
                    assert_eq!(
                        update(&mut app, Message::Integration(stale_pixels)).units(),
                        0
                    );
                }
                let (first, second) = if callback_first == Some(true) {
                    (callback.take().unwrap(), Some(disabled))
                } else {
                    (disabled, callback)
                };
                let task = update(&mut app, Message::Integration(first));
                apply_fps_restoration(&mut app, task, baseline);
                if let Some(second) = second {
                    assert_eq!(update(&mut app, Message::Integration(second)).units(), 0);
                }
            }
        }
    }

    #[test]
    fn fps_cancellation_preserves_terminal_transport_failure() {
        use crate::integration_control::{self, ProbeFixture};
        let mut app = fps_app();
        let mut fixture = ProbeFixture::new("square");
        assert!(
            fixture
                .prepare_app_fps(&app.model, app.settings.state(), false, false)
                .is_none()
        );
        std::mem::swap(app.integration.as_mut().unwrap(), &mut fixture.controller);
        app.model.report_error(
            crate::view_model::notices::Origin::Protocol,
            UiError::protocol("terminal transport closed"),
        );
        integration_control::initialize_reporting(false, false);
        let cancelled = fixture.receiver.try_recv().unwrap();
        assert_eq!(update(&mut app, Message::Integration(cancelled)).units(), 0);
        assert!(
            !app.integration
                .as_ref()
                .unwrap()
                .accepts_message(&integration_control::Message::Advance)
        );
        assert_eq!(
            app.model.notices.latest().unwrap().detail,
            "terminal transport closed"
        );
    }

    #[test]
    fn stale_settings_event_does_not_rollback_optimistic_navigation() {
        let mut app = installed_app();
        let mut installed = app.model.settings_snapshot.clone().expect("Settings");
        installed.revision += 2;
        installed.settingsstate.currentview = FeatureId::Train;
        settings_event(&mut app, installed.clone());
        app.workspace.select(FeatureId::Export);

        installed.revision -= 1;
        settings_event(&mut app, installed);
        assert_eq!(app.workspace.active(), FeatureId::Export);
    }

    #[test]
    fn rapid_navigation_keeps_the_last_selection_through_both_settings_deliveries() {
        for event_first in [true, false] {
            let mut app = installed_app();
            let (connection, mut capture) = Connection::test_channel();
            app.connection = Some(connection);
            let mut snapshot = app.model.settings_snapshot.clone().unwrap();
            drop(app.transition_page(FeatureId::Validate));
            drop(app.transition_page(FeatureId::Train));
            for selected in [FeatureId::Validate, FeatureId::Train] {
                let [update, _] = capture.take_unique_intents([
                    ApplicationIntentEndpoint::SettingsUpdate,
                    ApplicationIntentEndpoint::PresentationSelect,
                ]);
                let correlation = update.expect("queued navigation").correlation;
                snapshot.revision += 1;
                snapshot.settingsstate.currentview = selected;
                for event in [event_first, !event_first] {
                    if event {
                        settings_event(&mut app, snapshot.clone());
                    } else {
                        settings_reply(&mut app, correlation, snapshot.clone());
                    }
                    assert_eq!(app.workspace.active(), FeatureId::Train);
                }
            }
            assert!(!app.settings.has_local_edits());
            assert_eq!(app.settings.draft().unwrap().currentview, FeatureId::Train);
        }
    }

    #[test]
    fn newly_installed_settings_route_acknowledgement_rebases_router() {
        let mut app = installed_app();
        app.workspace.select(FeatureId::Export);
        let mut installed = app.model.settings_snapshot.clone().expect("Settings");
        installed.revision += 1;
        installed.settingsstate.currentview = FeatureId::Validate;
        settings_event(&mut app, installed);
        assert_eq!(app.workspace.active(), FeatureId::Validate);
    }

    #[test]
    fn failed_settings_save_rebases_route_to_authoritative_settings() {
        let mut app = installed_app();
        app.workspace.select(FeatureId::Export);
        app.settings
            .state_mut()
            .edit(EditCadence::Immediate, |draft| {
                crate::generated::edit_currentview(draft, FeatureId::Export)
            })
            .unwrap();
        assert!(app.settings.state_mut().take_request([true; 3]).is_some());
        let correlation = app
            .model
            .begin_intent(ApplicationIntentEndpoint::SettingsUpdate)
            .unwrap();
        app.reduce_reply(IntentReply {
            correlation,
            result: Err(crate::protocol::ApplicationError {
                category: crate::generated::ApplicationErrorCategory::Failed,
                detail: "settings rejected".into(),
            }),
        });
        assert_eq!(
            app.workspace.active(),
            app.model
                .settings_snapshot
                .as_ref()
                .unwrap()
                .settingsstate
                .currentview
        );
        assert!(!app.settings.has_local_edits());
    }

    #[test]
    fn accepted_detail_preference_survives_route_and_peer_restoration() {
        use crate::generated::{ApplicationIntentEndpoint, ApplicationSnapshot};
        use crate::presentation_surface::{self, ExploreDisplay};
        for delivery in 0..4 {
            let lost_reply = delivery == 2;
            presentation_surface::reset_test_releases();
            let (model, input_frame) = crate::view_model::test_support::explore_presentation();
            let mut app = installed_app();
            app.model = model;
            app.workspace.select(FeatureId::Explore);
            let mut source = crate::view_model::test_support::offered_explore();
            source.frame.content.y = 120;
            source.frame.content.height = 240;
            source.frame.sourceextent.height = 240;
            let product = crate::view_model::test_support::upscale_frame(&source.frame, 2);
            let (width, height) = (product.extent.width, product.extent.height);
            let crop = [
                product.content.x,
                product.content.y,
                product.content.width,
                product.content.height,
            ];
            let frame = crate::view_model::test_support::physical_frame(
                crate::generated::presentation_source_session(product.source.kind),
                2,
                6,
                width,
                height,
            );
            let bytes =
                crate::view_model::test_support::encode_explore_detail(source, Some(product));
            presentation_surface::metadata::retire(input_frame);
            presentation_surface::metadata::install(frame, width, height, 6, &bytes).unwrap();
            assert!(presentation_surface::accept_publication(frame));
            let surface = presentation_surface::metadata::surface(frame).unwrap();
            let Some(ExploreDisplay::Detail(_, content)) =
                presentation_surface::explore_display(Some(surface))
            else {
                panic!("paired detail fixture");
            };
            assert!(!app.workspace.explore().state().detail_original(&content));
            let (connection, mut capture) = crate::transport_connection::Connection::test_channel();
            app.connection = Some(connection);
            app.workspace
                .explore_editor()
                .state_mut()
                .choose_detail_original(true);
            drop(app.on_explore(crate::view::explore::Outcome::DetailUpdated(
                crate::generated::ExploreDetailUpdate {
                    showoriginaldimensions: true,
                },
            )));
            let [detail, _] = capture.take_unique_intents([
                ApplicationIntentEndpoint::ExploreUpdateDetail,
                ApplicationIntentEndpoint::UpscaleStart,
            ]);
            let correlation = detail.expect("ordinary detail submission").correlation;
            assert_eq!(
                app.model.pending_intent(correlation),
                Some(ApplicationIntentEndpoint::ExploreUpdateDetail)
            );
            let mut accepted = app.model.explore.snapshot.clone().unwrap();
            accepted.revision += 1;
            accepted.detail.showoriginaldimensions = true;
            if !lost_reply {
                if matches!(delivery, 1 | 3) {
                    drop(app.transition_page(FeatureId::Train));
                }
                if delivery == 3 {
                    drop(app.transition_page(FeatureId::Explore));
                    assert_eq!(
                        app.model.pending_intent(correlation),
                        Some(ApplicationIntentEndpoint::ExploreUpdateDetail)
                    );
                    let original = app.workspace.explore().state().detail_original(&content);
                    assert!(original);
                    assert_eq!(
                        content.configure_surface(surface, original, 0).crop,
                        Some(crop)
                    );
                }
                app.reduce_reply(IntentReply {
                    correlation,
                    result: Ok(accepted.clone().into_application_transport_value()),
                });
                if delivery == 0 {
                    drop(app.transition_page(FeatureId::Train));
                }
                drop(app.transition_page(FeatureId::Explore));
                assert!(app.workspace.explore().state().detail_original(&content));
            }
            app.retire_peer(UiError::transport("replacement peer"));
            let snapshots = crate::generated::application_snapshot_defaults()
                .unwrap()
                .into_iter()
                .map(|fact| match fact.value {
                    ApplicationSnapshot::Explore(_) => {
                        ApplicationSnapshot::Explore(accepted.clone())
                    }
                    ApplicationSnapshot::Settings(mut settings) => {
                        settings.settingsstate.currentview = FeatureId::Explore;
                        ApplicationSnapshot::Settings(settings)
                    }
                    value => value,
                })
                .collect();
            app.install_bootstrap(Bootstrap {
                input_epoch: 2,
                schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
                snapshots,
            });
            assert_eq!(app.workspace.active(), FeatureId::Explore);
            assert!(app.workspace.explore().state().detail_original(&content));
            assert!(!content.original_dimensions()); // Cached metadata remains immutable.
            let shown = content.configure_surface(
                surface,
                app.workspace.explore().state().detail_original(&content),
                0,
            );
            assert_eq!(shown.crop, Some(crop));
            presentation_surface::retire_publication(frame);
        }
    }

    #[test]
    fn reconnect_bootstrap_rebases_route_from_new_authoritative_settings() {
        let mut app = installed_app();
        app.workspace.select(FeatureId::Export);
        let snapshots = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .map(|fact| match fact.value {
                crate::generated::ApplicationSnapshot::Settings(mut settings) => {
                    settings.settingsstate.currentview = FeatureId::Validate;
                    crate::generated::ApplicationSnapshot::Settings(settings)
                }
                snapshot => snapshot,
            })
            .collect();
        app.install_bootstrap(Bootstrap {
            input_epoch: 1,
            schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
            snapshots,
        });
        assert_eq!(app.workspace.active(), FeatureId::Validate);
        assert_eq!(
            app.model.connection,
            crate::view_model::ConnectionState::Connected
        );
    }

    #[test]
    fn root_scale_factor_uses_applied_scale_until_slider_release() {
        let mut app = installed_app();
        let original = scale_factor(&app);
        let constraint = crate::generated::constraint_uiuiscale();
        let changed = constraint
            .minimum
            .map(|value| value as f32)
            .filter(|value| (*value - original).abs() > f32::EPSILON)
            .unwrap_or(constraint.maximum.unwrap() as f32);

        drop(app.on_settings(crate::view::settings::Message::UiScaleChanged(changed)));
        assert_eq!(app.settings.draft().unwrap().ui.uiscale, changed);
        assert_eq!(scale_factor(&app), original);

        drop(app.on_settings(crate::view::settings::Message::UiScaleReleased));
        assert_eq!(scale_factor(&app), changed);
    }

    #[test]
    fn settings_reset_settles_deferred_scale_when_event_arrives_before_reply() {
        let mut app = installed_app();
        let (correlation, reset) = reset_ordering_fixture(&mut app);

        settings_event(&mut app, reset.clone());
        assert_ne!(
            app.settings.draft().unwrap().ui.uiscale,
            reset.settingsstate.ui.uiscale
        );
        settings_reply(&mut app, correlation, reset.clone());

        assert_eq!(
            app.settings.draft().unwrap().ui.uiscale,
            reset.settingsstate.ui.uiscale
        );
        assert_eq!(scale_factor(&app), reset.settingsstate.ui.uiscale);
        assert!(!app.settings.has_local_edits());
    }

    #[test]
    fn settings_reset_settles_deferred_scale_when_reply_arrives_before_event() {
        let mut app = installed_app();
        let (correlation, reset) = reset_ordering_fixture(&mut app);

        settings_reply(&mut app, correlation, reset.clone());
        settings_event(&mut app, reset.clone());

        assert_eq!(
            app.settings.draft().unwrap().ui.uiscale,
            reset.settingsstate.ui.uiscale
        );
        assert_eq!(scale_factor(&app), reset.settingsstate.ui.uiscale);
        assert!(!app.settings.has_local_edits());
    }
}

/// Borrow the integration status projection when available or the live application model otherwise.
fn displayed_model<'a>(
    model: &'a ApplicationModel,
    integration: Option<&'a crate::integration_control::Controller>,
) -> &'a ApplicationModel {
    integration.map_or(model, |integration| integration.status_model(model))
}

/// Assemble the workspace and modal layers with optional integration controls.
pub fn view(app: &App) -> Element<'_, Message> {
    let content = crate::view::view(
        displayed_model(&app.model, app.integration.as_ref()),
        app.presentation.surface(),
        &app.diagnostics,
        &app.workspace,
        &app.settings,
        &app.status,
        &app.picker,
    );
    match &app.integration {
        Some(integration) => integration.view(content, &app.model),
        None => content,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::application_codec::IntoApplicationValue;
    use crate::generated::PresentationSourceKind;

    fn install_default_bootstrap(app: &mut App) {
        let snapshots = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .map(|snapshot| snapshot.value)
            .collect();
        app.install_bootstrap(Bootstrap {
            input_epoch: 1,
            schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
            snapshots,
        });
    }

    pub(super) fn saturated_connection() -> (Connection, crate::transport_connection::Capture) {
        let (mut connection, capture) = Connection::test_channel();
        for _ in 0..64 {
            assert_eq!(
                connection
                    .send_interaction(crate::protocol::client_records::ScheduledInteraction {
                        replaceable: false,
                        record: crate::generated::Interaction {
                            endpoint_id: crate::generated::ENDPOINT_Explore_UpdateViewport,
                            value: crate::application_codec::ByteBuffer(Vec::new()),
                        },
                    })
                    .unwrap(),
                crate::transport_connection::SendDisposition::Queued
            );
        }
        (connection, capture)
    }

    fn install_current_model_selection(app: &mut App) {
        let mut settings = app.model.settings_snapshot.clone().unwrap();
        settings.revision += 1;
        settings.settingsstate.workflows.train.modelsource =
            crate::generated::ModelSelectionSource::Canonical;
        settings.settingsstate.workflows.train.modelinput =
            crate::generated::ModelArtifactInputKind::Weights;
        app.reduce_event(SystemEvent {
            state_revision: 0,
            delivery: crate::generated::EventDelivery::Critical,
            event: crate::generated::ApplicationEvent::SettingsSettingsChanged(
                crate::generated::SettingsChanged { snapshot: settings },
            ),
        });
        let receipt = app
            .model
            .model_selection_receipt(
                crate::generated::FeatureId::Train,
                app.settings.draft().unwrap(),
            )
            .unwrap();
        let correlation = app.model.begin_model_select_intent(receipt).unwrap();
        app.model.reduce_reply(
            correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect({
                let mut snapshot = app.model.model_snapshot.clone().unwrap();
                snapshot.generation = snapshot.generation.checked_add(1).unwrap();
                snapshot.active = false;
                snapshot.selection.key = crate::generated::project_model_settings(
                    app.settings.draft().unwrap(),
                    crate::generated::FeatureId::Train,
                )
                .unwrap()
                .key;
                snapshot.selection.artifact = crate::generated::RFDETR_PRESET_CATALOG
                    .first()
                    .unwrap()
                    .canonicalweightfilename
                    .to_string();
                snapshot.terminal.outcome = crate::generated::ModelSelectionOutcome::Accepted;
                snapshot.terminal.detail.clear();
                snapshot
            })),
        );
        assert!(
            app.settings.draft().is_some_and(|draft| {
                app.model.model_selection_matches(draft, FeatureId::Train)
            })
        );
    }

    fn authoritative_explore_columns(app: &App) -> u32 {
        app.model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .explore
            .gallery_columns()
    }

    fn gallery_capacity(width: u32, height: u32) -> crate::generated::VisualExtent {
        crate::generated::VisualExtent { width, height }
    }

    fn install_ready_explore(app: &mut App, matching_count: u32) {
        install_default_bootstrap(app);
        let columns = authoritative_explore_columns(app);
        assert!(app.workspace.explore_editor().state_mut().measure_gallery(
            601.0,
            420.0,
            gallery_capacity(601, 420),
            columns
        ));
        let viewport = app
            .workspace
            .explore()
            .state()
            .measured_viewport(columns, 0, matching_count)
            .unwrap();
        let visible_count = matching_count.min(viewport.rowcount.saturating_mul(viewport.columns));
        let snapshot = app.model.explore.snapshot.as_mut().unwrap();
        snapshot.ready = true;
        snapshot.busy = false;
        snapshot.viewport = viewport;
        snapshot.order.matchingcount = matching_count;
        snapshot.order.visibleindices = (0..visible_count).collect();
    }

    fn reduce_explore_changed(app: &mut App, snapshot: crate::generated::ExploreSnapshot) {
        app.reduce_event(SystemEvent {
            state_revision: snapshot.revision,
            delivery: crate::generated::EventDelivery::LatestState,
            event: crate::generated::ApplicationEvent::ExploreExploreChanged(
                crate::generated::ExploreChanged { snapshot },
            ),
        });
    }

    #[test]
    fn application_boot_keeps_the_root_shell_small_and_disconnected() {
        let (app, task) = boot();
        drop(task);
        assert!(app.connection.is_none());
        assert_eq!(app.model.pending_count(), 0);
    }

    #[test]
    fn root_transport_connection_and_peer_loss_reset_the_application_boundary() {
        let (mut app, task) = boot();
        drop(task);
        let (sender, _receiver) = Connection::test_channel();

        app.peer_generation = u64::MAX;
        drop(app.on_transport(TransportEvent::Connected(sender.clone())));

        assert_eq!(app.peer_generation, 1);
        assert!(app.connection.is_some());
        assert_eq!(
            app.model.connection,
            crate::view_model::ConnectionState::AwaitingBootstrap
        );

        drop(app.on_transport(TransportEvent::Disconnected("peer lost".into())));

        assert!(sender.is_closed());
        drop(app.on_transport(TransportEvent::Disconnected("already retired".into())));
        drop(app.on_transport(TransportEvent::Bootstrap(Bootstrap {
            schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
            input_epoch: 1,
            snapshots: vec![],
        })));
        assert!(app.connection.is_none());
        assert_eq!(
            app.model.connection,
            crate::view_model::ConnectionState::Reconnecting
        );
        assert_eq!(
            app.model
                .notices
                .latest()
                .map(|error| error.detail.as_str()),
            Some("peer lost")
        );
        assert_eq!(app.workspace.active(), FeatureId::Train);
    }

    #[test]
    fn intent_and_protocol_terminal_paths_retire_the_peer() {
        let closed_connection = || {
            let (sender, receiver) = Connection::test_channel();
            drop(receiver);
            sender
        };

        let (mut intent, task) = boot();
        drop(task);
        install_default_bootstrap(&mut intent);
        intent.connection = Some(closed_connection());
        assert!(intent.submit_intent(request::DatasetStop).is_none());
        assert!(intent.connection.is_none());
        assert_eq!(intent.model.pending_count(), 0);

        for (event, detail) in [
            (
                TransportEvent::ProtocolError("invalid record".into()),
                "invalid record",
            ),
            (
                TransportEvent::IntegrationInputSettled,
                "integration input settlement without a driver",
            ),
        ] {
            let (mut protocol, task) = boot();
            drop(task);
            install_default_bootstrap(&mut protocol);
            protocol.workspace.select(FeatureId::Export);
            drop(protocol.on_transport(event));
            assert!(protocol.connection.is_none());
            assert_eq!(protocol.workspace.active(), FeatureId::Export);
            assert_eq!(
                protocol.model.connection,
                crate::view_model::ConnectionState::Reconnecting
            );
            assert_eq!(
                protocol.model.notices.latest().unwrap().kind,
                crate::view_model::UiErrorKind::Protocol
            );
            drop(protocol.on_transport(TransportEvent::IntegrationInputSettled));
            drop(protocol.on_transport(TransportEvent::Disconnected("worker stopped".into())));
            assert_eq!(
                protocol.model.notices.latest().unwrap().kind,
                crate::view_model::UiErrorKind::Protocol
            );
            assert_eq!(protocol.model.notices.latest().unwrap().detail, detail);
        }
    }

    #[test]
    fn overlay_submission_failures_restore_authoritative_preferences() {
        for failure in ["registration", "disconnected", "capacity"] {
            let (mut app, task) = boot();
            drop(task);
            install_ready_explore(&mut app, 20);
            let saved = app.model.explore.snapshot.as_ref().unwrap().overlay.clone();
            let mut requested = saved.clone();
            requested.showlabels = !saved.showlabels;
            app.workspace
                .explore_editor()
                .state_mut()
                .record_submission(crate::generated::ExploreFilterUpdate {
                    filter: app.model.explore.snapshot.as_ref().unwrap().filter.clone(),
                    overlay: requested.clone(),
                });
            app.model.explore.desired_overlay = Some(requested.clone());
            let (connection, receiver) = if failure == "capacity" {
                saturated_connection()
            } else {
                Connection::test_channel()
            };
            if failure != "disconnected" {
                app.connection = Some(connection);
            }
            // An active Explore reservation refuses a second mutation before send.
            let active = (failure == "registration").then(|| {
                app.model
                    .register_intent(request::ExploreStop)
                    .unwrap()
                    .record
                    .correlation
            });
            let submitted = app.submit_intent(request::ExploreUpdateOverlay(requested));
            assert!(submitted.is_none(), "{failure}");
            if let Some(correlation) = active {
                assert_eq!(
                    app.model.pending_intent(correlation),
                    Some(ApplicationIntentEndpoint::ExploreStop)
                );
                app.model.abandon_intent(correlation);
            }
            assert!(app.model.explore.desired_overlay.is_none(), "{failure}");
            assert!(app.model.explore.desired_filter.is_none(), "{failure}");
            assert_eq!(app.model.pending_count(), 0, "{failure}");
            let next = app
                .workspace
                .explore_editor()
                .update(
                    &mut app.model,
                    app.settings.state_mut(),
                    crate::view::explore::Message::Gallery(
                        crate::view::explore::gallery::Message::Overlay(
                            crate::view::explore::overlay::Message::OverlayMasks(!saved.showmasks),
                        ),
                    ),
                )
                .unwrap()
                .unwrap();
            let crate::view::explore::Outcome::OverlayUpdated(next) = next else {
                panic!("expected local overlay outcome");
            };
            assert_eq!(next.showlabels, saved.showlabels, "{failure}");
            assert_eq!(next.showmasks, !saved.showmasks, "{failure}");
            drop(receiver);
        }
    }

    #[test]
    fn intent_capacity_is_recoverable_and_abandons_only_the_unsent_record() {
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        let (connection, receiver) = saturated_connection();
        app.connection = Some(connection);
        assert!(app.submit_intent(request::DatasetStop).is_none());
        assert!(app.connection.is_some());
        assert_eq!(app.model.pending_count(), 0);
        assert_eq!(
            app.model.connection,
            crate::view_model::ConnectionState::Connected
        );
        drop(receiver);
    }

    #[test]
    fn gallery_scroll_admits_each_viewport_while_native_work_is_pending() {
        for pending_overlay in [false, true] {
            let (mut app, task) = boot();
            drop(task);
            install_default_bootstrap(&mut app);
            app.workspace.select(FeatureId::Explore);
            let snapshot = app.model.explore.snapshot.as_mut().unwrap();
            snapshot.ready = true;
            snapshot.busy = !pending_overlay;
            snapshot.renderpending = pending_overlay;
            snapshot.mode = crate::generated::ExploreMode::Gallery;
            snapshot.order.matchingcount = 180_000;
            if pending_overlay {
                app.model
                    .begin_intent(ApplicationIntentEndpoint::ExploreUpdateOverlay)
                    .unwrap();
            }
            let (connection, mut capture) = Connection::test_channel();
            app.connection = Some(connection);
            for firstrow in [76, 77, 76, 79] {
                let request = ExploreViewportUpdate {
                    viewport: crate::generated::ExploreViewport {
                        extent: crate::generated::VisualExtent {
                            width: 896,
                            height: 1120,
                        },
                        firstrow,
                        rowcount: 5,
                        columns: 4,
                    },
                };
                drop(app.request_explore_viewport(request));
                assert!(
                    app.workspace
                        .explore()
                        .state()
                        .dispatchable_viewport()
                        .is_none(),
                    "native work must not hold the current visible-row request"
                );
                assert!(matches!(
                    capture.next_record(),
                    Some(crate::generated::ClientRecord::Interaction(record))
                        if record.endpoint_id == crate::generated::ENDPOINT_Explore_UpdateViewport
                ));
                capture.expect_empty();
            }
        }
    }

    #[test]
    fn dropped_viewport_retains_the_latest_logical_row_through_resize_and_peer_wakes() {
        use crate::transport_connection::SendDisposition;
        let (mut app, task) = boot();
        drop(task);
        install_ready_explore(&mut app, 1000);
        app.workspace.select(FeatureId::Explore);
        let columns = authoritative_explore_columns(&app);
        let (mut connection, mut capture) = Connection::test_channel();
        for id in 1..=64 {
            assert_eq!(
                connection
                    .send_intent(crate::generated::encode_explore_CloseDetail(id).record)
                    .unwrap(),
                SendDisposition::Queued
            );
        }
        app.connection = Some(connection);
        for first in [17, 23] {
            let viewport = app
                .workspace
                .explore()
                .state()
                .measured_viewport(columns, first, 1000)
                .unwrap();
            drop(app.request_explore_viewport(ExploreViewportUpdate { viewport }));
            assert!(
                !app.workspace
                    .explore_editor()
                    .state_mut()
                    .arm_viewport_writable_wait()
            );
        }
        let state = app.workspace.explore_editor().state_mut();
        assert!(state.measure_gallery(725.0, 409.0, gallery_capacity(725, 409), columns));
        app.reconcile_explore_viewport();
        let resized = app
            .workspace
            .explore()
            .state()
            .dispatchable_viewport()
            .unwrap();
        assert_eq!(resized.viewport.firstrow, 23);
        let generation = app.peer_generation;
        drop(app.on_explore_writable(generation.wrapping_add(1), Ok(())));
        assert_eq!(
            app.workspace.explore().state().dispatchable_viewport(),
            Some(resized)
        );
        assert!(
            !app.workspace
                .explore_editor()
                .state_mut()
                .arm_viewport_writable_wait()
        );
        for _ in 0..64 {
            capture.expect_intent(ApplicationIntentEndpoint::ExploreCloseDetail);
        }
        drop(app.on_explore_writable(generation, Ok(())));
        assert!(
            app.workspace
                .explore()
                .state()
                .dispatchable_viewport()
                .is_none()
        );
        assert!(matches!(
            capture.next_record(),
            Some(crate::generated::ClientRecord::Interaction(record))
                if record.endpoint_id == crate::generated::ENDPOINT_Explore_UpdateViewport
        ));
        capture.expect_empty();
    }

    #[test]
    fn delayed_filter_failure_abandons_display_but_keeps_a_queued_overlay() {
        let (mut app, task) = boot();
        drop(task);
        install_ready_explore(&mut app, 120);
        app.workspace.select(FeatureId::Explore);
        let (connection, mut capture) = Connection::test_channel();
        app.connection = Some(connection);
        let snapshot = app.model.explore.snapshot.as_ref().unwrap();
        let mut request = crate::generated::ExploreFilterUpdate {
            filter: snapshot.filter.clone(),
            overlay: snapshot.overlay.clone(),
        };
        request.filter.minimuminstances += 1;
        drop(app.on_explore(crate::view::explore::Outcome::FilterEdited(request.clone())));
        let sent = capture.expect_intent(ApplicationIntentEndpoint::ExploreUpdateFilter);
        assert_eq!(
            sent,
            crate::generated::encode_explore_UpdateFilter(sent.correlation, request.clone()).record
        );
        request.overlay.showlabels = !request.overlay.showlabels;
        app.workspace
            .explore_editor()
            .state_mut()
            .record_submission(request.clone());
        drop(
            app.on_explore(crate::view::explore::Outcome::OverlayUpdated(
                request.overlay.clone(),
            )),
        );
        assert!(app.workspace.explore().state().filter_pending());
        capture.expect_empty();
        app.reduce_reply(IntentReply {
            correlation: sent.correlation,
            result: Err(crate::protocol::ApplicationError {
                category: crate::generated::ApplicationErrorCategory::Failed,
                detail: "Filter refused".into(),
            }),
        });
        assert!(!app.workspace.explore().state().filter_pending());
        assert_eq!(
            app.model.explore.desired_overlay.as_ref(),
            Some(&request.overlay)
        );
        drop(app.dispatch_explore_viewport());
        assert!(app.model.explore.desired_overlay.is_none());
        let overlay = capture.expect_intent(ApplicationIntentEndpoint::ExploreUpdateOverlay);
        assert_eq!(
            overlay,
            crate::generated::encode_explore_UpdateOverlay(overlay.correlation, request.overlay)
                .record
        );
    }

    #[test]
    fn explore_direct_send_and_writable_failures_reset_component_admission() {
        let (mut send, task) = boot();
        drop(task);
        install_default_bootstrap(&mut send);
        send.workspace.select(FeatureId::Explore);
        send.model.window_width = 640;
        send.model.window_height = 480;
        let explore = send.model.explore.snapshot.as_mut().unwrap();
        explore.ready = true;
        explore.busy = false;
        let request = ExploreViewportUpdate {
            viewport: crate::generated::ExploreViewport {
                extent: crate::generated::VisualExtent {
                    width: 64,
                    height: 64,
                },
                firstrow: 0,
                rowcount: 1,
                columns: 1,
            },
        };
        send.workspace
            .explore_editor()
            .state_mut()
            .request_viewport(send.model.explore.snapshot.as_ref(), request);
        let (sender, receiver) = Connection::test_channel();
        drop(receiver);
        send.connection = Some(sender);
        drop(send.dispatch_explore_viewport());
        assert!(send.connection.is_none());
        assert!(
            send.workspace
                .explore()
                .state()
                .dispatchable_viewport()
                .is_none()
        );
        assert_eq!(send.workspace.active(), FeatureId::Explore);

        let (mut writable, task) = boot();
        drop(task);
        install_default_bootstrap(&mut writable);
        writable.workspace.select(FeatureId::Explore);
        writable
            .settings
            .state_mut()
            .edit(EditCadence::Debounced, |draft| {
                let darkmode = !draft.ui.darkmode;
                crate::generated::edit_uidarkmode(draft, darkmode)
            })
            .unwrap();
        drop(writable.on_explore_writable(
            0,
            Err(crate::transport_connection::OutboundSendError::Closed),
        ));
        assert!(writable.settings.draft().is_none());
        assert_eq!(writable.workspace.active(), FeatureId::Explore);
        assert_eq!(
            writable.model.connection,
            crate::view_model::ConnectionState::Reconnecting
        );
    }

    #[test]
    fn stale_explore_writable_completion_cannot_touch_a_replacement_peer() {
        let (mut app, task) = boot();
        drop(task);
        let (first_sender, first_receiver) = Connection::test_channel();
        drop(app.on_transport(TransportEvent::Connected(first_sender)));
        let first_generation = app.peer_generation;
        drop(first_receiver);

        let (second_sender, second_receiver) = Connection::test_channel();
        drop(app.on_transport(TransportEvent::Connected(second_sender)));
        assert_ne!(app.peer_generation, first_generation);
        assert!(
            app.workspace
                .explore_editor()
                .state_mut()
                .arm_viewport_writable_wait()
        );
        drop(app.on_explore_writable(first_generation, Ok(())));
        drop(app.on_explore_writable(
            first_generation,
            Err(crate::transport_connection::OutboundSendError::Closed),
        ));
        assert!(app.connection.is_some());
        assert!(!app.connection.as_ref().unwrap().is_closed());
        assert_eq!(
            app.model.connection,
            crate::view_model::ConnectionState::AwaitingBootstrap
        );
        assert!(
            !app.workspace
                .explore_editor()
                .state_mut()
                .arm_viewport_writable_wait()
        );
        drop(second_receiver);
    }

    #[test]
    fn navigation_remains_local_when_optional_persistence_is_unavailable() {
        for condition in 0..3 {
            let (mut app, task) = boot();
            drop(task);
            install_default_bootstrap(&mut app);
            let pending = match condition {
                0 => {
                    app.settings = crate::view::settings::Component::default();
                    app.model.settings_snapshot = None;
                    None
                }
                1 => Some(
                    app.model
                        .begin_intent(ApplicationIntentEndpoint::SettingsUpdate)
                        .unwrap(),
                ),
                _ => Some(
                    app.model
                        .begin_intent(ApplicationIntentEndpoint::SettingsReset)
                        .unwrap(),
                ),
            };
            let source =
                crate::view_model::test_support::visual_frame(PresentationSourceKind::Live, 1);
            let (sender, mut receiver) = Connection::test_channel();
            app.connection = Some(sender);
            drop(update(
                &mut app,
                Message::Workspace(crate::view::router::Message::Navigation(FeatureId::Live)),
            ));
            assert_eq!(app.workspace.active(), FeatureId::Live);
            assert!(app.model.notices.is_empty());
            let intent = receiver.expect_intent(ApplicationIntentEndpoint::PresentationSelect);
            assert_eq!(
                intent,
                crate::generated::encode_presentation_Select(intent.correlation, source.source)
                    .record
            );
            receiver.expect_empty();
            assert_eq!(
                app.model.pending_count(),
                usize::from(pending.is_some()) + 1
            );
            if let Some(pending) = pending {
                app.model.abandon_intent(pending);
            }
        }
    }

    #[test]
    fn dialog_open_rejects_generated_fact_outside_active_feature() {
        let (mut app, task) = boot();
        drop(task);
        app.workspace.select(FeatureId::Train);
        let dialog = crate::generated::FILE_DIALOGS
            .iter()
            .find(|fact| !fact.workflows.contains(&crate::generated::FeatureId::Train))
            .expect("generated dialog outside Train");

        app.open_dialog(dialog.stable_field_id);

        assert_eq!(
            app.model.notices.latest().unwrap().kind,
            crate::view_model::UiErrorKind::InvalidIntent
        );
        assert_eq!(app.model.pending_count(), 0);
    }

    #[test]
    fn root_prepares_validation_once_and_preserves_pending_and_active_work() {
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        app.workspace.select(FeatureId::Validate);
        let (connection, mut capture) = Connection::test_channel();
        app.connection = Some(connection);

        drop(app.on_workspace(crate::view::router::Message::Validate(
            crate::view::validate::Message::StartRequested,
        )));
        assert!(app.model.notices.is_empty());
        let prepare = capture.expect_intent(ApplicationIntentEndpoint::ModelSelect);
        let accepted = crate::view_model::test_support::accepted_model_for(
            &app.model,
            app.settings.draft().unwrap(),
            FeatureId::Validate,
        );
        app.model.reduce_reply(
            prepare.correlation,
            Ok(crate::generated::ApplicationReply::ModelSelect(accepted)),
        );
        app.advance_start();
        let start = capture.expect_intent(ApplicationIntentEndpoint::ValidationStart);
        drop(app.on_workspace(crate::view::router::Message::Validate(
            crate::view::validate::Message::StartRequested,
        )));
        capture.expect_empty();
        assert_eq!(app.model.pending_count(), 1);

        let mut running = app.model.workflow.validation.clone().unwrap();
        running.operation.generationfrontier += 1;
        running.operation.active = true;
        running.operation.terminal.generation = running.operation.generationfrontier;
        running.operation.terminal.outcome = crate::generated::ComputeOperationOutcome::Running;
        app.model.reduce_reply(
            start.correlation,
            Ok(crate::generated::ApplicationReply::ValidationStart(running)),
        );
        drop(app.on_workspace(crate::view::router::Message::Validate(
            crate::view::validate::Message::StartRequested,
        )));
        assert!(app.model.notices.is_empty());
        capture.expect_empty();
        assert!(
            app.model
                .workflow
                .validation
                .as_ref()
                .unwrap()
                .operation
                .active
        );
        assert!(app.model.workflow.pending_start.is_none());
        assert_eq!(app.model.pending_count(), 0);
    }

    #[test]
    fn root_waits_for_validation_settings_and_rejects_export_during_model_selection() {
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        install_current_model_selection(&mut app);
        app.workspace.select(FeatureId::Validate);
        let (connection, mut capture) = Connection::test_channel();
        app.connection = Some(connection);

        let settings = app
            .model
            .begin_intent(ApplicationIntentEndpoint::SettingsUpdate)
            .unwrap();
        drop(app.on_workspace(crate::view::router::Message::Validate(
            crate::view::validate::Message::StartRequested,
        )));
        assert!(app.model.notices.is_empty());
        assert_eq!(
            app.model
                .workflow
                .pending_start
                .as_ref()
                .unwrap()
                .preparation,
            crate::view_model::StartPreparation::Waiting
        );
        capture.expect_empty();
        app.model.abandon_intent(settings);
        assert!(!app.request_compute_stop(FeatureId::Validate));
        assert!(app.model.workflow.pending_start.is_none());
        app.workspace.select(FeatureId::Export);

        let receipt = app
            .model
            .model_selection_receipt(
                crate::generated::FeatureId::Export,
                app.settings.draft().unwrap(),
            )
            .unwrap();
        let selection = app.model.begin_model_select_intent(receipt).unwrap();
        drop(app.on_workspace(crate::view::router::Message::Export(
            crate::view::export::Message::StartRequested,
        )));
        assert_eq!(
            app.model.notices.latest().unwrap().kind,
            crate::view_model::UiErrorKind::Busy
        );
        app.model.abandon_intent(selection);
    }

    #[test]
    fn debounced_train_configuration_is_local_and_can_be_settled_by_start() {
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        install_current_model_selection(&mut app);
        let installed = &app
            .model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .train
            .request
            .presetname;
        let index = crate::generated::RFDETR_PRESET_CATALOG
            .iter()
            .position(|preset| preset.presetname.as_ref() != installed)
            .expect("alternate generated preset");

        use crate::view::workflow::model_card::Message as Selector;
        drop(app.on_model_selection(FeatureId::Train, Selector::ToggleList));
        drop(app.on_model_selection(FeatureId::Train, Selector::Choose(index)));

        assert!(
            !app.settings.draft().is_some_and(|draft| {
                app.model.model_selection_matches(draft, FeatureId::Train)
            })
        );
        assert_eq!(app.model.pending_count(), 0);
        assert!(app.settings_unsettled());
        assert!(
            app.settings.draft().is_some_and(|draft| {
                app.model.compute_start_available(draft, FeatureId::Train)
            })
        );
        assert!(app.model.notices.is_empty());
    }

    #[test]
    fn annotation_save_constructor_rechecks_settings_settlement() {
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        let annotation = app.model.annotation.snapshot.as_mut().unwrap();
        annotation.ready = true;
        crate::view_model::test_support::annotation_offer(annotation, 1);
        app.settings
            .state_mut()
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_workflowsannotateoutputdir(draft, "./new-output".into())
            })
            .unwrap();

        drop(app.on_workspace(crate::view::router::Message::Annotation(
            crate::view::annotation::Message::SaveRequested,
        )));

        assert_eq!(app.model.pending_count(), 0);
        assert_eq!(
            app.model.notices.latest().unwrap().kind,
            crate::view_model::UiErrorKind::Busy
        );
    }

    #[test]
    fn annotation_shortcut_completion_is_retired_by_popup_open_then_close() {
        use crate::view::annotation::{Message as AnnotationMessage, Shortcut};
        use crate::view::status::{Control, Message as StatusMessage, Opening};
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        app.workspace.select(FeatureId::Annotate);
        let annotation = app.model.annotation.snapshot.as_mut().unwrap();
        annotation.ready = true;
        annotation.ui.documentrevision = 1;
        annotation.inputdocumentepoch = 1;
        crate::view_model::test_support::annotation_offer(annotation, 1);
        let (connection, mut capture) = Connection::test_channel();
        app.connection = Some(connection);
        super::surface_input_tests::annotation_pointer(&mut app, true);
        let captured_revision = app.interaction_revision;
        app.model.report_error(
            crate::view_model::notices::Origin::Transport,
            UiError::transport("visible notification"),
        );
        drop(update(
            &mut app,
            Message::Status(StatusMessage::Activate(Control::Trigger, Opening::Keyboard)),
        ));
        drop(update(&mut app, Message::Status(StatusMessage::Close)));
        assert!(!app.status.open);
        assert!(app.interaction_revision > captured_revision);
        let resolved = |interaction_revision| {
            crate::view::router::Message::Annotation(AnnotationMessage::ShortcutResolved {
                shortcut: Shortcut::Undo,
                focused: false,
                interaction_revision,
            })
        };
        drop(app.on_workspace(resolved(captured_revision)));
        let current = app.interaction_revision;
        app.interaction_revision = u64::MAX;
        drop(app.on_workspace(resolved(u64::MAX)));
        app.interaction_revision = current;
        assert_eq!(app.model.pending_count(), 0);
        capture.expect_empty();
        drop(app.on_workspace(resolved(app.interaction_revision)));
        assert_eq!(app.model.pending_count(), 1);
        capture.expect_intent(ApplicationIntentEndpoint::AnnotationEdit);
        capture.expect_empty();
    }

    #[test]
    fn retired_status_controls_cannot_restore_focus_after_row_removal_or_close() {
        use crate::view::status::{Control, Message as StatusMessage, Opening};
        use crate::view_model::notices::Origin;
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        for generation in 1..=2 {
            app.model
                .notices
                .terminal(Origin::Provider, 0, generation, || {
                    Some(crate::view_model::notices::failure("row"))
                });
        }
        let ids: Vec<_> = app.model.notices.rows().map(|notice| notice.id).collect();
        drop(update(
            &mut app,
            Message::Status(StatusMessage::Activate(Control::Trigger, Opening::Keyboard)),
        ));
        drop(update(
            &mut app,
            Message::Status(StatusMessage::Activate(
                Control::Settings,
                Opening::Keyboard,
            )),
        ));
        assert!(app.status.open && !app.settings.is_open());
        drop(update(
            &mut app,
            Message::Status(StatusMessage::Focused(Control::Detail(ids[0]), true)),
        ));
        let pending_focus = app.interaction_revision;
        drop(update(
            &mut app,
            Message::Status(StatusMessage::Activate(
                Control::Dismiss(ids[0]),
                Opening::Keyboard,
            )),
        ));
        assert_eq!(app.status.focus, Some(Control::Copy(ids[1])));
        assert!(app.interaction_revision > pending_focus);
        for message in [
            StatusMessage::Focused(Control::Detail(ids[0]), true),
            StatusMessage::FocusChecked {
                revision: pending_focus,
                focused: None,
            },
            StatusMessage::Activate(Control::Detail(ids[0]), Opening::Keyboard),
        ] {
            drop(update(&mut app, Message::Status(message)));
        }
        assert_eq!(app.status.focus, Some(Control::Copy(ids[1])));
        assert!(app.status.open);
        let token = app.model.notices.begin_copy(ids[1]).unwrap();
        drop(update(&mut app, Message::Status(StatusMessage::Close)));
        for message in [
            StatusMessage::Focused(Control::Detail(ids[1]), true),
            StatusMessage::SelectDetail(ids[1], iced::widget::text_editor::Action::SelectAll),
            StatusMessage::CopyResolved {
                token,
                result: Ok(()),
            },
        ] {
            drop(update(&mut app, Message::Status(message)));
        }
        assert_eq!(app.status.focus, Some(Control::Trigger));
        assert!(!app.status.open);
        assert_eq!(
            app.model.notices.get(ids[1]).unwrap().copy_state,
            crate::view_model::notices::CopyState::Copied
        );
    }

    #[test]
    fn interaction_rejections_acknowledge_and_rearm_each_endpoint_on_its_own() {
        use crate::generated::{
            ENDPOINT_Explore_Input as INPUT, ENDPOINT_Explore_UpdateViewport as VIEWPORT,
        };
        use crate::view_model::notices::Origin;
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        app.workspace.select(FeatureId::Train);
        let (mut connection, _capture) = Connection::test_channel();
        app.connection = Some(connection.clone());
        let reject = |app: &mut App, endpointid| {
            drop(app.on_transport(TransportEvent::Rejected(
                crate::generated::InteractionRejected {
                    protocolversion: crate::generated::BROWSER_PROTOCOL_VERSION,
                    endpointid,
                    error: crate::generated::ApplicationErrorRecord {
                        category: crate::generated::ApplicationErrorCategory::Unavailable,
                        detail: "Workspace unavailable".into(),
                    },
                },
            )));
        };
        reject(&mut app, INPUT);
        let first = app.model.notices.latest().unwrap().id;
        reject(&mut app, VIEWPORT);
        let second = app.model.notices.latest().unwrap().id;
        assert_ne!(first, second);
        assert_eq!(
            app.model.notices.get(first).unwrap().origin,
            Origin::Interaction(INPUT)
        );
        assert_eq!(
            app.model.notices.get(second).unwrap().origin,
            Origin::Interaction(VIEWPORT)
        );
        app.model.notices.dismiss(first);
        reject(&mut app, INPUT);
        reject(&mut app, VIEWPORT);
        assert_eq!(app.model.notices.len(), 1);
        assert_eq!(app.model.notices.latest().unwrap().id, second);
        app.model.notices.dismiss(second);
        assert!(
            connection.observe_presentation(crate::generated::LivePresentationFeedback {
                peerepoch: 1,
                ..crate::transport_connection::presentation_fixture(1)
            })
        );
        connection.flush(|| 4, |_| Ok(())).unwrap();
        reject(&mut app, INPUT);
        reject(&mut app, VIEWPORT);
        assert!(app.model.notices.is_empty());
        let mut mouse =
            crate::workspace_input::record(crate::generated::WorkspaceMouseKind::Cancel, None);
        mouse.source = PresentationSourceKind::Explore;
        connection.send_workspace_mouse(mouse).unwrap();
        connection.flush(|| 4, |_| Ok(())).unwrap();
        reject(&mut app, VIEWPORT);
        assert!(app.model.notices.is_empty());
        reject(&mut app, INPUT);
        let rearmed = app.model.notices.latest().unwrap();
        assert_ne!(rearmed.id, first);
        assert_eq!(rearmed.origin, Origin::Interaction(INPUT));
        for invalid in [crate::generated::ENDPOINT_Explore_Open, u64::MAX] {
            let before = app.model.notices.len();
            reject(&mut app, invalid);
            assert_eq!(app.model.notices.len(), before + 1);
            let row = app.model.notices.latest().unwrap();
            assert_eq!(row.origin, Origin::Protocol);
            assert_eq!(
                row.detail,
                "InteractionRejected named an unknown interaction endpoint"
            );
            app.model.notices.clear_condition(Origin::Protocol);
        }
    }

    #[test]
    fn unrelated_workspace_input_preserves_local_source_acknowledgements() {
        use crate::view_model::notices::Origin;
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        let (connection, _capture) = Connection::test_channel();
        app.connection = Some(connection);
        let stop = ApplicationIntentEndpoint::TrainingStop;
        let save = ApplicationIntentEndpoint::AnnotationSave;
        assert!(!app.request_compute_stop(FeatureId::Train));
        drop(app.on_annotation(crate::view::annotation::Outcome::SaveRequested));
        assert_eq!(app.model.notices.len(), 2);
        app.model.report_error(
            Origin::Editor(FeatureId::Predict),
            UiError::invalid("invalid prediction field"),
        );
        app.model.notices.dismiss_all();
        app.workspace.select(FeatureId::Annotate);
        super::surface_input_tests::annotation_pointer(&mut app, false);
        drop(app.on_workspace(crate::view::router::Message::Navigation(FeatureId::Predict)));
        app.model
            .report_admission_error(stop, UiError::busy("retained stop failure"));
        app.model
            .report_admission_error(save, UiError::busy("retained save failure"));
        app.model.report_error(
            Origin::Editor(FeatureId::Predict),
            UiError::invalid("same prediction field episode"),
        );
        assert!(app.model.notices.is_empty());
        assert!(!app.request_compute_stop(FeatureId::Train));
        assert_eq!(app.model.notices.len(), 1);
        assert_eq!(
            app.model.notices.latest().unwrap().origin,
            Origin::Admission(stop)
        );
        app.model
            .report_admission_error(save, UiError::busy("save still acknowledged"));
        assert_eq!(app.model.notices.len(), 1);
    }

    #[test]
    fn every_direct_intent_producer_registers_the_encoded_endpoint() {
        let ready = || {
            let (mut app, task) = boot();
            drop(task);
            install_default_bootstrap(&mut app);
            let (sender, receiver) = Connection::test_channel();
            app.connection = Some(sender);
            (app, receiver)
        };

        // Each independent producer needs one application, not five simultaneous
        // complete presentation models on the test thread's stack.
        for case in 0..5 {
            let (mut app, _receiver) = ready();
            match case {
                0 => {
                    assert_eq!(app.submit_intent(request::DatasetStop), Some(1));
                    assert_eq!(
                        app.model.pending_endpoint(1),
                        Some(crate::generated::ENDPOINT_Dataset_Stop)
                    );
                    assert_eq!(app.model.pending_count(), 1);
                }
                1 => {
                    app.settings
                        .state_mut()
                        .edit(EditCadence::Immediate, |draft| {
                            crate::generated::edit_currentview(
                                draft,
                                crate::generated::FeatureId::Train,
                            )
                        })
                        .unwrap();
                    app.flush_settings_edits();
                    assert_eq!(
                        app.model.pending_endpoint(1),
                        Some(crate::generated::ENDPOINT_Settings_Update)
                    );
                    assert_eq!(app.model.pending_count(), 1);
                    assert!(app.model.notices.is_empty());
                }
                2 => {
                    let explore = app.model.explore.snapshot.as_mut().unwrap();
                    explore.ready = true;
                    explore.busy = false;

                    drop(app.on_workspace(crate::view::router::Message::Explore(
                        crate::view::explore::Message::Dataset(
                            crate::view::explore::dataset::Message::MinimumInstancesChanged(3),
                        ),
                    )));
                    assert_eq!(
                        app.model.pending_endpoint(1),
                        Some(crate::generated::ENDPOINT_Explore_UpdateFilter)
                    );
                    assert_eq!(app.model.pending_count(), 1);
                    assert_eq!(app.settings.state().queued_len(), 0);
                    assert!(!app.settings.state().update_in_flight());
                    for value in [31, 314] {
                        assert!(app.model.explore_filter_edit_available());
                        drop(app.on_workspace(crate::view::router::Message::Explore(
                            crate::view::explore::Message::Dataset(
                                crate::view::explore::dataset::Message::MinimumInstancesChanged(
                                    value,
                                ),
                            ),
                        )));
                    }
                    assert_eq!(app.model.pending_count(), 1);
                    assert_eq!(
                        app.model
                            .explore
                            .desired_filter
                            .as_ref()
                            .unwrap()
                            .filter
                            .minimuminstances,
                        314
                    );
                    assert!(app.model.native_settings_unsettled());
                    assert!(!app.model.explore_mutation_available());
                    assert!(!app.model.explore_viewport_available());
                    assert!(app.model.notices.is_empty());
                    let mut busy = app.model.explore.snapshot.clone().unwrap();
                    busy.revision += 1;
                    busy.busy = true;
                    drop(app.on_transport(TransportEvent::IntentReply(IntentReply {
                        correlation: 1,
                        result: Ok(busy.clone().into_application_transport_value()),
                    })));
                    assert_eq!(app.model.pending_count(), 0);
                    assert!(app.model.explore_filter_edit_available());
                    let mut overlay = busy.overlay.clone();
                    overlay.showboxes = !overlay.showboxes;
                    drop(
                        app.on_explore(crate::view::explore::Outcome::OverlayUpdated(
                            overlay.clone(),
                        )),
                    );
                    assert_eq!(app.model.pending_count(), 0);
                    assert_eq!(app.model.explore.desired_overlay.as_ref(), Some(&overlay));
                    // After filter admission, visible rows can change during native
                    // work while the next filter and overlay still wait to dispatch.
                    assert!(app.model.explore_viewport_available());
                    assert!(!app.model.explore_dispatch_available());
                    assert_eq!(
                        app.model
                            .explore
                            .desired_filter
                            .as_ref()
                            .unwrap()
                            .filter
                            .minimuminstances,
                        314
                    );
                    busy.revision += 1;
                    busy.busy = false;
                    drop(
                        app.on_transport(TransportEvent::SystemEvent(Box::new(SystemEvent {
                            state_revision: busy.revision,
                            delivery: crate::generated::EventDelivery::LatestState,
                            event: crate::generated::ApplicationEvent::ExploreExploreChanged(
                                crate::generated::ExploreChanged { snapshot: busy },
                            ),
                        }))),
                    );
                    assert!(app.model.explore.desired_filter.is_none());
                    assert_eq!(app.model.pending_count(), 1);
                    assert_eq!(
                        app.model.pending_endpoint(2),
                        Some(crate::generated::ENDPOINT_Explore_UpdateFilter)
                    );
                    assert!(app.model.notices.is_empty());
                    let settings = app
                        .model
                        .begin_intent(ApplicationIntentEndpoint::SettingsUpdate)
                        .unwrap();
                    assert!(!app.model.explore_filter_edit_available());
                    app.model.abandon_intent(settings);
                }
                3 => {
                    app.select_presentation(
                        crate::generated::registered_presentation_source(
                            PresentationSourceKind::Explore,
                        )
                        .unwrap(),
                    );
                    assert_eq!(
                        app.model.pending_endpoint(1),
                        Some(crate::generated::ENDPOINT_Presentation_Select)
                    );
                    assert_eq!(app.model.pending_count(), 1);
                    assert!(app.model.notices.is_empty());
                }
                _ => {
                    let _ = app.request_explore_viewport(ExploreViewportUpdate {
                        viewport: crate::generated::default_request_exploreUpdateViewportviewport()
                            .unwrap(),
                    });
                    assert_eq!(app.model.pending_count(), 0);
                }
            }
        }
    }

    #[test]
    fn no_dataset_augmentation_toggle_coalesces_without_speculative_state() {
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        let (sender, _receiver) = Connection::test_channel();
        app.connection = Some(sender);
        crate::presentation_surface::reset_test_releases();
        let physical = crate::view_model::test_support::current_explore_frame;
        let before_frame = physical();
        assert!(before_frame.is_none());
        let before = app.model.explore.snapshot.clone().unwrap();
        assert!(!before.ready);
        assert!(app.model.explore_augmentation_update_available());

        drop(
            app.on_explore(crate::view::explore::Outcome::AugmentationUpdated(
                crate::generated::ExploreAugmentationUpdate { enabled: true },
            )),
        );
        assert_eq!(
            app.model.pending_endpoint(1),
            Some(crate::generated::ENDPOINT_Explore_UpdateAugmentation)
        );
        let pending = app.model.explore.snapshot.as_ref().unwrap();
        assert_eq!(physical(), before_frame);
        assert_eq!(pending.augmentation, before.augmentation);

        drop(
            app.on_explore(crate::view::explore::Outcome::AugmentationUpdated(
                crate::generated::ExploreAugmentationUpdate { enabled: false },
            )),
        );
        assert_eq!(app.model.pending_count(), 1);
        assert!(app.model.notices.is_empty());
        assert_eq!(
            app.model.explore.desired_augmentation,
            Some(crate::generated::ExploreAugmentationUpdate { enabled: false })
        );
        let still_pending = app.model.explore.snapshot.as_ref().unwrap();
        assert_eq!(physical(), before_frame);
        assert_eq!(still_pending.augmentation, before.augmentation);
    }

    #[test]
    fn explore_geometry_reconciles_successful_and_rejected_column_saves() {
        let (mut success, task) = boot();
        drop(task);
        install_ready_explore(&mut success, 100);
        success
            .settings
            .state_mut()
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_workflowsexploregridwidth(draft, 5)
            })
            .unwrap();
        assert!(
            success
                .settings
                .state_mut()
                .take_request([true; 3])
                .is_some()
        );
        let draft_request = ExploreViewportUpdate {
            viewport: success
                .workspace
                .explore()
                .state()
                .measured_viewport(5, 7, 100)
                .unwrap(),
        };
        drop(success.request_explore_viewport(draft_request));
        let mut authoritative = success.model.settings_snapshot.clone().unwrap();
        authoritative.settingsstate.workflows.explore.gridwidth = 5;
        success.model.settings_snapshot = Some(authoritative.clone());
        success.settings.settle_success(&authoritative);
        success.reconcile_explore_viewport();
        let settled = success
            .workspace
            .explore()
            .state()
            .dispatchable_viewport()
            .unwrap();
        assert_eq!(settled.viewport.columns, 5);
        assert_eq!(settled.viewport.firstrow, 7);

        let (mut rejected, task) = boot();
        drop(task);
        install_ready_explore(&mut rejected, 100);
        let authoritative_columns = authoritative_explore_columns(&rejected);
        rejected
            .settings
            .state_mut()
            .edit(EditCadence::Debounced, |draft| {
                crate::generated::edit_workflowsexploregridwidth(draft, 5)
            })
            .unwrap();
        assert!(
            rejected
                .settings
                .state_mut()
                .take_request([true; 3])
                .is_some()
        );
        let draft_request = ExploreViewportUpdate {
            viewport: rejected
                .workspace
                .explore()
                .state()
                .measured_viewport(5, 9, 100)
                .unwrap(),
        };
        drop(rejected.request_explore_viewport(draft_request));
        let authoritative = rejected.model.settings_snapshot.clone().unwrap();
        rejected.settings.settle_failure(Some(&authoritative));
        rejected.reconcile_explore_viewport();
        let rolled_back = rejected
            .workspace
            .explore()
            .state()
            .dispatchable_viewport()
            .unwrap();
        assert_eq!(rolled_back.viewport.columns, authoritative_columns);
        assert_eq!(rolled_back.viewport.firstrow, 9);
    }

    #[test]
    fn explore_measured_messages_reconcile_on_gallery_return_without_more_input() {
        use crate::view::explore::{self, gallery};
        for sizes in [
            [(900.5, 320.25), (510.5, 710.25), (470.25, 810.5)],
            [(470.25, 810.5), (820.5, 440.25), (940.5, 310.25)],
        ] {
            let (mut app, task) = boot();
            drop(task);
            install_ready_explore(&mut app, 127);
            let columns = authoritative_explore_columns(&app);
            app.model.explore.snapshot.as_mut().unwrap().mode =
                crate::generated::ExploreMode::Detail;
            for (width, height) in sizes {
                drop(app.on_workspace(crate::view::router::Message::Explore(
                    explore::Message::Gallery(gallery::Message::Measured {
                        size: iced::Size::new(width, height),
                        maximum_extent: gallery_capacity(2048, 2048),
                        columns,
                    }),
                )));
                assert_eq!(
                    app.workspace.explore().state().gallery_size(),
                    Some(iced::Size::new(width, height))
                );
                assert_eq!(app.model.pending_count(), 0);
            }
            drop(app.on_workspace(crate::view::router::Message::Explore(
                explore::Message::Gallery(gallery::Message::Scrolled {
                    first_row: 2,
                    row_fraction: 0.375,
                    request: None,
                }),
            )));
            let mut returned = app.model.explore.snapshot.clone().unwrap();
            returned.mode = crate::generated::ExploreMode::Gallery;
            returned.revision += 1;
            reduce_explore_changed(&mut app, returned);
            let expected = app
                .workspace
                .explore()
                .state()
                .measured_layout_request(app.model.explore.snapshot.as_ref(), columns, 127)
                .unwrap();
            assert_eq!(expected.viewport.firstrow, 2);
            assert_eq!(
                app.workspace.explore().state().dispatchable_viewport(),
                Some(expected)
            );
        }
    }

    #[test]
    fn explore_geometry_survives_unavailable_resize_and_bootstrap_reconnect() {
        let (mut resize, task) = boot();
        drop(task);
        install_ready_explore(&mut resize, 100);
        assert_ne!(resize.workspace.active(), FeatureId::Explore);
        resize.model.explore.snapshot.as_mut().unwrap().busy = true;
        resize
            .model
            .explore
            .snapshot
            .as_mut()
            .unwrap()
            .cancellationrequested = true;
        assert!(
            resize
                .workspace
                .explore_editor()
                .state_mut()
                .measure_gallery(777.0, 333.0, gallery_capacity(777, 333), 4)
        );
        let resized = resize
            .workspace
            .explore()
            .state()
            .measured_layout_request(resize.model.explore.snapshot.as_ref(), 4, 100)
            .unwrap();
        drop(resize.request_explore_viewport(resized.clone()));
        let retained = resize
            .workspace
            .explore()
            .state()
            .dispatchable_viewport()
            .unwrap();
        assert_eq!(retained, resized);
        resize.workspace.select(FeatureId::Explore);
        assert_eq!(
            resize.workspace.explore().state().dispatchable_viewport(),
            Some(resized)
        );

        let (mut reconnect, task) = boot();
        drop(task);
        assert!(
            reconnect
                .workspace
                .explore_editor()
                .state_mut()
                .measure_gallery(733.0, 377.0, gallery_capacity(733, 377), 3)
        );
        let mut snapshots: Vec<_> = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .map(|snapshot| snapshot.value)
            .collect();
        for snapshot in &mut snapshots {
            match snapshot {
                crate::generated::ApplicationSnapshot::Settings(settings) => {
                    settings.settingsstate.workflows.explore.gridwidth = 3;
                }
                crate::generated::ApplicationSnapshot::Explore(explore) => {
                    explore.ready = true;
                    explore.order.matchingcount = 100;
                    explore.viewport.firstrow = 11;
                }
                _ => {}
            }
        }
        let measured = reconnect
            .workspace
            .explore()
            .state()
            .measured_viewport(3, 11, 100)
            .unwrap();
        reconnect.install_bootstrap(Bootstrap {
            input_epoch: 1,
            schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
            snapshots,
        });
        let rebased = reconnect
            .workspace
            .explore()
            .state()
            .dispatchable_viewport()
            .unwrap();
        assert_eq!(rebased.viewport, measured);
    }

    #[test]
    fn explore_changed_rebases_initial_open_from_zero_candidates() {
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        let declared = crate::generated::constraint_workflowsexploregridwidth();
        let range = crate::generated::ExploreViewState::gallery_column_range();
        assert_eq!(Some(f64::from(*range.start())), declared.minimum);
        assert_eq!(Some(f64::from(*range.end())), declared.maximum);
        let mut settings = app
            .model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .explore
            .clone();
        for (stored, expected) in [(i32::MIN, *range.start()), (i32::MAX, *range.end())] {
            settings.gridwidth = stored;
            assert_eq!(settings.gallery_columns(), u32::try_from(expected).unwrap());
        }
        let columns = authoritative_explore_columns(&app);
        assert_eq!(
            columns,
            crate::generated::default_workflowsexploregridwidth().unwrap() as u32
        );
        assert!(app.workspace.explore_editor().state_mut().measure_gallery(
            601.0,
            420.0,
            gallery_capacity(601, 420),
            columns
        ));
        let open_viewport = app
            .workspace
            .explore()
            .state()
            .measured_viewport(columns, 0, 0)
            .unwrap();
        assert_eq!(open_viewport.rowcount, 1);

        let mut opened = app.model.explore.snapshot.clone().unwrap();
        opened.revision += 1;
        opened.ready = true;
        opened.busy = false;
        opened.viewport = open_viewport;
        opened.order.matchingcount = 100;
        opened.order.visibleindices = (0..columns).collect();
        reduce_explore_changed(&mut app, opened);

        let expected = ExploreViewportUpdate {
            viewport: app
                .workspace
                .explore()
                .state()
                .measured_viewport(columns, 0, 100)
                .unwrap(),
        };
        assert!(expected.viewport.rowcount > 1);
        assert_eq!(
            app.workspace.explore().state().dispatchable_viewport(),
            Some(expected)
        );
    }

    #[test]
    fn explore_open_waits_for_gallery_measurement_then_submits_once() {
        let (mut app, task) = boot();
        drop(task);
        install_default_bootstrap(&mut app);
        app.model.window_width = 640;
        app.model.window_height = 480;
        let settings = app.model.settings_snapshot.as_mut().unwrap();
        settings.exploresource.compiledsource = "./compiled/train.bin".into();
        settings.exploresource.available = true;
        app.settings.install(settings);
        app.workspace.select(FeatureId::Explore);
        let (sender, mut receiver) = Connection::test_channel();
        app.connection = Some(sender);
        assert!(app.model.explore_open_available());

        drop(app.on_explore(crate::view::explore::Outcome::OpenRequested));

        assert!(app.model.explore.desired_open);
        assert_eq!(app.model.pending_count(), 0);
        assert!(app.model.notices.is_empty());

        let columns = authoritative_explore_columns(&app);
        let measured = |height| {
            crate::view::router::Message::Explore(crate::view::explore::Message::Gallery(
                crate::view::explore::gallery::Message::Measured {
                    size: iced::Size::new(601.0, 420.0),
                    maximum_extent: gallery_capacity(601, height),
                    columns,
                },
            ))
        };
        drop(app.on_workspace(measured(0)));
        assert!(app.model.explore.desired_open);
        assert_eq!(app.model.pending_count(), 0);
        drop(app.on_workspace(measured(420)));

        assert!(!app.model.explore.desired_open);
        assert_eq!(
            app.model.pending_endpoint(1),
            Some(crate::generated::ENDPOINT_Explore_Open)
        );
        assert_eq!(app.model.pending_count(), 1);
        assert!(app.model.notices.is_empty());

        drop(app.on_workspace(measured(420)));
        assert_eq!(app.model.pending_count(), 1);

        drop(app.transition_page(FeatureId::Validate));
        assert_eq!(app.workspace.active(), FeatureId::Validate);
        assert_eq!(
            app.settings.draft().unwrap().currentview,
            FeatureId::Validate
        );
        let [open, _, _] = receiver.take_unique_intents([
            ApplicationIntentEndpoint::ExploreOpen,
            ApplicationIntentEndpoint::PresentationSelect,
            ApplicationIntentEndpoint::SettingsUpdate,
        ]);
        assert_eq!(open.expect("one gallery open").correlation, 1);
    }

    #[test]
    fn explore_changed_rebases_filter_count_and_exact_commit_coalesces() {
        let (mut app, task) = boot();
        drop(task);
        install_ready_explore(&mut app, 100);
        let columns = authoritative_explore_columns(&app);
        let sent = ExploreViewportUpdate {
            viewport: app
                .workspace
                .explore()
                .state()
                .measured_viewport(columns, 1, 100)
                .unwrap(),
        };
        app.workspace
            .explore_editor()
            .state_mut()
            .request_viewport(app.model.explore.snapshot.as_ref(), sent.clone());
        app.workspace
            .explore_editor()
            .state_mut()
            .viewport_queued(sent.clone());
        let filtered_count = 14_u32;
        let last_filtered_row = filtered_count.div_ceil(columns).saturating_sub(1);
        let newer = ExploreViewportUpdate {
            viewport: app
                .workspace
                .explore()
                .state()
                .measured_viewport(columns, last_filtered_row, 100)
                .unwrap(),
        };
        app.workspace
            .explore_editor()
            .state_mut()
            .request_viewport(app.model.explore.snapshot.as_ref(), newer);

        let mut filtered = app.model.explore.snapshot.clone().unwrap();
        filtered.revision += 1;
        filtered.viewport = sent.viewport;
        filtered.order.matchingcount = filtered_count;
        let visible_begin = filtered
            .viewport
            .firstrow
            .saturating_mul(filtered.viewport.columns);
        let visible_end = visible_begin
            .saturating_add(
                filtered
                    .viewport
                    .rowcount
                    .saturating_mul(filtered.viewport.columns),
            )
            .min(filtered_count);
        filtered.order.visibleindices = (visible_begin..visible_end).collect();
        reduce_explore_changed(&mut app, filtered);

        let rebased = app
            .workspace
            .explore()
            .state()
            .dispatchable_viewport()
            .unwrap();
        assert_eq!(rebased.viewport.firstrow, last_filtered_row);
        assert_eq!(rebased.viewport.rowcount, 1);

        app.workspace
            .explore_editor()
            .state_mut()
            .viewport_queued(rebased.clone());
        let mut committed = app.model.explore.snapshot.clone().unwrap();
        committed.revision += 1;
        committed.viewport = rebased.viewport;
        reduce_explore_changed(&mut app, committed);

        assert!(
            app.workspace
                .explore()
                .state()
                .dispatchable_viewport()
                .is_none()
        );
    }
}
