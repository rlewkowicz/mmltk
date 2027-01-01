use super::*;
use crate::generated::{
    ApplicationSystem, EncodedApplicationIntent, ModelSelectionRequest, application_intent_system,
    request,
};
#[cfg(test)]
use crate::protocol::client_records::Intent;

/// A refusal still belongs to the operation, even when no record was encoded.
pub(crate) type IntentRegistration =
    Result<EncodedApplicationIntent, (ApplicationIntentEndpoint, UiError)>;

/// Identity of an issued reply whose details still belong to the pending ledger.
#[derive(Debug, PartialEq, Eq)]
pub(crate) struct AcceptedIntent {
    /// Identifies the issued request that the reply is settling.
    pub(crate) correlation: u64,
    /// Names the endpoint expected by this correlation.
    pub(crate) endpoint: ApplicationIntentEndpoint,
}

impl ApplicationIntentEndpoint {
    /// Recognize endpoint mutations that can change the installed settings.
    pub(crate) fn is_settings_mutation(self) -> bool {
        matches!(
            self,
            Self::SettingsUpdate
                | Self::SettingsReset
                | Self::SettingsLiveProfile
                | Self::SettingsLiveSlot
        )
    }

    /// Identify commands that begin, apply, undo or cancel a Live crop edit.
    pub(super) fn is_live_crop(self) -> bool {
        matches!(
            self,
            Self::LiveBeginCropEdit
                | Self::LiveApplyCrop
                | Self::LiveUndoCrop
                | Self::LiveCancelCropEdit
        )
    }

    /// Include capture startup among requests that can initiate a crop change.
    pub(super) fn is_live_start_or_crop(self) -> bool {
        self == Self::LiveStart || self.is_live_crop()
    }

    /// Distinguish Live catalog reads and device refreshes from capture mutations.
    fn is_live_query(self) -> bool {
        matches!(self, Self::LiveRefreshVideoDevices | Self::LiveReadCatalog)
    }

    /// Evaluate conflicts in submission order because only incoming commands may supersede pending
    /// work.
    pub(super) fn conflicts_with(self, pending: Self) -> bool {
        let owner = application_intent_system(self);
        if owner != application_intent_system(pending) || owner == ApplicationSystem::Annotation {
            return false;
        }
        if self == pending {
            return true;
        }
        if self.is_live_query() || pending.is_live_query() {
            return false;
        }
        match self {
            Self::FileDialogStop | Self::LiveStop => false,
            Self::LiveCancelCropEdit => !pending.is_live_start_or_crop(),
            _ => true,
        }
    }
}

impl PendingDetail {
    /// Borrow the initiating destination only for picker requests.
    fn dialog_target(&self) -> Option<&FileDialogTarget> {
        match self {
            Self::FileDialog(target) => Some(target),
            _ => None,
        }
    }
}

impl ApplicationModel {
    /// Encode and register a typed request with ordinary pending metadata.
    pub fn register_intent(&mut self, request: impl request::Intent) -> IntentRegistration {
        self.register_intent_with_detail(request, PendingDetail::None)
    }

    /// Attach the projected selection receipt to its workflow preparation request.
    pub fn register_model_select_intent(
        &mut self,
        receipt: ModelSelectionReceipt,
    ) -> IntentRegistration {
        self.register_intent_with_detail(
            request::ModelSelect(ModelSelectionRequest {
                workflow: receipt.workflow,
            }),
            PendingDetail::ModelSelect(receipt),
        )
    }

    /// Register model cancellation with a dedicated pending marker.
    pub fn register_model_stop_intent(&mut self) -> IntentRegistration {
        self.register_intent_with_detail(request::ModelStop, PendingDetail::ModelStop)
    }

    /// Reserve an encoded intent and associate failures with its generated endpoint.
    fn register_intent_with_detail<R: request::Intent>(
        &mut self,
        request: R,
        detail: PendingDetail,
    ) -> IntentRegistration {
        self.next_registration()
            .and_then(|next| {
                let encoded = request.encode(self.next_correlation);
                self.reserve_intent(R::ENDPOINT, detail, next, encoded)
            })
            .map_err(|error| (R::ENDPOINT, error))
    }

