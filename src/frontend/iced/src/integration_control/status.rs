//! Status evidence belongs to the existing accepted browser session.
use super::{Driver, Message, Phase};
use crate::view_model::{
    ApplicationModel, UiErrorKind,
    notices::{CopyToken, Notice, NoticeId, Origin, Severity},
};
use iced::Task;
/// Exact rejection text expected when stopping inactive or transitioning training.
const STOP_DETAIL: &str = "The operation is inactive or already changing state.";
/// Identify the provider failure separately from the companion training failure.
const SECOND_DETAIL: &str = "Status acceptance provider failure";
/// Trace relevant panel interactions with focus and open state before handling.
pub(crate) fn interaction(
    message: &crate::view::status::Message,
    focus: Option<crate::view::status::Control>,
    open: bool,
) {
    super::reporting::emit(|sink| {
        use crate::view::status::Message;
        if matches!(
            message,
            Message::Activate(..)
                | Message::Close
                | Message::Outside
                | Message::Focused(..)
                | Message::FocusChecked { .. }
                | Message::CopyResolved { .. }
                | Message::Traverse(..)
        ) {
            sink.record(
                "integration.status.interaction",
                crate::view::status::PANEL_ID,
                &format!("{message:?}; prior focus={focus:?}; open={open}"),
                [0.0; 4],
            );
        }
    });
}
/// Record pointer entry or exit with panel visibility and latch state.
pub(crate) fn hover_transition(inside: bool, open: bool, latched: bool) {
    super::reporting::record!(
        "integration.status.hover",
        crate::view::status::PANEL_ID,
        if inside { "inside" } else { "outside" },
        [
            f64::from(u8::from(open)),
            f64::from(u8::from(latched)),
            0.0,
            0.0,
        ],
    );
}
/// Define the notice content permitted during each status exercise.
#[derive(Clone, Copy)]
enum Expected {
    /// Expect an admission warning for an unavailable training stop.
    Stop,
    /// Exercise a long multiline memory failure from training.
    Oom,
    /// Distinguish the provider error by origin and exact detail.
    Provider,
    /// Use a brief compute failure to exercise multiple notice rows.
    ShortTraining,
}
impl Expected {
    /// Compare origin, severity, error kind, title and complete detail.
    fn matches(self, notice: &Notice) -> bool {
        let (origin, severity, kind, title, detail) = match self {
            Self::Stop => (
                Origin::Admission(crate::generated::ApplicationIntentEndpoint::TrainingStop),
                Severity::Warning,
                UiErrorKind::Busy,
                "Operation already running",
                STOP_DETAIL,
            ),
            Self::Oom => (
                Origin::Compute(crate::generated::FeatureId::Train),
                Severity::Error,
                UiErrorKind::Failed,
                "Operation failed",
                oom_detail(),
            ),
            Self::ShortTraining => (
                Origin::Compute(crate::generated::FeatureId::Train),
                Severity::Error,
                UiErrorKind::Failed,
                "Operation failed",
                "Status acceptance training failure",
            ),
            Self::Provider => (
                Origin::Provider,
                Severity::Error,
                UiErrorKind::Failed,
                "Operation failed",
                SECOND_DETAIL,
            ),
        };
        notice.origin == origin
            && notice.severity == severity
            && notice.kind == kind
            && notice.title == title
            && notice.detail == detail
    }
}
/// Return the sole matching notice identity for the fixture or native stop case.
pub(super) fn expected_initial(model: &ApplicationModel, fixture: bool) -> Option<NoticeId> {
    let notice = model.notices.latest()?;
    (model.notices.len() == 1
        && (if fixture {
            Expected::Oom
        } else {
            Expected::Stop
        })
        .matches(notice))
    .then_some(notice.id)
}
/// Track allowed notices and clipboard evidence across status and workflow exercises.
#[derive(Default)]
pub(super) struct Evidence {
    /// Require the same notice identity until the expected dismissal.
    allowed: Option<NoticeId>,
    /// Count a desktop fallback warning only once per capture session.
    fallback_session: Option<u64>,
    /// Number of retained fallback rows permitted across screen capture restarts.
    fallback_count: usize,
    /// Remember the transport error identity throughout a deliberate viewer disconnect.
    outage: Option<NoticeId>,
    /// Reject the outage notice if it returns after successful reconnection.
    outage_removed: bool,
    /// Retain the exact expected clipboard text or allowed failure detail.
    payload: Option<String>,
    /// Isolate simulated failures in a cloned application model.
    pub(super) fixture: Option<ApplicationModel>,
    /// Prevent overlapping measurement, input or clipboard callbacks.
    waiting: bool,
    /// Skip the healthy status sequence after its final stage succeeds.
    healthy_completed: bool,
    /// Read selected detail text before advancing beyond stage three.
    selection_pending: bool,
    /// Associate each expected fixture row with its assigned notice identity.
    pair: Vec<(NoticeId, Expected)>,
    /// Permit removal of exactly this row while dismissal settles.
    removing: Option<NoticeId>,
    /// Run panel, settings and theme restoration once per fixture.
    cleanup_started: bool,
    /// Track a real file dialog until cleanup can retire even a late open reply.
    dialog_started: bool,
    /// Select the long memory failure and enable restoration at fixture exit.
    fixture_mode: bool,
    /// Theme preference to reinstate after testing dark mode.
    original_dark: Option<bool>,
}
impl Evidence {
    /// Clear the wait flag for an unfinished healthy exercise and reject repeats.
    pub(super) fn begin_healthy(&mut self) -> bool {
        if self.healthy_completed {
            false
        } else {
            self.waiting = false;
            true
        }
    }
    /// Allow only the exact notices expected by the active phase and session.
    pub(super) fn permits(&mut self, phase: &Phase, model: &ApplicationModel) -> bool {
        if matches!(phase, Phase::Disabled | Phase::Complete | Phase::Failed) {
            return true;
        }
        if let Phase::Workflows(
            super::workflows::Step::Screen(_) | super::workflows::Step::Review(_),
        ) = phase
        {
            // Status retains prior warnings across Stop and the next Start.
            if let Some(live) = &model.live_snapshot
                && live.running
                && live.capture.desktoptransport
                    == Some(crate::generated::DesktopTransport::PipeWire)
                && !live.capture.transportrefusal.is_empty()
                && let Some(path) = live.capture.desktop_transfer_label()
            {
                let session = live.capture.identity.session;
                if self.fallback_session != Some(session) {
                    self.fallback_count += 1;
                    self.fallback_session = Some(session);
                }
                if !model.notices.latest().is_some_and(|row| {
                    row.detail.rsplit_once('\n')
                        == Some((live.capture.transportrefusal.as_str(), path))
                }) {
                    return false;
                }
            }
            use super::workflows::{Step, live_screen::Stage};
            if matches!(
                phase,
                Phase::Workflows(Step::Screen(Stage::ShowLastFrame(_)))
            ) {
                self.fallback_count = self.fallback_count.min(model.notices.len());
            }
            return model.notices.len() == self.fallback_count
                && model.notices.rows().all(|notice| {
                    notice.origin == Origin::LiveDesktop
                        && notice.severity == Severity::Warning
                        && notice.kind == UiErrorKind::Busy
                        && notice.title == "Desktop DMA fallback"
                        && notice.occurrences == 1
                });
        }
        if let Phase::Workflows(super::workflows::Step::Keypoints(stage)) = phase {
            let live_failure = |notice: &Notice| {
                notice.origin == Origin::Compute(crate::generated::FeatureId::Live)
                    && notice.severity == Severity::Error
                    && notice.kind == UiErrorKind::Failed
                    && notice.title == "Operation failed"
            };
            // The provider prepares independently while capture is in its crop
            // editor, so the deliberately removed artifact can fail before Apply.
            if matches!(
                stage,
                super::workflows::keypoints::Stage::FailedCrop
                    | super::workflows::keypoints::Stage::Failed
            ) && self.allowed.is_none()
                && model.notices.len() == 1
                && let (Some(notice), Some(selection)) =
                    (model.notices.latest(), model.settings_snapshot.as_ref())
            {
                let artifact = &selection.settingsstate.workflows.live.request.onnxpath;
                if !artifact.is_empty()
                    && live_failure(notice)
                    && notice.detail
                        == format!(
                            "selected model artifact is unavailable: {artifact} (No such file or directory)"
                        )
                {
                    self.allowed = Some(notice.id);
                    self.payload = Some(notice.detail.clone());
                }
            }
            return if let Some(id) = self.allowed {
                model.notices.len() == 1
                    && model.notices.get(id).is_some_and(|notice| {
                        live_failure(notice) && Some(&notice.detail) == self.payload.as_ref()
                    })
            } else {
                model.notices.is_empty()
            };
        }
        if matches!(phase, Phase::ViewerAwaitDisconnect | Phase::ViewerReconnect) {
            if model.notices.is_empty() {
                if self.outage.is_none() {
                    return matches!(phase, Phase::ViewerAwaitDisconnect)
                        && model.connection == crate::view_model::ConnectionState::Connected;
                }
                if matches!(phase, Phase::ViewerReconnect)
                    && model.connection == crate::view_model::ConnectionState::Connected
                {
                    self.outage_removed = true;
                    return true;
                }
                return false;
            }
            if self.outage_removed {
                return false;
            }
            if model.notices.len() != 1 {
                return false;
            }
            let notice = model.notices.latest().unwrap();
            if notice.origin != Origin::Transport
                || notice.severity != Severity::Error
                || notice.kind != UiErrorKind::Transport
                || notice.title != "Connection interrupted"
                || notice.detail != "rendered continuity acceptance"
            {
                return false;
            }
            if self.outage.is_none() {
                self.outage = Some(notice.id);
            }
            return Some(notice.id) == self.outage;
        }
        self.outage = None;
        self.outage_removed = false;
        let status_step = matches!(
            phase,
            Phase::AwaitStatusNotice
                | Phase::StatusTrigger
                | Phase::StatusPanel
                | Phase::StatusCopy
                | Phase::AwaitStatusCopy
                | Phase::AwaitStatusClipboard
                | Phase::StatusExercise(_)
                | Phase::StatusDismiss
                | Phase::AwaitStatusDismissed
        );
        if !status_step {
            self.allowed = None;
            self.payload = None;
            return model.notices.is_empty();
        }
        if matches!(phase, Phase::AwaitStatusNotice) && self.allowed.is_none() {
            if model.notices.is_empty() {
                return true;
            }
            let Some(id) = expected_initial(model, self.fixture_mode) else {
                return false;
            };
            self.allowed = Some(id);
            let notice = model.notices.get(id).unwrap();
            self.payload = Some(format!("{}\n\n{}", notice.title, notice.detail));
            super::reporting::record!(
                "integration.status.notice",
                "status.panel",
                if self.fixture_mode {
                    "oom-added"
                } else {
                    "stop-added"
                },
                [id.0 as f64, 1.0, 0.0, 0.0],
            );
        }
        if matches!(phase, Phase::AwaitStatusDismissed) && model.notices.is_empty() {
            return true;
        }
        model.notices.len() == 1
            && model.notices.rows().all(|notice| {
                Some(notice.id) == self.allowed
                    && (if self.fixture_mode {
                        Expected::Oom
                    } else {
                        Expected::Stop
                    })
                    .matches(notice)
            })
    }
    /// Validate expected fixture rows and tolerate only the removal currently in flight.
    pub(super) fn fixture_valid(&self, stage: u32) -> bool {
        let Some(model) = &self.fixture else {
            return false;
        };
        if stage >= 50 {
            return self.pair.iter().all(|(id, expected)| {
                model
                    .notices
                    .get(*id)
                    .is_some_and(|notice| expected.matches(notice))
                    || Some(*id) == self.removing
            }) && model.notices.rows().all(|notice| {
                self.pair
                    .iter()
                    .any(|(id, expected)| notice.id == *id && expected.matches(notice))
            });
        }
        if (32..=36).contains(&stage) {
            return model.notices.is_empty();
        }
        model.notices.len() == 1
            && model
                .notices
                .rows()
                .all(|notice| Some(notice.id) == self.allowed && Expected::Oom.matches(notice))
    }
    /// Require exact title, blank line and detail readback before dismissing the notice.
    pub(super) fn clipboard_read(
        &mut self,
        driver: &mut Driver,
        result: Result<std::sync::Arc<iced::clipboard::Content>, iced::clipboard::Error>,
    ) {
        if !matches!(driver.phase, Phase::AwaitStatusClipboard) {
            return;
        }
        let exact = result.as_ref().is_ok_and(|content| matches!(content.as_ref(), iced::clipboard::Content::Text(text) if Some(text.as_str()) == self.payload.as_deref()));
        if exact {
            super::reporting::record!(
                "integration.status.clipboard",
                crate::view::status::PANEL_ID,
                "exact-title-blank-line-detail",
                [1.0, 0.0, 0.0, 0.0],
            );
            driver.phase = Phase::StatusDismiss;
        } else {
            driver.fail("Status clipboard readback differed from its complete title and detail");
        }
    }
}
impl super::Controller {
    /// Start clipboard verification after successful copy of the awaited notice or fail on copy
    /// error.
    pub(crate) fn status_copied(
        &mut self,
        token: CopyToken,
        success: bool,
    ) -> Task<crate::message::Message> {
        if !matches!(self.driver.phase, Phase::AwaitStatusCopy)
            || self.status.allowed != Some(token.id)
        {
            return Task::none();
        }
        if !success {
            self.driver.fail("Status Copy failed");
            return Task::none();
        }
        self.driver.phase = Phase::AwaitStatusClipboard;
        let generation = self.driver.generation;
        iced::clipboard::read(iced::clipboard::Kind::Text).map(move |result| {
            crate::message::Message::Integration(Message::Scoped {
                generation,
                receipt: None,
                message: Box::new(Message::StatusClipboardRead(result)),
            })
        })
    }
}

