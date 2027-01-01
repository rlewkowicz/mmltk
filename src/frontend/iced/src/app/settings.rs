use super::*;

impl App {
    /// Restore authoritative settings and route after a failed update and rebase the Explore
    /// viewport.
    fn restore_failed_update(&mut self) {
        let authoritative = self.model.settings_snapshot.as_ref();
        self.settings.settle_failure(authoritative);
        if let Some(route) = authoritative.map(|snapshot| snapshot.settingsstate.currentview) {
            self.rebase_page(route);
        }
        self.reconcile_explore_viewport();
    }

    /// Settle update or reset replies, flushing remaining edits and resuming eligible phone starts.
    pub(super) fn settle_settings_reply(
        &mut self,
        endpoint: ApplicationIntentEndpoint,
        decoded: bool,
        installed_settings: bool,
    ) {
        let succeeded = decoded && endpoint.is_settings_mutation();
        if endpoint == ApplicationIntentEndpoint::SettingsUpdate {
            if succeeded {
                if let Some(authoritative) = self.model.settings_snapshot.as_ref() {
                    self.settings.settle_success(authoritative);
                    if let Some(pending) = self.model.workflow.settling_start()
                        && let Some(draft) = self.settings.draft()
                    {
                        pending.inputs.refresh(draft);
                    }
                    self.flush_settings_edits();
                } else {
                    self.settings.settle_failure(None);
                    self.model.report_error(
                        crate::view_model::notices::Origin::Protocol,
                        UiError::protocol(
                            "settings reply did not install an authoritative snapshot",
                        ),
                    );
                }
                self.reconcile_explore_viewport();
            } else {
                self.restore_failed_update();
            }
        }
        if endpoint == ApplicationIntentEndpoint::SettingsReset && !succeeded {
            self.settings.settle_reset(None);
        }
        let successful_reset = endpoint == ApplicationIntentEndpoint::SettingsReset && succeeded;
        if successful_reset || installed_settings {
            self.apply_settings_snapshot(successful_reset, "settings.reply");
        }
        if successful_reset {
            self.phone_start_pending = false;
            self.reconcile_explore_viewport();
        } else if endpoint == ApplicationIntentEndpoint::SettingsUpdate {
            if succeeded && self.model.settings_snapshot.is_some() {
                self.start_phone_if_ready();
            } else {
                self.phone_start_pending = false;
            }
        }
    }

    /// Install the authoritative snapshot and rebase navigation while respecting pending edits
    /// outside a reset.
    pub(super) fn apply_settings_snapshot(&mut self, reset: bool, source: &'static str) {
        let Some(snapshot) = self.model.settings_snapshot.as_ref() else {
            if reset {
                self.settings.settle_failure(None);
                self.model.report_error(
                    crate::view_model::notices::Origin::Protocol,
                    UiError::protocol(
                        "settings reset reply did not install an authoritative snapshot",
                    ),
                );
            }
            return;
        };
        let authoritative = snapshot.settingsstate.currentview;
        let route = if reset {
            self.settings.settle_reset(Some(snapshot));
            authoritative
        } else {
            self.settings.install(snapshot);
            self.settings.state().effective_route(authoritative)
        };
        self.rebase_page(route);
        if let Some(integration) = self.integration.as_mut() {
            integration.observe_reporting(|reporting| {
                reporting.observe_authoritative_route(
                    source,
                    authoritative,
                    self.workspace.active(),
                );
            });
        }
    }

    /// Submit a setup action against observed system information unless one is already pending.
    pub(super) fn request_setup(&mut self, action: crate::generated::SetupAction) {
        let endpoint = ApplicationIntentEndpoint::SettingsSetup;
        if self.model.has_pending(endpoint) {
            return;
        }
        let request = crate::generated::SetupRequest {
            action,
            revision: self
                .model
                .system_info
                .as_ref()
                .map_or(0, |info| info.revision),
            operation: self
                .model
                .system_info
                .as_ref()
                .map_or(0, |info| info.operation),
        };
        let _ = self.submit_intent(request::SettingsSetup(request));
    }

    /// Handle controls for inspecting or changing host setup from the system information panel.
    pub(super) fn on_system_info(
        &mut self,
        message: crate::view::system_info::Message,
    ) -> Task<Message> {
        use crate::view::system_info as info;
        if !self.settings.info_open() || self.status.open {
            return Task::none();
        }
        match message {
            info::Message::Close => {
                self.settings.open_info(false);
                return iced::widget::operation::focus(crate::view::status::INFO_ID);
            }
            info::Message::Setup(action) => self.request_setup(action),
            info::Message::Edit(edit) => match info::apply(self.settings.state_mut(), edit) {
                Ok(schedule) => return self.handle_settings_schedule(schedule),
                Err(detail) => self.model.report_error(
                    crate::view_model::notices::Origin::Protocol,
                    UiError::protocol(detail),
                ),
            },
        }
        Task::none()
    }