    /// Require a connected peer and compute the checked successor to the current correlation.
    fn next_registration(&self) -> Result<u64, UiError> {
        if self.connection != ConnectionState::Connected {
            return Err(UiError::transport(
                "The application is not ready to accept requests.",
            ));
        }
        self.next_correlation
            .checked_add(1)
            .ok_or_else(|| UiError::protocol("Request correlation exhausted"))
    }

    /// Validate wire identity, pending context, capacity and conflicts before committing the
    /// registration.
    fn reserve_intent(
        &mut self,
        expected: ApplicationIntentEndpoint,
        detail: PendingDetail,
        next: u64,
        encoded: EncodedApplicationIntent,
    ) -> Result<EncodedApplicationIntent, UiError> {
        let correlation = self.next_correlation;
        if correlation == 0
            || encoded.record.correlation != correlation
            || encoded.record.endpoint_id == 0
        {
            return Err(UiError::protocol(
                "generated intent encoder returned an invalid identity",
            ));
        }
        let Some(decoded) =
            crate::generated::decode_application_intent_endpoint(encoded.record.endpoint_id)
        else {
            return Err(UiError::protocol(
                "generated intent encoder returned an unknown or interaction identity",
            ));
        };
        if encoded.endpoint != expected || decoded != expected {
            return Err(UiError::protocol(
                "generated intent wrapper and record identities do not match",
            ));
        }
        let owner = application_intent_system(expected);
        let detail = if owner == ApplicationSystem::FileDialog {
            if !matches!(detail, PendingDetail::None) {
                return Err(UiError::protocol("invalid file-dialog pending detail"));
            }
            let dialog = self
                .dialog_context
                .as_ref()
                .ok_or_else(|| UiError::invalid("No typed file-dialog target is registered."))?;
            PendingDetail::FileDialog(dialog.target.clone())
        } else {
            match (expected, &detail) {
                (ApplicationIntentEndpoint::ModelSelect, PendingDetail::ModelSelect(_))
                | (ApplicationIntentEndpoint::ModelStop, PendingDetail::ModelStop) => {}
                (
                    ApplicationIntentEndpoint::ModelSelect | ApplicationIntentEndpoint::ModelStop,
                    _,
                ) => {
                    return Err(UiError::protocol("missing model pending detail"));
                }
                (_, PendingDetail::None) => {}
                _ => {
                    return Err(UiError::protocol(
                        "pending detail does not belong to endpoint",
                    ));
                }
            }
            detail
        };
        if self.pending.len() >= MAX_PENDING_INTENTS {
            return Err(UiError {
                kind: UiErrorKind::Busy,
                title: "Too many pending operations",
                detail: "Wait for an operation to finish before starting another.".into(),
            });
        }
        if self.pending_conflict(expected) {
            let detail = match owner {
                ApplicationSystem::Explore => "An Explore request is already pending.",
                ApplicationSystem::FileDialog => "A file selection request is already pending.",
                ApplicationSystem::Model => "A model request is already pending.",
                _ => "A start or stop request for this operation is already pending.",
            };
            return Err(UiError::busy(detail));
        }
        self.next_correlation = next;
        self.pending.insert(
            correlation,
            PendingRequest {
                endpoint: expected,
                detail,
            },
        );
        self.begin_admission(expected);
        Ok(encoded)
    }

    #[cfg(test)]
    pub fn begin_intent(&mut self, context: ApplicationIntentEndpoint) -> Result<u64, UiError> {
        let next = self.next_registration()?;
        let encoded = EncodedApplicationIntent {
            endpoint: context,
            record: Intent {
                correlation: self.next_correlation,
                endpoint_id: crate::generated::application_intent_endpoint_stable_id(context),
                fields: Vec::new(),
            },
        };
        self.reserve_intent(context, PendingDetail::None, next, encoded)
            .map(|intent| intent.record.correlation)
    }

    #[cfg(test)]
    pub fn begin_model_select_intent(
        &mut self,
        receipt: ModelSelectionReceipt,
    ) -> Result<u64, UiError> {
        self.register_model_select_intent(receipt)
            .map(|intent| intent.record.correlation)
            .map_err(|(_, error)| error)
    }

