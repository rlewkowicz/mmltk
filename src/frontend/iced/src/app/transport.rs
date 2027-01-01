use super::*;
use crate::transport_connection::{OutboundSendError, SendDisposition};

/// Reason a registered or proposed request failed to enter the transport queue.
enum RequestRefusal {
    /// Admission failed before the request reached the outbound queue.
    Local(
        /// User-facing error describing the local failure.
        UiError,
    ),
    /// The peer could not enqueue the outgoing request.
    Outbound(
        /// Send failure distinguishing capacity pressure from an unusable connection.
        OutboundSendError,
    ),
}

impl App {
    /// Check for a disconnected application already waiting for a replacement peer.
    fn awaiting_reconnect(&self) -> bool {
        self.connection.is_none()
            && self.model.connection == crate::view_model::ConnectionState::Reconnecting
    }

    /// Clear peer-scoped imports, pending phone starts and component transport state.
    fn reset_peer_components(&mut self) {
        self.live_annotation = None;
        self.phone_start_pending = false;
        self.settings.reset_transport();
        self.workspace.reset_transport(&self.model);
    }

    /// Retire closed or allocation-failed peers while keeping a capacity-limited peer usable.
    pub(super) fn retire_if_unusable(
        &mut self,
        error: OutboundSendError,
        allocation_detail: Option<&'static str>,
    ) -> bool {
        let detail = match error {
            OutboundSendError::Closed => error.to_string(),
            OutboundSendError::Allocation => {
                allocation_detail.map_or_else(|| error.to_string(), String::from)
            }
            OutboundSendError::Capacity => return false,
        };
        self.retire_peer(UiError::transport(detail));
        true
    }

    /// Suspend the viewer, preserve deferred edits and disconnect once before resetting peer state.
    pub(super) fn retire_peer(&mut self, error: UiError) {
        if self.awaiting_reconnect() {
            return;
        }
        self.presentation
            .suspend_viewer(&self.model, self.workspace.active());
        if let Some(connection) = self.connection.take() {
            connection.close();
        }
        self.workspace.set_workspace_connection(None);
        // Preserve authored edits that were waiting for a held click. The
        // disconnect below discards admissions before any queue can dispatch.
        self.workspace.live_editor().finish_deferred(&self.model);
        self.model.peer_disconnected(error);
        self.reset_peer_components();
    }