/// Supply an 82-line allocation failure with a long path near the end.
fn oom_detail() -> &'static str {
    /// Share the same lazily constructed failure text across measurements and comparisons.
    static DETAIL: std::sync::OnceLock<String> = std::sync::OnceLock::new();
    DETAIL.get_or_init(|| {
        format!(
            "CUDA out of memory: first line\n{}\nCUDA allocation failed: last line",
            (0..80)
                .map(|line| if line == 79 {
                    "Allocation 79: /data/training/model/checkpoint/device/allocator/state".into()
                } else {
                    format!("Allocation {line:02}: CUDA memory")
                })
                .collect::<Vec<_>>()
                .join("\n")
        )
    })
}
/// Construct a new terminal memory failure from the training snapshot, panicking if the snapshot is
/// absent.
pub(super) fn oom_event(model: &ApplicationModel) -> crate::generated::ApplicationEvent {
    let mut snapshot = model.workflow.training.clone().unwrap();
    snapshot.revision += 1;
    snapshot.local.generationfrontier += 1;
    snapshot.local.terminal.generation = snapshot.local.generationfrontier;
    snapshot.local.terminal.outcome = crate::generated::ComputeOperationOutcome::Failed;
    snapshot.local.active = false;
    snapshot.local.terminal.detail = oom_detail().into();
    crate::generated::ApplicationEvent::TrainingTrainingChanged(crate::generated::TrainingChanged {
        snapshot,
    })
}
impl Evidence {
    /// Reduce a short training or provider failure into the fixture and retain its notice ID.
    fn add_pair_notice(&mut self, expected: Expected) {
        let model = self.fixture.as_mut().unwrap();
        let mut snapshot = model.workflow.training.clone().unwrap();
        snapshot.revision += 1;
        match expected {
            Expected::Provider => {
                snapshot.offers.revision += 1;
                snapshot.offers.outcome = crate::generated::ProviderQueryOutcome::Failed;
                snapshot.offers.detail = SECOND_DETAIL.into();
            }
            Expected::ShortTraining => {
                snapshot.local.generationfrontier += 1;
                snapshot.local.terminal.generation = snapshot.local.generationfrontier;
                snapshot.local.terminal.outcome = crate::generated::ComputeOperationOutcome::Failed;
                snapshot.local.terminal.detail = "Status acceptance training failure".into();
            }
            _ => unreachable!(),
        }
        model.reduce_event(crate::generated::ApplicationEvent::TrainingTrainingChanged(
            crate::generated::TrainingChanged { snapshot },
        ));
        if let Some(notice) = model
            .notices
            .latest()
            .filter(|notice| expected.matches(notice))
        {
            self.pair.push((notice.id, expected));
            super::reporting::record!(
                "integration.status.notice",
                "status.panel",
                "pair-added",
                [notice.id.0 as f64, self.pair.len() as f64, 0.0, 0.0],
            );
        }
    }
    /// Wait for settings and dialogs to settle and verify each expected fixture change.
    pub(super) fn prepare(
        &mut self,
        driver: &mut Driver,
        model: &ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
    ) -> bool {
        let Phase::StatusExercise(stage) = driver.phase else {
            return false;
        };
        if self.waiting {
            if !self.fixture_valid(stage) {
                driver.fail("Status callback changed undeclared notice identities or content");
                return false;
            }
            return true;
        }
        if matches!(stage, 38 | 44)
            && (settings.has_local_edits() || model.native_settings_unsettled())
        {
            return false;
        }
        if stage == 44 {
            self.dialog_started = true;
        }
        if self.dialog_started {
            let fixture = self.fixture.as_mut().unwrap();
            fixture.clear_dialog_context();
            if let Some(context) = model.dialog_context() {
                if let crate::generated::FileDialogTarget::SettingsFieldTarget(target) =
                    context.target
                {
                    if let Some(fact) = crate::generated::FILE_DIALOGS
                        .iter()
                        .find(|fact| fact.stable_field_id == target.stableid)
                    {
                        if fixture
                            .register_dialog(fact, crate::generated::FeatureId::Train)
                            .is_err()
                        {
                            driver.fail("Status dialog context projection failed");
                            return false;
                        }
                    }
                }
            }
            fixture.file_dialog = model.file_dialog.clone();
        }
        if stage == 45 && !model.dialog_browse_available() {
            return false;
        }
        if stage == 49 && model.dialog_context().is_some() {
            return false;
        }
        if stage == 50 && self.pair.is_empty() {
            self.add_pair_notice(Expected::ShortTraining);
            self.add_pair_notice(Expected::Provider);
        }
        if stage == 53 && self.pair.len() == 1 {
            self.add_pair_notice(Expected::ShortTraining);
        }
        if matches!(stage, 52 | 55 | 57) {
            if let Some(id) = self.removing.take() {
                if self.fixture.as_ref().unwrap().notices.get(id).is_some() {
                    driver.fail("Status row dismissal did not remove its exact identity");
                    return false;
                }
                self.pair.retain(|(expected, _)| *expected != id);
                super::reporting::record!(
                    "integration.status.notice",
                    "status.panel",
                    "pair-removed",
                    [id.0 as f64, self.pair.len() as f64, 0.0, 0.0],
                );
            }
        }
        if (matches!(stage, 50 | 53) && self.pair.len() != 2) || !self.fixture_valid(stage) {
            driver.fail("Status fixture notice identity/content/delta mismatch");
            return false;
        }
        true
    }
    /// Release simulated state, restore interaction settings and keep cancelling a late real
    /// dialog.
    pub(super) fn cleanup(&mut self, model: &ApplicationModel) -> Task<crate::message::Message> {
        if !self.fixture_mode {
            return Task::none();
        }
        self.fixture = None;
        let mut tasks = Vec::new();
        if !self.cleanup_started {
            self.cleanup_started = true;
            tasks.push(Task::done(crate::message::Message::Status(
                crate::view::status::Message::Close,
            )));
            #[cfg(target_arch = "wasm32")]
            status_restore_js();
            tasks.push(Task::done(crate::message::Message::Settings(
                crate::view::settings::Message::ResetCancelled,
            )));
            tasks.push(Task::done(crate::message::Message::Settings(
                crate::view::settings::Message::Close,
            )));
            if let Some(dark) = self.original_dark {
                tasks.push(Task::done(crate::message::Message::Settings(
                    crate::view::settings::Message::DarkModeChanged(dark),
                )));
            }
        }
        // An Open reply may arrive after cancellation. Keep the cleanup owner
        // until the real dialog becomes stoppable or its context is retired.
        if self.dialog_started
            && let Some(stop) = crate::view::file_dialog::Message::cancel(model)
        {
            tasks.push(Task::done(crate::message::Message::FileDialog(stop)));
        }
        if model.dialog_context().is_none() {
            self.dialog_started = false;
        }
        Task::batch(tasks)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn generated_oom_fixture_uses_the_live_reducer_and_exact_notice_allowlist() {
        let mut model = crate::view_model::test_support::bootstrapped();
        model.reduce_event(oom_event(&model));
        let mut evidence = Evidence::default();
        evidence.fixture = Some(model.clone());
        evidence.fixture_mode = true;
        assert!(evidence.permits(&Phase::AwaitStatusNotice, &model));
        let notice = model.notices.latest().unwrap();
        assert!(
            notice
                .detail
                .starts_with("CUDA out of memory: first line\n")
        );
        assert!(notice.detail.ends_with("CUDA allocation failed: last line"));
        assert!(notice.detail.contains("Allocation 40:"));
        model.report_error(
            crate::view_model::notices::Origin::Protocol,
            crate::view_model::UiError::protocol("unexpected"),
        );
        assert!(!evidence.permits(&Phase::StatusCopy, &model));
    }

    #[test]
    fn inactive_stop_requires_exact_source_severity_detail_and_identity() {
        let mut model = crate::view_model::test_support::bootstrapped();
        model.report_admission_error(
            crate::generated::ApplicationIntentEndpoint::TrainingStop,
            crate::view_model::UiError::busy("unrelated warning"),
        );
        let mut evidence = Evidence::default();
        assert!(!evidence.permits(&Phase::AwaitStatusNotice, &model));
        model.notices.dismiss_all();
        model.notices.clear_condition(Origin::Admission(
            crate::generated::ApplicationIntentEndpoint::TrainingStop,
        ));
        model.report_admission_error(
            crate::generated::ApplicationIntentEndpoint::TrainingStop,
            crate::view_model::UiError::busy(STOP_DETAIL),
        );
        assert!(evidence.permits(&Phase::AwaitStatusNotice, &model));
        let id = evidence.allowed.unwrap();
        model.notices.dismiss(id);
        assert!(!evidence.permits(&Phase::StatusCopy, &model));
        assert!(evidence.permits(&Phase::AwaitStatusDismissed, &model));
        model.notices.clear_condition(Origin::Admission(
            crate::generated::ApplicationIntentEndpoint::TrainingStop,
        ));
        model.report_admission_error(
            crate::generated::ApplicationIntentEndpoint::TrainingStop,
            crate::view_model::UiError::busy(STOP_DETAIL),
        );
        assert!(!evidence.permits(&Phase::AwaitStatusDismissed, &model));
    }

    #[test]
    fn generated_pair_allows_only_declared_row_removal() {
        let mut evidence = Evidence {
            fixture: Some(crate::view_model::test_support::bootstrapped()),
            ..Evidence::default()
        };
        evidence.add_pair_notice(Expected::ShortTraining);
        evidence.add_pair_notice(Expected::Provider);
        assert_eq!(evidence.pair.len(), 2);
        assert!(evidence.fixture_valid(50));
        let first = evidence.pair[0].0;
        evidence.fixture.as_mut().unwrap().notices.dismiss(first);
        assert!(!evidence.fixture_valid(50));
        evidence.removing = Some(first);
        assert!(evidence.fixture_valid(50));
        evidence.fixture.as_mut().unwrap().report_error(
            crate::view_model::notices::Origin::Protocol,
            crate::view_model::UiError::protocol("unexpected"),
        );
        assert!(!evidence.fixture_valid(50));
    }

    #[test]
    fn reconnect_permits_only_the_exact_expected_transport_episode() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut evidence = Evidence::default();
        model.peer_disconnected(crate::view_model::UiError::transport(
            "rendered continuity acceptance",
        ));
        assert!(evidence.permits(&Phase::ViewerAwaitDisconnect, &model));
        assert!(evidence.permits(&Phase::ViewerReconnect, &model));
        model.report_error(
            crate::view_model::notices::Origin::Protocol,
            crate::view_model::UiError::protocol("unexpected during reconnect"),
        );
        assert!(!evidence.permits(&Phase::ViewerReconnect, &model));
    }
}