    /// Remove an unsent request and release its matching picker or presentation reservation.
    pub fn abandon_intent(&mut self, correlation: u64) {
        let Some(pending) = self.pending.remove(&correlation) else {
            return;
        };
        match pending.endpoint {
            ApplicationIntentEndpoint::FileDialogOpen => {
                if let PendingDetail::FileDialog(target) = pending.detail {
                    self.clear_dialog_target_if_matches(&target);
                }
            }
            ApplicationIntentEndpoint::PresentationSelect => {
                self.presentation_model.clear_sent();
            }
            _ => {}
        }
    }

    /// Count unsettled requests across application systems.
    pub fn pending_count(&self) -> usize {
        self.pending.len()
    }

    /// Test a predicate against outstanding endpoints until one matches.
    pub(super) fn any_pending(
        &self,
        mut predicate: impl FnMut(ApplicationIntentEndpoint) -> bool,
    ) -> bool {
        self.pending
            .values()
            .any(|pending| predicate(pending.endpoint))
    }

    /// Check the incoming endpoint against each pending operation's conflict rules.
    pub(super) fn pending_conflict(&self, incoming: ApplicationIntentEndpoint) -> bool {
        self.any_pending(|pending| incoming.conflicts_with(pending))
    }

    /// Check for an outstanding request with this exact endpoint.
    pub fn has_pending(&self, context: ApplicationIntentEndpoint) -> bool {
        self.any_pending(|pending| pending == context)
    }

    /// Determine whether any pending request belongs to the specified native system.
    pub(super) fn has_system_pending(&self, system: ApplicationSystem) -> bool {
        self.any_pending(|pending| application_intent_system(pending) == system)
    }

    /// Check for unsettled dataset browsing commands.
    pub(crate) fn has_explore_pending(&self) -> bool {
        self.has_system_pending(ApplicationSystem::Explore)
    }

    /// Check for unsettled viewer upscale commands.
    pub(crate) fn has_upscale_pending(&self) -> bool {
        self.has_system_pending(ApplicationSystem::Upscale)
    }

    /// Report never-issued correlations and return the expected identity for pending replies.
    pub(super) fn pending_receipt(&mut self, correlation: u64) -> Option<AcceptedIntent> {
        if correlation == 0 || correlation >= self.next_correlation {
            self.report_error(
                notices::Origin::Protocol,
                UiError::protocol("IntentReply correlation was never issued"),
            );
            return None;
        }
        self.pending_intent(correlation)
            .map(|endpoint| AcceptedIntent {
                correlation,
                endpoint,
            })
    }

    #[cfg(test)]
    pub fn pending_endpoint(&self, correlation: u64) -> Option<u64> {
        self.pending_intent(correlation)
            .map(crate::generated::application_intent_endpoint_stable_id)
    }

    /// Resolve a correlation to its registered endpoint while it remains outstanding.
    pub(crate) fn pending_intent(&self, correlation: u64) -> Option<ApplicationIntentEndpoint> {
        self.pending
            .get(&correlation)
            .map(|pending| pending.endpoint)
    }

    /// Borrow the picker target retained for a given correlation.
    pub(super) fn pending_dialog_target(&self, correlation: u64) -> Option<&FileDialogTarget> {
        self.pending_detail(correlation)
            .and_then(PendingDetail::dialog_target)
    }

    /// Find the first pending picker destination in correlation order.
    pub(super) fn pending_file_dialog_target(&self) -> Option<&FileDialogTarget> {
        self.pending
            .values()
            .find_map(|pending| pending.detail.dialog_target())
    }

    /// Release the current picker context only if this request owns its target.
    pub(super) fn clear_pending_dialog_context(&mut self, correlation: u64) {
        if let Some(context) = &self.dialog_context
            && self.pending_dialog_target(correlation) == Some(&context.target)
        {
            self.clear_dialog_context();
        }
    }

