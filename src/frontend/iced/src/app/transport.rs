use super::*;

impl App {
    pub(super) fn retire_peer(&mut self, error: UiError) {
        if self.connection.is_none()
            && self.model.connection == crate::view_model::ConnectionState::Reconnecting
        {
            return;
        }
        self.presentation
            .suspend_viewer(&self.model, self.workspace.active());
        if let Some(connection) = &self.connection {
            connection.close();
        }
        self.workspace.set_workspace_connection(None);
        self.connection = None;
        // Preserve authored edits that were waiting for a held click. The
        // disconnect below discards admissions before any queue can dispatch.
        self.workspace.live_editor().finish_deferred(&self.model);
        self.model.peer_disconnected(error);
        self.settings.reset_transport();
        self.workspace.reset_transport(&self.model);
    }

    pub(super) fn on_transport(&mut self, event: TransportEvent) -> Task<Message> {
        #[cfg(target_arch = "wasm32")]
        if crate::presentation_surface::surface_trace_enabled() {
            crate::presentation_surface::emit_surface_trace(
                "{\"event\":\"iced.transport.delivered\",\"count\":1}",
            );
        }
        if self.connection.is_none()
            && self.model.connection == crate::view_model::ConnectionState::Reconnecting
            && matches!(
                &event,
                TransportEvent::Bootstrap(_)
                    | TransportEvent::IntentReply(_)
                    | TransportEvent::SystemEvent(_)
                    | TransportEvent::IntegrationControl(_)
                    | TransportEvent::IntegrationInputSettled
                    | TransportEvent::Rejected(_)
            )
        {
            return Task::none();
        }
        let receives_dialog_result = matches!(
            &event,
            TransportEvent::IntentReply(_) | TransportEvent::SystemEvent(_)
        );
        let completed_dialog_before = self
            .model
            .file_dialog
            .as_ref()
            .filter(|dialog| !dialog.active)
            .map(|dialog| dialog.generation);
        let deferred_availability = self
            .settings
            .state()
            .has_deferred_flush()
            .then(|| self.model.execution_edit_submission_availability());
        match event {
            TransportEvent::Connected(connection) => {
                if self.config.integration && self.config.integration_viewer_scenario == "quiet" {
                    connection.observe_integration_pressure(1);
                }
                if self.model.connection == crate::view_model::ConnectionState::Connected {
                    self.presentation
                        .suspend_viewer(&self.model, self.workspace.active());
                }
                self.peer_generation = self.peer_generation.wrapping_add(1).max(1);
                self.model.peer_connected();
                self.settings.reset_transport();
                self.workspace.reset_transport(&self.model);
                self.workspace
                    .set_workspace_connection(Some(connection.clone()));
                self.connection = Some(connection);
            }
            TransportEvent::Bootstrap(bootstrap) => self.install_bootstrap(bootstrap),
            TransportEvent::IntentReply(reply) => self.reduce_reply(reply),
            TransportEvent::SystemEvent(event) => self.reduce_event(event),
            TransportEvent::IntegrationControl(receipt) => {
                if let Some(integration) = self.integration.as_mut() {
                    let result = if receipt.kind
                        == crate::generated::IntegrationControlKind::FailureContextRequested
                    {
                        integration.report_failure_context(
                            &receipt,
                            &self.model,
                            self.connection.as_ref(),
                            self.presentation.surface(),
                            self.settings.has_local_edits(),
                            &self.workspace,
                        )
                    } else {
                        integration.receive_control(receipt)
                    };
                    if let Err(detail) = result {
                        self.model.report_error(
                            crate::view_model::notices::Origin::Protocol,
                            UiError::protocol(detail),
                        );
                    }
                } else {
                    self.retire_peer(UiError::protocol(
                        "integration control without an integration driver",
                    ));
                }
            }
            TransportEvent::IntegrationInputSettled => {
                if self.integration.is_none() {
                    self.retire_peer(UiError::protocol(
                        "integration input settlement without a driver",
                    ));
                }
            }
            TransportEvent::Disconnected(reason) => {
                self.retire_peer(UiError::transport(reason));
            }
            TransportEvent::Rejected(record) => {
                if crate::generated::application_interaction_system(record.endpointid).is_none() {
                    self.model.report_error(
                        crate::view_model::notices::Origin::Protocol,
                        UiError::protocol(
                            "InteractionRejected named an unknown interaction endpoint",
                        ),
                    );
                    return Task::none();
                }
                let origin = crate::view_model::notices::Origin::Interaction(record.endpointid);
                if self.connection.as_ref().is_some_and(|connection| {
                    connection.take_interaction_submission(record.endpointid)
                }) {
                    self.model.notices.clear_condition(origin);
                }
                self.model
                    .notices
                    .condition(origin, true, || record.error.into());
            }
            TransportEvent::ProtocolError(error) => {
                self.retire_peer(UiError::protocol(error));
            }
        }
        if self.settings.state().has_deferred_flush()
            && deferred_availability.is_some_and(|before| {
                before
                    .into_iter()
                    .zip(self.model.execution_edit_submission_availability())
                    .any(|(was_available, available)| !was_available && available)
            })
        {
            self.flush_settings_edits();
        }
        let selection = if receives_dialog_result
            && self.model.file_dialog.as_ref().is_some_and(|dialog| {
                !dialog.active && Some(dialog.generation) > completed_dialog_before
            }) {
            self.select_model_artifact()
        } else {
            Task::none()
        };
        self.advance_start();
        Task::batch([selection, self.dispatch_explore_viewport()])
    }