impl super::Controller {
    /// Borrow the fixture model while active or the supplied application model otherwise.
    pub(crate) fn status_model<'a>(&'a self, model: &'a ApplicationModel) -> &'a ApplicationModel {
        self.status.fixture.as_ref().unwrap_or(model)
    }
    /// Route notice mutations into the fixture store when present.
    pub(crate) fn status_notices<'a>(
        &'a mut self,
        notices: &'a mut crate::view_model::notices::NoticeStore,
    ) -> &'a mut crate::view_model::notices::NoticeStore {
        self.status
            .fixture
            .as_mut()
            .map_or(notices, |model| &mut model.notices)
    }
    /// Clone the model, inject a training failure and save the original theme for cleanup.
    pub(super) fn begin_status_fixture(&mut self, model: &ApplicationModel) {
        let mut fixture = model.clone();
        fixture.reduce_event(oom_event(&fixture));
        self.status.original_dark = model
            .settings_snapshot
            .as_ref()
            .map(|state| state.settingsstate.ui.darkmode);
        self.status.fixture = Some(fixture);
        self.status.fixture_mode = true;
        self.status.allowed = None;
        self.status.payload = None;
        self.driver.phase = Phase::AwaitStatusNotice;
    }
}

#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen(module = "/src/integration_control/browser.mjs")]
extern "C" {
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationStatusRestore)]
    //// Restore browser-side environment overrides made during status exercises.
    fn status_restore_js();
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationStatusDraw)]
    //// Pass actual status paint and focus evidence to the browser.
    fn status_draw_js(control: &str, facts: &[f64]);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationStatusExercise)]
    //// Exercise one browser interaction with measured rectangles and expected focus.
    fn status_exercise_js(
        stage: u32,
        bounds: &[f64],
        focused: &str,
        completed: &wasm_bindgen::JsValue,
    );
}
/// Publish status colors, animation environment and focus ring from the rendered control.
pub(crate) fn control_draw(
    control: crate::view::status::Control,
    bounds: iced::Rectangle,
    theme: &crate::fluent_theme::Theme,
    alert: bool,
    focused: bool,
    environment: crate::view::status::environment::State,
    style: iced::widget::button::Style,
    ring: Option<(iced::Rectangle, iced::Border)>,
) {
    if !super::reporting_enabled() {
        return;
    }
    #[cfg(target_arch = "wasm32")]
    {
        let color = match style.background {
            Some(iced::Background::Color(color)) => color,
            _ => iced::Color::TRANSPARENT,
        };
        let success = theme.tokens().status_success_foreground1;
        let (outline, stroke) = ring.unwrap_or_default();
        status_draw_js(
            &control.id(),
            &[
                bounds.x as f64,
                bounds.y as f64,
                bounds.width as f64,
                bounds.height as f64,
                theme.is_dark() as u8 as f64,
                alert as u8 as f64,
                environment.visible as u8 as f64,
                environment.reduced_motion as u8 as f64,
                color.r as f64,
                color.g as f64,
                color.b as f64,
                style.border.width as f64,
                f64::from(u8::from(focused)),
                style.border.color.r.into(),
                style.border.color.g.into(),
                style.border.color.b.into(),
                style.text_color.r.into(),
                style.text_color.g.into(),
                style.text_color.b.into(),
                success.r.into(),
                success.g.into(),
                success.b.into(),
                outline.x.into(),
                outline.y.into(),
                outline.width.into(),
                outline.height.into(),
                stroke.width.into(),
                stroke.color.r.into(),
                stroke.color.g.into(),
                stroke.color.b.into(),
            ],
        );
    }
    #[cfg(not(target_arch = "wasm32"))]
    let _ = (
        control,
        bounds,
        theme,
        alert,
        focused,
        environment,
        style,
        ring,
    );
}