    /// Borrow the request-specific metadata recorded during admission.
    pub(super) fn pending_detail(&self, correlation: u64) -> Option<&PendingDetail> {
        self.pending
            .get(&correlation)
            .map(|pending| &pending.detail)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view_model::test_support::*;
    #[test]
    fn annotation_commands_and_stop_retain_distinct_pending_replies() {
        let mut model = bootstrapped();
        let edit = model
            .begin_intent(ApplicationIntentEndpoint::AnnotationEdit)
            .unwrap();
        let stop = model
            .begin_intent(ApplicationIntentEndpoint::AnnotationStop)
            .unwrap();
        let next = model
            .begin_intent(ApplicationIntentEndpoint::AnnotationEdit)
            .unwrap();
        assert_ne!(edit, stop);
        assert_ne!(stop, next);
        model.abandon_intent(stop);
        assert_eq!(
            model.pending_intent(edit),
            Some(ApplicationIntentEndpoint::AnnotationEdit)
        );
        assert_eq!(
            model.pending_intent(next),
            Some(ApplicationIntentEndpoint::AnnotationEdit)
        );
        model.peer_disconnected(UiError::transport("closed"));
        assert!(model.pending.is_empty());
    }

    #[test]
    fn pending_admission_checks_direction_without_retiring_the_prior_request() {
        use ApplicationIntentEndpoint::*;
        let mut model = bootstrapped();
        let fact = crate::generated::FILE_DIALOGS
            .iter()
            .find(|fact| fact.workflows.contains(&FeatureId::Train))
            .unwrap();
        model.register_dialog(fact, FeatureId::Train).unwrap();
        let mut check = |first, second, permitted| {
            let original = model.begin_intent(first).unwrap();
            let next = model.next_correlation;
            assert_eq!(!model.pending_conflict(second), permitted);
            let result = model.begin_intent(second);
            assert_eq!(
                result.is_ok(),
                permitted,
                "{first:?} followed by {second:?}"
            );
            if permitted {
                assert_eq!(result.unwrap(), next);
                assert_eq!(model.pending_intent(next), Some(second));
                model.abandon_intent(next);
            } else {
                assert_eq!(result.unwrap_err().kind, UiErrorKind::Busy);
                assert_eq!(model.next_correlation, next);
            }
            assert_eq!(model.pending_intent(original), Some(first));
            model.abandon_intent(original);
            if model.dialog_context().is_none() {
                model.register_dialog(fact, FeatureId::Train).unwrap();
            }
        };
        for (command, stop) in [
            (FileDialogOpen, FileDialogStop),
            (FileDialogBrowse, FileDialogStop),
            (LiveStart, LiveStop),
            (LiveCancelCropEdit, LiveStop),
            (LiveApplyCrop, LiveStop),
            (LiveEditPolicy, LiveStop),
        ] {
            check(command, stop, true);
            check(stop, command, false);
            check(stop, stop, false);
        }
        for edit in [LiveStart, LiveBeginCropEdit, LiveApplyCrop, LiveUndoCrop] {
            check(edit, LiveCancelCropEdit, true);
            check(LiveCancelCropEdit, edit, false);
        }
        check(LiveCancelCropEdit, LiveCancelCropEdit, false);
        check(LiveEditPolicy, LiveCancelCropEdit, false);
        check(LiveCancelCropEdit, LiveEditPolicy, false);
        for query in [LiveRefreshVideoDevices, LiveReadCatalog] {
            check(query, query, false);
            for operation in [
                LiveStart,
                LiveApplyCrop,
                LiveCancelCropEdit,
                LiveStop,
                LiveEditPolicy,
            ] {
                check(query, operation, true);
                check(operation, query, true);
            }
        }
        check(LiveReadCatalog, LiveRefreshVideoDevices, true);
        check(LiveRefreshVideoDevices, LiveReadCatalog, true);
        check(AnnotationEdit, AnnotationEdit, true);
        check(AnnotationStop, AnnotationEdit, true);
        check(DatasetStop, LiveStart, true);
        check(DatasetCompile, DatasetStop, false);
        check(DatasetStop, DatasetCompile, false);
        check(TrainingResume, TrainingStop, false);
        check(TrainingStop, TrainingResume, false);
    }

    #[test]
    fn pending_admission_is_bounded_exclusive_and_cleared_on_disconnect() {
        let mut model = bootstrapped();
        let start = model
            .begin_intent(ApplicationIntentEndpoint::ValidationStart)
            .unwrap();
        assert!(
            model
                .begin_intent(ApplicationIntentEndpoint::ValidationStart)
                .is_err()
        );
        assert!(
            model
                .begin_intent(ApplicationIntentEndpoint::ValidationStop)
                .is_err()
        );
        model.abandon_intent(start);
        let stop = model
            .begin_intent(ApplicationIntentEndpoint::ValidationStop)
            .unwrap();
        assert!(model.pending_endpoint(stop).is_some());
        model.peer_disconnected(UiError::transport("gone"));
        assert_eq!(model.pending_count(), 0);
        assert_eq!(model.pending_endpoint(stop), None);
    }

    #[test]
    fn encoded_identity_is_stored_once_and_invalid_identity_consumes_no_capacity() {
        let mut model = bootstrapped();
        let intent = model.register_intent(request::DatasetStop).unwrap().record;
        assert_eq!(
            model.pending_endpoint(intent.correlation),
            Some(intent.endpoint_id)
        );
        model.abandon_intent(intent.correlation);
        let correlation = model.next_correlation;
        let mut invalid = crate::generated::encode_dataset_Stop(correlation);
        invalid.record.endpoint_id = 0;
        for malformed in [
            invalid,
            crate::generated::encode_dataset_Stop(correlation + 1),
        ] {
            let invalid = model.reserve_intent(
                ApplicationIntentEndpoint::DatasetStop,
                PendingDetail::None,
                model.next_registration().unwrap(),
                malformed,
            );
            assert_eq!(invalid.unwrap_err().kind, UiErrorKind::Protocol);
            assert_eq!(model.next_correlation, correlation);
        }
        assert_eq!(model.pending_count(), 0);
    }

    #[test]
    fn interaction_unknown_and_wrapper_mismatch_never_enter_pending_admission() {
        let mut model = bootstrapped();
        for endpoint_id in [
            crate::generated::ENDPOINT_Explore_UpdateViewport,
            crate::generated::ENDPOINT_Annotation_Input,
            u64::MAX,
        ] {
            let mut malformed = crate::generated::encode_dataset_Stop(model.next_correlation);
            malformed.record.endpoint_id = endpoint_id;
            let result = model.reserve_intent(
                ApplicationIntentEndpoint::DatasetStop,
                PendingDetail::None,
                model.next_registration().unwrap(),
                malformed,
            );
            assert_eq!(result.unwrap_err().kind, UiErrorKind::Protocol);
        }
        let mismatch = model.reserve_intent(
            ApplicationIntentEndpoint::DatasetStop,
            PendingDetail::None,
            model.next_registration().unwrap(),
            crate::generated::encode_validation_Stop(model.next_correlation),
        );
        assert_eq!(mismatch.unwrap_err().kind, UiErrorKind::Protocol);
        assert_eq!(model.pending_count(), 0);
    }

    #[test]
    fn every_training_endpoint_uses_one_generated_owner_admission_family() {
        let mut model = bootstrapped();
        for endpoint in [
            ApplicationIntentEndpoint::TrainingStart,
            ApplicationIntentEndpoint::TrainingStop,
            ApplicationIntentEndpoint::TrainingQuery,
            ApplicationIntentEndpoint::TrainingSelect,
            ApplicationIntentEndpoint::TrainingClear,
            ApplicationIntentEndpoint::TrainingStartRemote,
            ApplicationIntentEndpoint::TrainingStopRemote,
            ApplicationIntentEndpoint::TrainingRetryReconciliation,
        ] {
            let correlation = model.begin_intent(endpoint).unwrap();
            assert!(
                model
                    .begin_intent(ApplicationIntentEndpoint::TrainingStart)
                    .is_err()
            );
            model.abandon_intent(correlation);
        }
    }

    #[test]
    fn pending_capacity_and_correlation_exhaustion_remain_bounded() {
        let mut model = bootstrapped();
        for correlation in 1..=MAX_PENDING_INTENTS as u64 {
            let issued = model.register_intent(request::AnnotationStop).unwrap();
            assert_eq!(issued.record.correlation, correlation);
        }
        let next = model.next_correlation;
        for endpoint in [
            ApplicationIntentEndpoint::ValidationStart,
            ApplicationIntentEndpoint::AnnotationEdit,
        ] {
            assert_eq!(
                model.begin_intent(endpoint).unwrap_err().kind,
                UiErrorKind::Busy
            );
        }
        assert_eq!(model.pending_count(), MAX_PENDING_INTENTS);
        // Detail errors are still diagnosed ahead of global capacity.
        for registration in [
            model.register_intent(request::ModelStop),
            model.register_intent(request::ModelSelect(ModelSelectionRequest {
                workflow: FeatureId::Train,
            })),
            model.register_intent_with_detail(request::DatasetStop, PendingDetail::ModelStop),
            model.register_intent_with_detail(
                request::FileDialogStop(crate::generated::FileDialogStop { generation: 1 }),
                PendingDetail::ModelStop,
            ),
            model.register_intent_with_detail(
                request::ModelSelect(ModelSelectionRequest {
                    workflow: FeatureId::Train,
                }),
                PendingDetail::ModelStop,
            ),
        ] {
            assert_eq!(registration.unwrap_err().1.kind, UiErrorKind::Protocol);
        }
        assert_eq!(
            model
                .begin_intent(ApplicationIntentEndpoint::FileDialogOpen)
                .unwrap_err()
                .kind,
            UiErrorKind::InvalidIntent
        );
        assert_eq!(model.next_correlation, next);
        model.abandon_intent(1);
        assert_eq!(
            model
                .register_model_stop_intent()
                .unwrap()
                .record
                .correlation,
            next
        );
        model.peer_disconnected(UiError::transport("offline"));
        assert_eq!(
            model
                .register_intent(request::DatasetStop)
                .unwrap_err()
                .1
                .kind,
            UiErrorKind::Transport
        );
        assert_eq!(model.next_correlation, next + 1);
        model
            .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, bootstrap_snapshots())
            .unwrap();
        model.next_correlation = u64::MAX;
        assert!(
            model
                .begin_intent(ApplicationIntentEndpoint::ValidationStart)
                .is_err()
        );
        assert_eq!(model.next_correlation, u64::MAX);
        assert!(model.pending.is_empty());
    }