    /// Report whether local edits or unsettled native settings preclude dependent actions.
    pub(super) fn settings_unsettled(&self) -> bool {
        self.settings.has_local_edits() || self.model.native_settings_unsettled()
    }
    /// Handle browsing, focus and cancellation only while the file dialog owns the foreground.
    pub(super) fn on_file_dialog(
        &mut self,
        message: crate::view::file_dialog::Message,
    ) -> Task<Message> {
        use crate::view::{file_dialog, modal::Surface};
        if self.status.foreground(&self.model, &self.settings) != Surface::FileDialog {
            return Task::none();
        }
        match self.picker.update(message, &self.model) {
            Some(file_dialog::Outcome::Stop(request)) => {
                let _ = self.submit_intent(request::FileDialogStop(request));
            }
            Some(file_dialog::Outcome::Focus(row)) => return row.apply(),
            Some(file_dialog::Outcome::Browse { request, back }) => {
                if self
                    .submit_intent(request::FileDialogBrowse(request))
                    .is_some()
                {
                    self.picker.submitted(back);
                }
            }
            None => {}
        }
        Task::none()
    }

    /// Apply a settings editor message and schedule any resulting application work.
    pub(super) fn on_settings(&mut self, message: crate::view::settings::Message) -> Task<Message> {
        match self.settings.update(message) {
            Ok(Some(crate::view::settings::Outcome::SettingsEdited(schedule))) => {
                return self.handle_settings_schedule(schedule);
            }
            Ok(Some(crate::view::settings::Outcome::DebounceElapsed)) => {
                self.flush_settings_edits();
            }
            Ok(Some(crate::view::settings::Outcome::ResetRequested)) => {
                let endpoint = ApplicationIntentEndpoint::SettingsReset;
                self.model.begin_admission(endpoint);
                let submitted =
                    if self.settings.has_local_edits() || !self.model.settings_reset_available() {
                        self.model.report_admission_error(
                            endpoint,
                            UiError::busy("Wait for the current settings mutation to finish."),
                        );
                        false
                    } else {
                        self.submit_intent(request::SettingsReset(SettingsResetRequest {}))
                            .is_some()
                    };
                if !submitted {
                    self.settings.settle_reset(None);
                }
            }
            Ok(Some(crate::view::settings::Outcome::Closed)) | Ok(None) => {}
            Err(detail) => self.model.report_error(
                crate::view_model::notices::Origin::Protocol,
                UiError::protocol(detail),
            ),
        }
        Task::none()
    }

    /// Open a picker for the active feature's settings field using its stable ID.
    pub(super) fn open_dialog(&mut self, stable_field_id: u64) {
        let feature = self.workspace.active();
        self.open_picker(|model, local_edits| {
            model.open_settings_field(stable_field_id, feature, local_edits)
        });
    }

    /// Register a model artifact picker only when local settings edits have settled.
    pub(super) fn open_model_dialog(&mut self, target: crate::generated::FileDialogTarget) {
        self.open_picker(|model, local_edits| {
            if local_edits {
                return Err(UiError::busy(
                    "Wait for current settings edits before selecting a model.",
                ));
            }
            model.register_model_dialog(&target)
        });
    }

    /// Run target-specific admission and submit a picker open or report the refusal.
    fn open_picker(
        &mut self,
        admit: impl FnOnce(&mut ApplicationModel, bool) -> Result<FileDialogOpen, UiError>,
    ) {
        let endpoint = ApplicationIntentEndpoint::FileDialogOpen;
        self.model.begin_admission(endpoint);
        match admit(&mut self.model, self.settings.has_local_edits()) {
            Ok(open) => {
                let _ = self.submit_intent(request::FileDialogOpen(open));
            }
            Err(error) => self.model.report_admission_error(endpoint, error),
        }
    }

    /// Cancel starts with stale inputs and process immediate or deferred settings writes.
    pub(super) fn handle_settings_schedule(&mut self, schedule: EditSchedule) -> Task<Message> {
        if self
            .model
            .workflow
            .pending_start
            .as_ref()
            .is_some_and(|pending| {
                self.settings
                    .draft()
                    .is_none_or(|draft| !pending.inputs.matches(draft))
            })
        {
            self.model.workflow.cancel_start();
        }
        if let Some(train) = self.settings.draft().map(|draft| &draft.workflows.train)
            && !self
                .model
                .workflow
                .train_continuation
                .selection_matches(train)
        {
            self.model.workflow.train_continuation.select(train);
        }
        if schedule == EditSchedule::FlushNow {
            self.settings.state_mut().debounce.disarm();
            self.flush_settings_edits();
        }
        Task::none()
    }

    /// Submit the next eligible settings update and restore authoritative state on refusal.
    pub(super) fn flush_settings_edits(&mut self) {
        if self.settings.state().debounce.pending().is_some() {
            return;
        }
        let request = if self
            .model
            .has_pending(ApplicationIntentEndpoint::SettingsUpdate)
        {
            None
        } else {
            let available = self.model.execution_edit_submission_availability();
            self.settings.state_mut().take_request(available)
        };
        if let Some(integration) = self.integration.as_ref() {
            integration.observe_reporting(|reporting| {
                reporting.observe_settings_flush(
                    &self.model,
                    self.settings.state(),
                    request.as_ref(),
                );
            });
        }
        let Some(request) = request else {
            return;
        };
        if self
            .submit_intent(request::SettingsUpdate(request))
            .is_none()
        {
            self.restore_failed_update();
        }
    }
}