/// Inputs from the mounted editor. Only the Status acceptance operation
/// reflows the fixture text. Ordinary draws neither copy nor shape it.
pub(crate) struct DetailMetrics {
    /// Use the mounted detail editor's typeface for reference line measurements.
    pub font: iced::Font,
    /// Apply the editor's optional text scaling during reflow.
    pub scale: Option<f32>,
    /// Match the rendered text size in logical pixels.
    pub size: iced::Pixels,
}

/// Measure exposed input targets and stable page anchors across nested scrolling.
struct StatusLayout {
    /// Map widget identities to their first requested rectangle slot.
    targets: std::collections::HashMap<iced::widget::Id, usize>,
    /// Ordered measurements with a final slot reserved for a detail text band.
    bounds: Vec<iced::Rectangle>,
    /// Choose a zero-based fixture line for the current selection or scrolling exercise.
    line: Option<usize>,
    /// Accumulated ancestor scroll offsets applied to measured geometry.
    translation: iced::Vector,
    /// Defer the next viewport and scroll offset until descending into its children.
    pending: Option<(iced::Vector, iced::Rectangle)>,
    /// Intersection of the enclosing scroll viewports.
    clip: Option<iced::Rectangle>,
}

impl StatusLayout {
    /// Reserve output slots and choose first, middle or last fixture text according to stage.
    fn new(controls: impl IntoIterator<Item = String>, stage: u32) -> Self {
        let mut bounds = Vec::new();
        let mut targets = std::collections::HashMap::new();
        for control in controls {
            targets
                .entry(iced::widget::Id::from(control))
                .or_insert(bounds.len());
            bounds.push(iced::Rectangle::default());
        }
        bounds.push(iced::Rectangle::default());
        Self {
            targets,
            bounds,
            line: match stage {
                0 | 3 => Some(0),
                1 => Some(41),
                2 => Some(81),
                _ => None,
            },
            translation: iced::Vector::ZERO,
            pending: None,
            clip: None,
        }
    }