    #[test]
    fn settings_and_training_pending_families_are_exclusive() {
        let mut model = bootstrapped();
        let save = model
            .begin_intent(ApplicationIntentEndpoint::SettingsUpdate)
            .unwrap();
        assert!(
            model
                .begin_intent(ApplicationIntentEndpoint::SettingsReset)
                .is_err()
        );
        assert!(model.native_settings_unsettled());
        model.abandon_intent(save);
        let query = model
            .begin_intent(ApplicationIntentEndpoint::TrainingQuery)
            .unwrap();
        for conflict in [
            ApplicationIntentEndpoint::TrainingStart,
            ApplicationIntentEndpoint::TrainingStartRemote,
            ApplicationIntentEndpoint::TrainingClear,
        ] {
            assert!(model.begin_intent(conflict).is_err());
        }
        model.abandon_intent(query);
        assert!(
            model
                .begin_intent(ApplicationIntentEndpoint::TrainingStart)
                .is_ok()
        );
    }

    #[test]
    fn explore_preview_detail_and_rerolls_share_one_pending_admission() {
        let mut model = bootstrapped();
        let snapshot = model.explore.snapshot.as_mut().unwrap();
        snapshot.ready = true;
        snapshot.busy = false;
        assert!(model.explore_mutation_available());
        let endpoints = [
            ApplicationIntentEndpoint::ExploreUpdateAugmentation,
            ApplicationIntentEndpoint::ExploreRerollAugmentation,
            ApplicationIntentEndpoint::ExploreUpdateDetail,
            ApplicationIntentEndpoint::ExploreReroll,
        ];
        for endpoint in endpoints {
            let correlation = model.begin_intent(endpoint).unwrap();
            assert!(model.explore_mutation_available());
            assert!(model.has_explore_pending());
            for conflict in endpoints {
                assert!(model.begin_intent(conflict).is_err());
            }
            model.abandon_intent(correlation);
        }
    }