    pub(super) fn install_bootstrap(&mut self, bootstrap: Bootstrap) {
        #[cfg(test)]
        if let Some(connection) = &self.connection {
            connection
                .observe(&crate::protocol::ServerRecord::Bootstrap(bootstrap.clone()))
                .expect("test transport observation");
        }
        if let Err(error) = self
            .model
            .install_bootstrap(bootstrap.schema_fingerprint, bootstrap.snapshots)
        {
            self.retire_peer(error);
            return;
        }
        if let Some(authoritative) = self.model.settings_snapshot.as_ref() {
            let route = authoritative.settingsstate.currentview;
            self.settings.install(authoritative);
            self.rebase_page(route);
        }
        if self.settings.info_open() {
            self.request_setup(crate::generated::SetupAction::Inspect);
        }
        self.workspace.bootstrap_components(&self.model);
        self.refresh_live_devices();
        self.read_live_catalog();
        self.reconcile_explore_viewport();
        self.reconcile_presentation(true);
    }

    pub(super) fn reduce_reply(&mut self, reply: IntentReply) {
        #[cfg(test)]
        if let Some(connection) = &self.connection {
            connection
                .observe(&crate::protocol::ServerRecord::IntentReply(reply.clone()))
                .expect("test transport observation");
        }
        if !self.model.accept_reply(&reply) {
            return;
        }
        let endpoint_id = self
            .model
            .pending_endpoint(reply.correlation)
            .expect("accepted pending reply");
        let context = self.model.pending_intent(reply.correlation);
        if let Some(integration) = self.integration.as_ref()
            && let Some(endpoint) = context
        {
            integration.observe_reporting(|reporting| {
                reporting.observe_intent("reply", endpoint, reply.correlation);
            });
        }
        let settings_revision_before = self
            .model
            .settings_snapshot
            .as_ref()
            .map(|snapshot| snapshot.revision);
        let decoded = reply.result.and_then(|value| {
            crate::generated::decode_application_reply(endpoint_id, value).map_err(|detail| {
                crate::protocol::ApplicationError {
                    category: crate::generated::ApplicationErrorCategory::Failed,
                    detail: format!("Invalid IntentReply: {detail}"),
                }
            })
        });
        if decoded.is_err()
            && matches!(
                context,
                Some(
                    ApplicationIntentEndpoint::SettingsUpdate
                        | ApplicationIntentEndpoint::SettingsReset
                        | ApplicationIntentEndpoint::SettingsLiveProfile
                        | ApplicationIntentEndpoint::ModelSelect
                )
            )
        {
            self.model.workflow.cancel_start();
        }
        let settings_mutation_succeeded = context.is_some_and(|endpoint| {
            matches!(
                endpoint,
                ApplicationIntentEndpoint::SettingsUpdate
                    | ApplicationIntentEndpoint::SettingsReset
                    | ApplicationIntentEndpoint::SettingsLiveProfile
            )
        }) && decoded.is_ok();
        let (filter_admission_revision, filter_failed) =
            Self::classify_explore_reply(context, &decoded);
        if context == Some(ApplicationIntentEndpoint::ExploreUpdateDetail) {
            self.workspace.explore_settle_detail(decoded.is_ok());
            if decoded.is_err() {
                self.model.explore.desired_detail = None;
            }
        }
        if context == Some(ApplicationIntentEndpoint::PresentationSelect) {
            self.settle_presentation_select(reply.correlation, decoded.is_ok());
        }
        if context == Some(ApplicationIntentEndpoint::AnnotationAssist) {
            let admission = match &decoded {
                Ok(crate::generated::ApplicationReply::AnnotationAssist(s)) => Some(s.uirevision),
                _ => None,
            };
            self.workspace
                .review_editor()
                .assist_reply(reply.correlation, admission);
        }
        if context == Some(ApplicationIntentEndpoint::LiveEditPolicy) {
            self.workspace
                .live_editor()
                .policy_reply(reply.correlation, decoded.is_ok());
        }
        if context == Some(ApplicationIntentEndpoint::LivePreviewAssist) {
            self.workspace.live_editor().preview_reply(decoded.is_ok());
        }
        if context == Some(ApplicationIntentEndpoint::LiveAssistClick) {
            let admission = match &decoded {
                Ok(crate::generated::ApplicationReply::LiveAssistClick(s)) => Some(s.revision),
                _ => None,
            };
            self.workspace
                .live_editor()
                .click_reply(reply.correlation, admission);
        }
        let _ = self.model.reduce_reply(reply.correlation, decoded);
        if context == Some(ApplicationIntentEndpoint::SettingsSetup) {
            return;
        }
        if context == Some(ApplicationIntentEndpoint::SettingsLiveProfile) {
            self.workspace
                .live_editor()
                .profile_reply(settings_mutation_succeeded);
        }
        self.workspace.live_editor().sync_policy(&self.model);
        self.drain_live_policy();
        self.drain_live_preview();
        self.read_live_catalog();
        self.workspace.sync_workflows(&mut self.model);
        let installed_settings = self
            .model
            .settings_snapshot
            .as_ref()
            .is_some_and(|snapshot| Some(snapshot.revision) > settings_revision_before);
        self.settle_explore_reply(filter_admission_revision, filter_failed);
        if context == Some(ApplicationIntentEndpoint::ExploreUpdateFilter) {
            if let Some(integration) = self.integration.as_mut() {
                integration.observe_reporting(|reporting| {
                    reporting.observe_explore_filter_settlement(
                        "intent-reply",
                        self.model.explore.snapshot.as_ref(),
                        self.model.explore_mutation_available(),
                    );
                });
            }
        }
        if context.is_some_and(|endpoint| {
            matches!(
                crate::generated::application_intent_system(endpoint),
                crate::generated::ApplicationSystem::Explore
                    | crate::generated::ApplicationSystem::Annotation
            )
        }) {
            self.workspace.install_authoritative_components(&self.model);
        }
        if context == Some(ApplicationIntentEndpoint::AnnotationAssist) {
            self.drain_review_preview();
        }
        self.settle_settings_reply(context, settings_mutation_succeeded, installed_settings);
        self.reconcile_presentation(false);
    }