    /// Preserve full editor and anchor bounds while clipping input recipients to exposed areas.
    fn capture(&mut self, id: Option<&iced::widget::Id>, bounds: iced::Rectangle) {
        let Some(&index) = id.and_then(|id| self.targets.get(id)) else {
            return;
        };
        let bounds = bounds - self.translation;
        // Stable page anchors and full editor geometry are compared across
        // scrolling. Every input recipient uses its exposed hit area.
        self.bounds[index] = if matches!(index, 3 | 5 | 6 | 11..=15) {
            bounds
        } else {
            self.clip.map_or(bounds, |clip| {
                bounds.intersection(&clip).unwrap_or_default()
            })
        };
    }
}

impl iced::advanced::widget::Operation<Vec<iced::Rectangle>> for StatusLayout {
    /// Scope translated coordinates and nested clipping to the current subtree.
    fn traverse(
        &mut self,
        visit: &mut dyn FnMut(&mut dyn iced::advanced::widget::Operation<Vec<iced::Rectangle>>),
    ) {
        let (translation, clip) = (self.translation, self.clip);
        if let Some((offset, viewport)) = self.pending.take() {
            self.translation += offset;
            self.clip = Some(viewport);
        }
        visit(self);
        (self.translation, self.clip) = (translation, clip);
    }
    /// Measure a named container using the active scroll context.
    fn container(&mut self, id: Option<&iced::widget::Id>, bounds: iced::Rectangle) {
        self.capture(id, bounds);
    }
    /// Capture an input field by identity without reading its value.
    fn field(
        &mut self,
        id: Option<&iced::widget::Id>,
        bounds: iced::Rectangle,
        _: iced::advanced::widget::operation::Field<'_>,
    ) {
        self.capture(id, bounds);
    }
    /// Measure a scroll container and prepare its intersected viewport for child traversal.
    fn scrollable(
        &mut self,
        id: Option<&iced::widget::Id>,
        bounds: iced::Rectangle,
        _: iced::Rectangle,
        translation: iced::Vector,
        _: &mut dyn iced::advanced::widget::operation::Scrollable,
    ) {
        self.capture(id, bounds);
        let viewport = bounds - self.translation;
        self.pending = Some((
            translation,
            self.clip.map_or(viewport, |clip| {
                viewport.intersection(&clip).unwrap_or_default()
            }),
        ));
    }
    /// Reflow the fixture with mounted metrics and locate the requested line when total heights
    /// agree.
    fn custom(
        &mut self,
        _: Option<&iced::widget::Id>,
        bounds: iced::Rectangle,
        state: &mut dyn std::any::Any,
    ) {
        use iced::advanced::text::{self, Editor};
        let (Some(line), Some(metrics)) = (self.line, state.downcast_ref::<DetailMetrics>()) else {
            return;
        };
        let detail = bounds - self.translation;
        if detail.width <= 0.0 || detail.height <= 0.0 {
            return;
        }
        let height = |content: &str| {
            if content.is_empty() {
                return 0.0;
            }
            /// Use Iced's renderer editor for the independent text height calculation.
            type Reference = <iced::Renderer as text::Renderer>::Editor;
            let mut reference = Reference::with_text(content);
            reference.update(
                iced::Size::new(detail.width, f32::INFINITY),
                metrics.font,
                metrics.size,
                text::LineHeight::default(),
                text::Wrapping::WordOrGlyph,
                metrics.scale,
                &mut text::highlighter::PlainText,
            );
            reference.min_bounds().height
        };
        let source = oom_detail();
        let mut lines = source.split('\n');
        let mut prefix = 0_usize;
        for _ in 0..line {
            prefix += lines.next().unwrap().len() + 1;
        }
        let top = height(&source[..prefix.saturating_sub(1)]);
        let band = height(lines.next().unwrap());
        if (height(source) - detail.height).abs() < 0.1 {
            *self.bounds.last_mut().unwrap() = iced::Rectangle {
                y: detail.y + top,
                height: band,
                ..detail
            };
        }
    }
    /// Return all measured rectangles in requested order, leaving missing targets empty.
    fn finish(&self) -> iced::advanced::widget::operation::Outcome<Vec<iced::Rectangle>> {
        iced::advanced::widget::operation::Outcome::Some(self.bounds.clone())
    }
}