    #[test]
    fn dialog_completion_before_open_reply_and_stale_terminal_are_ordered() {
        let fact = crate::generated::FILE_DIALOGS
            .iter()
            .find(|fact| fact.workflows.contains(&FeatureId::Train))
            .unwrap();
        let mut model = bootstrapped();
        model.register_dialog(fact, FeatureId::Train).unwrap();
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::FileDialogOpen)
            .unwrap();
        let loading = settings_dialog_admission(fact, 3, 10);
        let terminal = dialog_completion(loading.target.clone(), loading.generation, 13, None);
        let completed = ApplicationEvent::FileDialogFileDialogCompleted(
            crate::generated::FileDialogCompleted {
                snapshot: terminal.clone(),
            },
        );
        model.reduce_event(completed.clone());
        assert!(model.has_pending(ApplicationIntentEndpoint::FileDialogOpen));
        model.reduce_reply(correlation, Ok(ApplicationReply::FileDialogOpen(loading)));
        assert_eq!(model.pending_count(), 0);
        assert_eq!(model.file_dialog, Some(terminal));
        assert!(model.dialog_context().is_none());

        model.register_dialog(fact, FeatureId::Train).unwrap();
        let next = model
            .begin_intent(ApplicationIntentEndpoint::FileDialogOpen)
            .unwrap();
        model.reduce_event(completed.clone());
        assert!(model.dialog_context().is_some());
        let reopened = settings_dialog_admission(fact, 4, 14);
        model.reduce_reply(next, Ok(ApplicationReply::FileDialogOpen(reopened.clone())));
        model.reduce_event(completed);
        assert_eq!(model.file_dialog, Some(reopened));
        assert!(model.notices.is_empty());
        assert!(model.dialog_context().is_some());
    }

    #[test]
    fn settings_dialog_predicates_and_reconnect_context_are_native_owned() {
        let mut model = bootstrapped();
        assert!(model.settings_edit_available());
        let save = model
            .begin_intent(ApplicationIntentEndpoint::SettingsUpdate)
            .unwrap();
        assert!(model.native_settings_unsettled());
        model.abandon_intent(save);
        let fact = crate::generated::FILE_DIALOGS
            .iter()
            .find(|fact| fact.workflows.contains(&FeatureId::Train))
            .unwrap();
        assert!(model.file_dialog_open_available(fact, FeatureId::Train));
        model.register_dialog(fact, FeatureId::Train).unwrap();
        let open = model
            .begin_intent(ApplicationIntentEndpoint::FileDialogOpen)
            .unwrap();
        assert!(!model.file_dialog_open_available(fact, FeatureId::Train));
        assert!(model.dialog_context().is_some());
        model.peer_disconnected(UiError::transport("closed"));
        assert_eq!(model.pending_endpoint(open), None);
        assert!(model.dialog_context().is_none());
        assert!(model.file_dialog.is_some());
    }
}