    /// Reduce transport events and propagate the resulting application and presentation tasks.
    pub(super) fn on_transport(&mut self, event: TransportEvent) -> Task<Message> {
        #[cfg(target_arch = "wasm32")]
        if crate::presentation_surface::surface_trace_enabled() {
            crate::presentation_surface::emit_surface_trace(
                "{\"event\":\"iced.transport.delivered\",\"count\":1}",
            );
        }
        if self.awaiting_reconnect()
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
                self.reset_peer_components();
                self.workspace
                    .set_workspace_connection(Some(connection.clone()));
                self.connection = Some(connection);
            }
            TransportEvent::Bootstrap(bootstrap) => self.install_bootstrap(bootstrap),
            TransportEvent::IntentReply(reply) => self.reduce_reply(reply),
            TransportEvent::SystemEvent(event) => self.reduce_event(*event),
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
            && let Some(dialog) = self.model.file_dialog.as_ref()
            && !dialog.active
            && Some(dialog.generation) > completed_dialog_before
        {
            self.consume_model_selection(dialog.generation)
        } else {
            Task::none()
        };
        self.advance_start();
        Task::batch([
            selection,
            self.dispatch_explore_viewport(),
            self.advance_live_annotation(),
        ])
    }

    /// Install the peer's initial model and synchronize retained components with its state.
    pub(super) fn install_bootstrap(&mut self, bootstrap: Bootstrap) {
        if let Err(error) = self
            .model
            .install_bootstrap(bootstrap.schema_fingerprint, bootstrap.snapshots)
        {
            self.retire_peer(error);
            return;
        }
        #[cfg(target_arch = "wasm32")]
        crate::gui_inspector::parity::install(&mut self.model);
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

    /// Match a reply to registered work and settle the affected editor or workflow.
    pub(super) fn reduce_reply(&mut self, reply: IntentReply) {
        let Some(accepted) = self.model.accept_reply(&reply) else {
            return;
        };
        let endpoint = accepted.endpoint;
        let correlation = accepted.correlation;
        if let Some(integration) = self.integration.as_ref() {
            integration.observe_reporting(|reporting| {
                reporting.observe_intent("reply", endpoint, correlation);
            });
        }
        let settings_revision_before = self.settings_revision();
        let endpoint_id = crate::generated::application_intent_endpoint_stable_id(endpoint);
        let decoded = reply.result.and_then(|value| {
            crate::generated::decode_application_reply(endpoint_id, value).map_err(|detail| {
                crate::protocol::ApplicationError {
                    category: crate::generated::ApplicationErrorCategory::Failed,
                    detail: format!("Invalid IntentReply: {detail}"),
                }
            })
        });
        #[cfg(target_arch = "wasm32")]
        crate::gui_inspector::parity::observe(|| {
            let outcome = if decoded.is_ok() { "ok" } else { "error" };
            format!("reply {endpoint:?} {correlation} {outcome}")
        });
        let succeeded = decoded.is_ok();
        if !succeeded
            && (endpoint.is_settings_mutation()
                || endpoint == ApplicationIntentEndpoint::ModelSelect)
        {
            self.model.workflow.cancel_start();
        }
        let filter_reply = Self::classify_explore_reply(endpoint, &decoded);
        if endpoint == ApplicationIntentEndpoint::ExploreUpdateDetail {
            self.workspace
                .explore_editor()
                .state_mut()
                .settle_detail(succeeded);
            if !succeeded {
                self.model.explore.desired_detail = None;
            }
        }
        if endpoint == ApplicationIntentEndpoint::PresentationSelect {
            self.settle_presentation_select(correlation, succeeded);
        }
        if endpoint == ApplicationIntentEndpoint::AnnotationAssist {
            let admission = match &decoded {
                Ok(crate::generated::ApplicationReply::AnnotationAssist(s)) => Some(s.uirevision),
                _ => None,
            };
            self.workspace
                .review_editor()
                .assist_reply(correlation, admission);
        }
        if endpoint == ApplicationIntentEndpoint::LiveEditPolicy {
            self.workspace
                .live_editor()
                .policy_reply(correlation, succeeded);
        }
        if endpoint == ApplicationIntentEndpoint::LivePreviewAssist {
            self.workspace.live_editor().preview_reply(succeeded);
        }
        if endpoint == ApplicationIntentEndpoint::LiveAssistClick {
            let admission = match &decoded {
                Ok(crate::generated::ApplicationReply::LiveAssistClick(s)) => Some(s.revision),
                _ => None,
            };
            self.workspace
                .live_editor()
                .click_reply(correlation, admission);
        }
        self.settle_annotation_hold(correlation, succeeded);
        let _ = self.model.settle_reply(accepted, decoded);
        if endpoint == ApplicationIntentEndpoint::SettingsSetup {
            return;
        }
        if endpoint == ApplicationIntentEndpoint::SettingsLiveProfile {
            self.workspace.live_editor().profile_reply(succeeded);
        }
        self.sync_live_edits();
        self.read_live_catalog();
        self.workspace.sync_workflows(&mut self.model);
        let installed_settings = self.settings_revision() > settings_revision_before;
        if let Some(terminal) = filter_reply {
            self.workspace
                .explore_editor()
                .state_mut()
                .settle_filter(terminal);
        }
        if endpoint == ApplicationIntentEndpoint::ExploreUpdateFilter {
            self.report_filter_settlement("intent-reply");
        }
        if matches!(
            crate::generated::application_intent_system(endpoint),
            crate::generated::ApplicationSystem::Explore
                | crate::generated::ApplicationSystem::Annotation
        ) {
            self.workspace.install_authoritative_components(&self.model);
        }
        if endpoint == ApplicationIntentEndpoint::AnnotationAssist {
            self.drain_review_preview();
        }
        self.settle_settings_reply(endpoint, succeeded, installed_settings);
        self.reconcile_presentation(false);
    }

    /// Apply an unsolicited native event and reconcile dependent UI state.
    pub(super) fn reduce_event(&mut self, event: SystemEvent) {
        #[cfg(target_arch = "wasm32")]
        crate::gui_inspector::parity::observe(|| {
            let owner = crate::generated::application_event_system(&event.event);
            format!("event {owner:?} {}", event.state_revision)
        });
        if matches!(
            &event.event,
            crate::generated::ApplicationEvent::SettingsSetupChanged(_)
        ) {
            let _ = self.model.reduce_event(event.event);
            return;
        }
        let system = crate::generated::application_event_system(&event.event);
        let settings_revision_before = self.settings_revision();
        let install_component_snapshots = matches!(
            system,
            crate::generated::ApplicationSystem::Explore
                | crate::generated::ApplicationSystem::Annotation
        );
        let reconcile_explore = system == crate::generated::ApplicationSystem::Explore;
        let explore_failed = matches!(
            &event.event,
            crate::generated::ApplicationEvent::ExploreExploreFailed(_)
        );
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
            self.sync_live_edits();
        }
        self.workspace.sync_workflows(&mut self.model);
        if system == crate::generated::ApplicationSystem::Annotation {
            self.drain_review_preview();
        }
        if install_component_snapshots {
            self.workspace.install_authoritative_components(&self.model);
        }
        let settings_installed = system == crate::generated::ApplicationSystem::Settings
            && self.settings_revision() > settings_revision_before;
        if settings_installed {
            self.apply_settings_snapshot(false, "settings.event");
        }
        if reconcile_explore {
            self.settle_explore_event(explore_failed);
            self.report_filter_settlement("system-event");
        }
        self.reconcile_presentation(false);
    }

    /// Return the revision of the installed settings snapshot when available.
    fn settings_revision(&self) -> Option<u64> {
        self.model
            .settings_snapshot
            .as_ref()
            .map(|state| state.revision)
    }

    /// Synchronize Live editing policy and submit any ready policy and preview work.
    fn sync_live_edits(&mut self) {
        self.workspace.live_editor().sync_policy(&self.model);
        self.drain_live_policy();
        self.drain_live_preview();
    }

    /// Notify integration observers of filter settlement and current Explore mutation availability.
    fn report_filter_settlement(&mut self, source: &'static str) {
        if let Some(integration) = self.integration.as_mut() {
            integration.observe_reporting(|reporting| {
                reporting.observe_explore_filter_settlement(
                    source,
                    self.model.explore.snapshot.as_ref(),
                    self.model.explore_mutation_available(),
                );
            });
        }
    }

    /// Request the next Live catalog page only when no page is outstanding.
    fn read_live_catalog(&mut self) {
        if !self
            .model
            .has_pending(ApplicationIntentEndpoint::LiveReadCatalog)
            && let Some(page) = self.model.next_live_catalog_page()
            && self
                .submit_intent(request::LiveReadCatalog(page.clone()))
                .is_some()
        {
            self.model.live_catalog_page_submitted(page);
        }
    }

    /// Register and enqueue a typed request, returning its correlation only on success.
    pub(super) fn submit_intent(&mut self, request: impl request::Intent) -> Option<u64> {
        let registered = self.model.register_intent(request);
        self.submit_registered_intent(registered, |_, _| {})
    }

    /// Undo request bookkeeping and report an admission error or retire a failed transport.
    fn refuse_intent(
        &mut self,
        endpoint: ApplicationIntentEndpoint,
        correlation: Option<u64>,
        failure: RequestRefusal,
    ) -> Option<u64> {
        if let Some(correlation) = correlation {
            self.model.abandon_intent(correlation);
        } else if endpoint == ApplicationIntentEndpoint::FileDialogOpen {
            self.model.clear_dialog_context();
        }
        self.abandon_explore_edit(endpoint);
        let error = match failure {
            RequestRefusal::Local(error) => error,
            RequestRefusal::Outbound(error) => {
                if self.retire_if_unusable(error, None) {
                    return None;
                }
                UiError::busy(error.to_string())
            }
        };
        self.model.report_admission_error(endpoint, error);
        None
    }

    /// Reserve the correlation before sending and unwind the registration if queuing fails.
    pub(super) fn submit_registered_intent(
        &mut self,
        registered: crate::view_model::IntentRegistration,
        reserved: impl FnOnce(&mut crate::view_model::WorkflowModel, u64),
    ) -> Option<u64> {
        let encoded = match registered {
            Ok(encoded) => encoded,
            Err((endpoint, error)) => {
                return self.refuse_intent(endpoint, None, RequestRefusal::Local(error));
            }
        };
        let context = encoded.endpoint;
        let correlation = encoded.record.correlation;
        reserved(&mut self.model.workflow, correlation);
        let result = match self.connection.as_mut() {
            None => Err(RequestRefusal::Local(UiError::transport(
                "browser connection is not ready",
            ))),
            Some(connection) => match connection.send_intent(encoded.record) {
                Ok(SendDisposition::Queued) => Ok(()),
                Ok(SendDisposition::Dropped) => {
                    Err(RequestRefusal::Outbound(OutboundSendError::Capacity))
                }
                Err(error) => Err(RequestRefusal::Outbound(error)),
            },
        };
        if let Err(failure) = result {
            return self.refuse_intent(context, Some(correlation), failure);
        }
        #[cfg(target_arch = "wasm32")]
        crate::gui_inspector::parity::observe(|| format!("queued {context:?} {correlation}"));
        if let Some(integration) = self.integration.as_ref() {
            integration.observe_reporting(|reporting| {
                reporting.observe_intent("queued", context, correlation);
            });
        }
        Some(correlation)
    }
}