impl Evidence {
    /// Issue one stage measurement or pending selection read and wait for its callback.
    pub(super) fn exercise(&mut self, driver: &Driver) -> Task<crate::message::Message> {
        let Phase::StatusExercise(stage) = driver.phase else {
            return Task::none();
        };
        if self.waiting {
            return Task::none();
        }
        self.waiting = true;
        if self.selection_pending {
            let generation = driver.generation;
            return iced::clipboard::read(iced::clipboard::Kind::Text).map(move |result| {
                crate::message::Message::Integration(Message::Scoped {
                    generation,
                    receipt: None,
                    message: Box::new(Message::StatusSelectionRead(result)),
                })
            });
        }
        let id = self.allowed.expect("Status fixture observation").0;
        let first = self.pair.first().map_or(id, |(id, _)| id.0);
        let last = self.pair.last().map_or(id, |(id, _)| id.0);
        let controls = [
            crate::view::status::TRIGGER_ID.to_owned(),
            "navigation.settings".into(),
            crate::view::status::PANEL_ID.into(),
            format!("status.{id}.detail"),
            crate::view::status::CLOSE_ID.into(),
            "train.primary".into(),
            "navigation.train".into(),
            "settings.modal".into(),
            "settings.close".into(),
            "settings.dark_mode".into(),
            "navigation.live".into(),
            "train.offers.find".into(),
            "train.offers.clear".into(),
            "train.remote.start".into(),
            "train.remote.stop".into(),
            "train.remote.retry_reconciliation".into(),
            "settings.reset".into(),
            "settings.reset.confirm".into(),
            "dialog.file.active".into(),
            "dialog.file.stop".into(),
            "train.dataset.browse".into(),
            format!("status.{first}.copy"),
            format!("status.{first}.dismiss"),
            format!("status.{last}.copy"),
            format!("status.{last}.dismiss"),
            "settings.reset.cancel".into(),
            "status.scroll".into(),
            crate::view::status::INFO_ID.into(),
        ];
        let generation = driver.generation;
        let measurement = iced::advanced::widget::operate(StatusLayout::new(controls, stage)).map(
            move |bounds| {
                crate::message::Message::Integration(Message::Scoped {
                    generation,
                    receipt: None,
                    message: Box::new(Message::StatusMeasured { stage, bounds }),
                })
            },
        );
        let measurement = if stage == 44 {
            super::widget_ops::scroll_control_into_view(
                "train.dataset.browse".into(),
                super::widget_ops::AnnotationReveal::Control,
            )
            .chain(measurement)
        } else {
            measurement
        };
        let focus = match stage {
            11 | 50 => Some(crate::view::status::TRIGGER_ID.to_owned()),
            51 | 56 => {
                self.removing = Some(NoticeId(first));
                Some(format!("status.{first}.dismiss"))
            }
            54 => {
                self.removing = Some(NoticeId(last));
                Some(format!("status.{last}.dismiss"))
            }
            _ => None,
        };
        if let Some(control) = focus {
            iced::widget::operation::focus(control).chain(measurement)
        } else {
            measurement
        }
    }
    /// Forward current-stage geometry and expected focus to the browser, ignoring stale
    /// measurements.
    pub(super) fn measured(
        &mut self,
        driver: &mut Driver,
        stage: u32,
        bounds: Vec<iced::Rectangle>,
    ) {
        if driver.phase != Phase::StatusExercise(stage) {
            return;
        }
        #[cfg(target_arch = "wasm32")]
        if let Some(mut output) = super::probe::scenario_output() {
            output.receipt = None;
            let callback = wasm_bindgen::closure::Closure::once_into_js(move |success: bool| {
                output.send(Message::StatusExercised { stage, success })
            });
            let bounds: Vec<_> = bounds
                .into_iter()
                .flat_map(|rect| {
                    [
                        rect.x as f64,
                        rect.y as f64,
                        rect.width as f64,
                        rect.height as f64,
                    ]
                })
                .collect();
            use crate::view::status::Control;
            let focused = match stage {
                13 => Some(Control::Close),
                14 | 57 => Some(Control::Trigger),
                51 | 56 => self.pair.first().map(|(id, _)| Control::Dismiss(*id)),
                54 => self.pair.last().map(|(id, _)| Control::Dismiss(*id)),
                52 | 55 => self.pair.first().map(|(id, _)| Control::Copy(*id)),
                _ => None,
            };
            status_exercise_js(
                stage,
                &bounds,
                &focused.map(Control::id).unwrap_or_default(),
                &callback,
            );
        }
        #[cfg(not(target_arch = "wasm32"))]
        let _ = bounds;
    }
    /// Require the selected text to match the entire notice detail exactly, excluding its title.
    pub(super) fn selection_read(
        &mut self,
        driver: &mut Driver,
        result: Result<std::sync::Arc<iced::clipboard::Content>, iced::clipboard::Error>,
    ) {
        if !self.selection_pending || driver.phase != Phase::StatusExercise(3) {
            return;
        }
        self.selection_pending = false;
        self.waiting = false;
        let expected = self
            .payload
            .as_deref()
            .and_then(|payload| payload.split_once("\n\n"))
            .map(|(_, detail)| detail);
        let actual = result
            .as_ref()
            .ok()
            .and_then(|content| match content.as_ref() {
                iced::clipboard::Content::Text(text) => Some(text.as_str()),
                _ => None,
            });
        let exact = expected.is_some() && actual == expected;
        super::reporting::emit(|sink| {
            let detail = match &result {
                Err(error) => format!("read failed: {error:?}"),
                Ok(_) if exact => "exact detail".into(),
                Ok(_) => format!(
                    "mismatch; common prefix bytes={}",
                    expected.zip(actual).map_or(0, |(expected, actual)| expected
                        .bytes()
                        .zip(actual.bytes())
                        .take_while(|(a, b)| a == b)
                        .count())
                ),
            };
            sink.record(
                "integration.status.selection_readback",
                crate::view::status::PANEL_ID,
                &detail,
                [
                    expected.map_or(0, str::len) as f64,
                    actual.map_or(0, str::len) as f64,
                    expected.map_or(0, |text| text.lines().count()) as f64,
                    actual.map_or(0, |text| text.lines().count()) as f64,
                ],
            );
        });
        if !exact {
            driver.fail("Status text selection did not copy every original detail line");
            return;
        }
        super::reporting::record!(
            "integration.status.selection",
            crate::view::status::PANEL_ID,
            "exact-selected-detail",
            [1.0, 0.0, 0.0, 0.0],
        );
        driver.phase = Phase::StatusExercise(4);
    }
    /// Reject failed browser evidence and advance through selection, dialog and dismissal branches.
    #[cfg(target_arch = "wasm32")]
    pub(super) fn exercised(&mut self, driver: &mut Driver, stage: u32, success: bool) {
        if driver.phase != Phase::StatusExercise(stage) {
            return;
        }
        self.waiting = false;
        if !success {
            driver.fail("Status rendered interaction evidence failed");
            return;
        }
        super::reporting::record!(
            "integration.status.stage",
            "status.panel",
            "completed",
            [stage as f64, 1.0, 0.0, 0.0],
        );
        if stage == 3 {
            self.selection_pending = true;
            return;
        }
        driver.phase = match stage {
            26 => Phase::StatusExercise(37),
            31 => Phase::StatusCopy,
            36 => Phase::StatusExercise(50),
            49 => Phase::StatusExercise(27),
            58 => {
                self.healthy_completed = true;
                Phase::StatusFixtureEnd
            }
            _ => Phase::StatusExercise(stage + 1),
        };
    }
}
