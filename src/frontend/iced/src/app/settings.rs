use super::*;

impl App {
    pub(super) fn settle_settings_reply(
        &mut self,
        endpoint: Option<ApplicationIntentEndpoint>,
        succeeded: bool,
        installed_settings: bool,
    ) {
        if endpoint == Some(ApplicationIntentEndpoint::SettingsUpdate) {
            if succeeded {
                if let Some(authoritative) = self.model.settings_snapshot.clone() {
                    self.settings.settle_success(&authoritative);
                    if let Some(pending) = self.model.workflow.pending_start.as_mut()
                        && matches!(
                            pending.preparation,
                            crate::view_model::StartPreparation::Waiting
                                | crate::view_model::StartPreparation::ResumeQueued
                        )
                        && let Some(inputs) = self.settings.draft().and_then(|draft| {
                            crate::view_model::StartInputs::capture(draft, pending.feature)
                        })
                    {
                        pending.inputs = inputs;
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
            } else {
                let authoritative = self.model.settings_snapshot.clone();
                self.settings.settle_failure(authoritative.as_ref());
                if let Some(authoritative) = authoritative {
                    self.rebase_page(authoritative.settingsstate.currentview);
                }
            }
            self.reconcile_explore_viewport();
        }
        if endpoint == Some(ApplicationIntentEndpoint::SettingsReset) && !succeeded {
            self.settings.settle_reset(None);
        }
        let successful_reset =
            endpoint == Some(ApplicationIntentEndpoint::SettingsReset) && succeeded;
        if successful_reset || installed_settings {
            self.apply_settings_snapshot(successful_reset, "settings.reply");
        }
        if successful_reset {
            self.reconcile_explore_viewport();
        }
    }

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

    pub(super) fn settings_unsettled(&self) -> bool {
        self.settings.has_local_edits() || self.model.native_settings_unsettled()
    }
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

    pub(super) fn open_dialog(&mut self, stable_field_id: u64) {
        self.model
            .begin_admission(ApplicationIntentEndpoint::FileDialogOpen);
        let active_feature = self.workspace.active();
        let Some(fact) = crate::generated::FILE_DIALOGS.iter().find(|dialog| {
            dialog.stable_field_id == stable_field_id && dialog.workflows.contains(&active_feature)
        }) else {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::FileDialogOpen,
                UiError {
                    kind: crate::view_model::UiErrorKind::InvalidIntent,
                    title: "File selection unavailable",
                    detail: "The requested file field is not available on the active page."
                        .to_owned(),
                },
            );
            return;
        };
        if self.settings.has_local_edits()
            || !self.model.file_dialog_open_available(fact, active_feature)
        {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::FileDialogOpen,
                UiError::busy("A file selection request is already active or pending."),
            );
            return;
        }
        if let Err(error) = self.model.register_dialog(fact, active_feature) {
            self.model
                .report_admission_error(ApplicationIntentEndpoint::FileDialogOpen, error);
            return;
        }
        self.submit_file_dialog_open(crate::generated::FileDialogTarget::SettingsFieldTarget(
            crate::generated::SettingsFieldTarget {
                stableid: stable_field_id,
            },
        ));
    }

    pub(super) fn open_model_dialog(&mut self, target: crate::generated::FileDialogTarget) {
        self.model
            .begin_admission(ApplicationIntentEndpoint::FileDialogOpen);
        if self.settings.has_local_edits() {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::FileDialogOpen,
                UiError::busy("Wait for current settings edits before selecting a model."),
            );
            return;
        }
        if let Err(error) = self.model.register_model_dialog(&target) {
            self.model
                .report_admission_error(ApplicationIntentEndpoint::FileDialogOpen, error);
            return;
        }
        self.submit_file_dialog_open(target);
    }

    fn submit_file_dialog_open(&mut self, target: crate::generated::FileDialogTarget) {
        let _ = self.submit_intent(request::FileDialogOpen(FileDialogOpen { target }));
    }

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
            let authoritative = self.model.settings_snapshot.clone();
            self.settings.settle_failure(authoritative.as_ref());
            if let Some(authoritative) = authoritative {
                self.rebase_page(authoritative.settingsstate.currentview);
            }
            self.reconcile_explore_viewport();
        }
    }
}