    pub(super) fn reduce_event(&mut self, event: SystemEvent) {
        #[cfg(test)]
        if let Some(connection) = &self.connection {
            connection
                .observe(&crate::protocol::ServerRecord::SystemEvent(event.clone()))
                .expect("test transport observation");
        }
        if matches!(
            &event.event,
            crate::generated::ApplicationEvent::SettingsSetupChanged(_)
        ) {
            let _ = self.model.reduce_event(event.event);
            return;
        }
        let system = crate::generated::application_event_system(&event.event);
        let settings_revision_before = self
            .model
            .settings_snapshot
            .as_ref()
            .map(|snapshot| snapshot.revision);
        let install_component_snapshots = matches!(
            system,
            crate::generated::ApplicationSystem::Explore
                | crate::generated::ApplicationSystem::Annotation
        );
        let reconcile_explore = system == crate::generated::ApplicationSystem::Explore;
        let explore_failed = Self::explore_event_failed(&event.event);
        let live_lifecycle = matches!(
            &event.event,
            crate::generated::ApplicationEvent::LiveLiveChanged(_)
                | crate::generated::ApplicationEvent::LiveLiveFailed(_)
        );
        let _ = self.model.reduce_event(event.event);
        if live_lifecycle {
            self.read_live_catalog();
        }
        if live_lifecycle || system == crate::generated::ApplicationSystem::Settings {
            self.workspace.live_editor().sync_policy(&self.model);
            self.drain_live_policy();
            self.drain_live_preview();
        }
        self.workspace.sync_workflows(&mut self.model);
        if install_component_snapshots && system == crate::generated::ApplicationSystem::Annotation
        {
            self.drain_review_preview();
        }
        if install_component_snapshots {
            self.workspace.install_authoritative_components(&self.model);
        }
        let settings_installed = system == crate::generated::ApplicationSystem::Settings
            && self
                .model
                .settings_snapshot
                .as_ref()
                .is_some_and(|snapshot| Some(snapshot.revision) > settings_revision_before);
        if settings_installed && let Some(authoritative) = self.model.settings_snapshot.as_ref() {
            let authoritative_route = authoritative.settingsstate.currentview;
            self.settings.install(authoritative);
            self.rebase_page(authoritative_route);
            if let Some(integration) = self.integration.as_mut() {
                integration.observe_reporting(|reporting| {
                    reporting.observe_authoritative_route(
                        "settings.event",
                        authoritative_route,
                        self.workspace.active(),
                    );
                });
            }
        }
        if reconcile_explore {
            self.settle_explore_event(explore_failed);
            if let Some(integration) = self.integration.as_mut() {
                integration.observe_reporting(|reporting| {
                    reporting.observe_explore_filter_settlement(
                        "system-event",
                        self.model.explore.snapshot.as_ref(),
                        self.model.explore_mutation_available(),
                    );
                });
            }
        }
        self.reconcile_presentation(false);
    }