impl ApplicationModel {
    /// Recent fingerprints take precedence, even during settlement. Retired
    /// and impossible correlations never require walking a payload.
    pub(crate) fn accept_reply(
        &mut self,
        reply: &crate::protocol::IntentReply,
    ) -> Option<AcceptedIntent> {
        if let Some((_, previous)) = self
            .settled_replies
            .iter()
            .find(|(id, _)| *id == reply.correlation)
        {
            if *previous != reply_fingerprint(reply) {
                self.report_error(
                    notices::Origin::Protocol,
                    UiError::protocol("IntentReply replay changed its result"),
                );
            }
            return None;
        }
        let accepted = self.pending_receipt(reply.correlation)?;
        if self.settled_replies.len() == MAX_PENDING_INTENTS {
            self.settled_replies.pop_front();
        }
        self.settled_replies
            .push_back((accepted.correlation, reply_fingerprint(reply)));
        Some(accepted)
    }
}

/// Compute the reply digest used to distinguish duplicates from conflicting replays.
fn reply_fingerprint(reply: &crate::protocol::IntentReply) -> u64 {
    use std::hash::{Hash, Hasher};
    /// Hash a nested wire value with its variant and contents.
    fn value_hash(value: &crate::application_codec::Value, hash: &mut impl Hasher) {
        use crate::application_codec::Value;
        std::mem::discriminant(value).hash(hash);
        match value {
            Value::Null => {}
            Value::Bool(value) => value.hash(hash),
            Value::Signed(value) => value.hash(hash),
            Value::Unsigned(value) => value.hash(hash),
            Value::Float(value) => value.to_bits().hash(hash),
            Value::Text(value) => value.hash(hash),
            Value::Bytes(value) => value.hash(hash),
            Value::Array(values) => {
                values.len().hash(hash);
                for value in values {
                    value_hash(value, hash);
                }
            }
            Value::Object(values) => {
                values.len().hash(hash);
                for (key, value) in values {
                    key.hash(hash);
                    value_hash(value, hash);
                }
            }
        }
    }
    let mut hash = std::collections::hash_map::DefaultHasher::new();
    match &reply.result {
        Ok(value) => {
            true.hash(&mut hash);
            value_hash(value, &mut hash);
        }
        Err(error) => {
            false.hash(&mut hash);
            std::mem::discriminant(&error.category).hash(&mut hash);
            error.detail.hash(&mut hash);
        }
    }
    hash.finish()
}