    fn read_live_catalog(&mut self) {
        let endpoint = ApplicationIntentEndpoint::LiveReadCatalog;
        if !self.model.has_pending(endpoint)
            && let Some(page) = self.model.next_live_catalog_page()
            && self.submit_intent(endpoint, |id| {
                crate::generated::encode_live_ReadCatalog(id, page.clone())
            })
        {
            self.model.live_catalog_page_submitted(page);
        }
    }

    pub(super) fn submit_intent(
        &mut self,
        context: ApplicationIntentEndpoint,
        encode: impl FnOnce(u64) -> crate::generated::EncodedApplicationIntent,
    ) -> bool {
        let registered = self.model.register_intent(context, encode);
        self.submit_registered_intent(context, registered)
    }

    pub(super) fn submit_model_select_intent(
        &mut self,
        receipt: crate::view_model::ModelSelectionReceipt,
        encode: impl FnOnce(u64) -> crate::generated::EncodedApplicationIntent,
    ) -> bool {
        let registered = self.model.register_model_select_intent(receipt, encode);
        self.submit_registered_intent(ApplicationIntentEndpoint::ModelSelect, registered)
    }

    pub(super) fn submit_model_stop_intent(
        &mut self,
        feature: crate::generated::FeatureId,
        encode: impl FnOnce(u64) -> crate::generated::EncodedApplicationIntent,
    ) -> bool {
        let registered = self.model.register_model_stop_intent(feature, encode);
        self.submit_registered_intent(ApplicationIntentEndpoint::ModelStop, registered)
    }

    pub(super) fn submit_registered_intent(
        &mut self,
        context: ApplicationIntentEndpoint,
        registered: Result<Intent, UiError>,
    ) -> bool {
        let intent = match registered {
            Ok(intent) => intent,
            Err(error) => {
                self.abandon_explore_edit(context);
                if matches!(context, ApplicationIntentEndpoint::FileDialogOpen) {
                    self.model.clear_dialog_context();
                }
                self.model.report_admission_error(context, error);
                return false;
            }
        };
        let correlation = intent.correlation;
        let Some(connection) = self.connection.as_mut() else {
            self.model.abandon_intent(correlation);
            self.abandon_explore_edit(context);
            self.model.report_error(
                crate::view_model::notices::Origin::Transport,
                UiError::transport("browser connection is not ready"),
            );
            return false;
        };
        if let Err(error) = connection.send_intent(intent) {
            self.model.abandon_intent(correlation);
            self.abandon_explore_edit(context);
            if matches!(context, ApplicationIntentEndpoint::FileDialogOpen) {
                self.model.clear_dialog_context();
            }
            match error {
                crate::transport_connection::OutboundSendError::Closed => {
                    self.retire_peer(UiError::transport(error.to_string()));
                }
                crate::transport_connection::OutboundSendError::Allocation => {
                    self.retire_peer(UiError::transport(error.to_string()));
                }
                crate::transport_connection::OutboundSendError::Capacity => {
                    self.model
                        .report_admission_error(context, UiError::busy(error.to_string()));
                }
            }
            return false;
        }
        self.model.begin_admission(context);
        if let Some(integration) = self.integration.as_ref() {
            integration.observe_reporting(|reporting| {
                reporting.observe_intent("queued", context, correlation);
            });
        }
        true
    }
}
