use super::model_selection::model_settings_projection;
use super::*;

/// Groups the generated execution endpoints used to test workflow availability.
pub(crate) struct ComputeEndpoints {
    /// Identifies the standard request for beginning this computation.
    pub(crate) start: ApplicationIntentEndpoint,
    /// Identifies the cancellation request for the same workflow.
    pub(crate) stop: ApplicationIntentEndpoint,
    /// Includes the training continuation endpoint when supported.
    resume: Option<ApplicationIntentEndpoint>,
}

impl ComputeEndpoints {
    /// Recognize either a normal launch or the configured resume action.
    fn is_start(&self, endpoint: ApplicationIntentEndpoint) -> bool {
        endpoint == self.start || Some(endpoint) == self.resume
    }
}

impl ApplicationModel {
    /// Return launch and cancellation endpoints for Train, Validate, Predict or Export only.
    pub(crate) fn compute_endpoints(page: FeatureId) -> Option<ComputeEndpoints> {
        use crate::generated::request::{self, Intent};
        let (start, stop, resume) = match page {
            FeatureId::Train => (
                request::TrainingStart::ENDPOINT,
                request::TrainingStop::ENDPOINT,
                Some(request::TrainingResume::ENDPOINT),
            ),
            FeatureId::Validate => (
                request::ValidationStart::ENDPOINT,
                request::ValidationStop::ENDPOINT,
                None,
            ),
            FeatureId::Predict => (
                request::PredictStart::ENDPOINT,
                request::PredictStop::ENDPOINT,
                None,
            ),
            FeatureId::Export => (
                request::ExportSystemStart::ENDPOINT,
                request::ExportSystemStop::ENDPOINT,
                None,
            ),
            _ => return None,
        };
        Some(ComputeEndpoints {
            start,
            stop,
            resume,
        })
    }

    /// Check whether launch or resume still awaits a reply for the page.
    pub(crate) fn execution_start_pending(&self, page: FeatureId) -> bool {
        Self::compute_endpoints(page)
            .is_some_and(|actions| self.any_pending(|endpoint| actions.is_start(endpoint)))
    }

    /// Include pending cancellation when testing outstanding execution requests.
    fn execution_pending(&self, page: FeatureId) -> bool {
        Self::compute_endpoints(page).is_some_and(|actions| {
            self.any_pending(|endpoint| actions.is_start(endpoint) || endpoint == actions.stop)
        })
    }

    /// Borrow the installed computation state without requiring that it be active.
    fn native_operation(&self, page: FeatureId) -> Option<&ComputeUiState> {
        match page {
            FeatureId::Train => Some(&self.workflow.training.as_ref()?.local),
            FeatureId::Validate => Some(&self.workflow.validation.as_ref()?.operation),
            FeatureId::Predict => Some(&self.predict_snapshot.as_ref()?.operation),
            FeatureId::Export => self.workflow.export.as_ref(),
            _ => None,
        }
    }

    /// Check whether pending requests permit this page's start endpoint.
    fn compute_system_idle(&self, page: FeatureId) -> bool {
        Self::compute_endpoints(page).is_some_and(|actions| !self.pending_conflict(actions.start))
    }

    /// Allow validation navigation when settings are editable and launch has no pending conflict.
    pub fn validation_navigation_available(&self) -> bool {
        self.settings_edit_available() && self.compute_system_idle(FeatureId::Validate)
    }

    /// Detect an open picker, pending settings mutation or unconfirmed Explore filter change.
    pub fn native_settings_unsettled(&self) -> bool {
        self.dialog_context.is_some()
            || self.any_pending(|endpoint| {
                endpoint.is_settings_mutation()
                    || endpoint == ApplicationIntentEndpoint::ExploreUpdateFilter
            })
    }

    /// Allow connected edits with installed settings and no picker or conflicting non-update
    /// mutation.
    pub fn settings_edit_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.settings_snapshot.is_some()
            && self.dialog_context.is_none()
            && !self.any_pending(|endpoint| {
                endpoint.is_settings_mutation()
                    && endpoint != ApplicationIntentEndpoint::SettingsUpdate
            })
    }

    /// Apply the primary action lock to workflow settings except on Live.
    pub fn workflow_settings_edit_available(&self, feature: FeatureId) -> bool {
        self.settings_edit_available()
            && (feature == FeatureId::Live || !self.primary_action_active(feature))
    }

    /// Use the general edit gate for Export and the workflow gate elsewhere.
    pub(crate) fn model_edit_available(&self, workflow: FeatureId) -> bool {
        if workflow == FeatureId::Export {
            self.settings_edit_available()
        } else {
            self.workflow_settings_edit_available(workflow)
        }
    }

    /// Require settled settings, stable cropping and no protected Live slots beyond the first.
    pub fn settings_reset_available(&self) -> bool {
        self.settings_edit_available()
            && !self.native_settings_unsettled()
            && !self.live_crop_changing()
            && !self.live_protected_slots().iter().skip(1).any(|&used| used)
    }

    /// Borrow protected slot flags only while Live is running.
    pub(crate) fn live_protected_slots(&self) -> &[bool] {
        self.live_snapshot
            .as_ref()
            .filter(|s| s.running)
            .map_or(&[], |s| &s.capture.protectedslots)
    }

    /// Require the catalog fact to belong to the feature and the picker to be available.
    pub fn file_dialog_open_available(&self, fact: &FileDialogFact, feature: FeatureId) -> bool {
        DialogContext::owns(fact, feature) && self.ordinary_dialog_available()
    }

    /// Check for settled settings and an idle connected picker with no pending commands.
    pub(super) fn ordinary_dialog_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.dialog_context.is_none()
            && !self.native_settings_unsettled()
            && self
                .file_dialog
                .as_ref()
                .is_some_and(|snapshot| !snapshot.active)
            && !self.has_system_pending(crate::generated::ApplicationSystem::FileDialog)
    }

    /// Detect any outstanding request owned by the training system.
    pub(crate) fn training_family_pending(&self) -> bool {
        self.has_system_pending(crate::generated::ApplicationSystem::Training)
    }

    /// Check model idleness, settled inputs and workflow compatibility before preparation.
    pub fn model_selection_available(&self, settings: &GuiSettingsState, page: FeatureId) -> bool {
        if self.connection != ConnectionState::Connected
            || (page == FeatureId::Export
                && !settings.workflows.exportstate.exportonnx
                && !settings.workflows.exportstate.buildtensorrt)
        {
            return false;
        }
        if self.settings_snapshot.is_none()
            || !self
                .model_snapshot
                .as_ref()
                .is_some_and(|state| !state.active)
            || self.native_settings_unsettled()
            || self.model_request_pending()
        {
            return false;
        }
        (page != FeatureId::Train
            || self
                .workflow
                .train_continuation
                .allows(&settings.workflows.train, ContinuationMode::Transfer))
            && model_settings_projection(settings, page)
                .is_some_and(|effective| effective.can_prepare())
    }

    /// Allow cancellation of an active preparation with no prior stop or pending model request.
    pub fn model_stop_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.model_snapshot.as_ref().is_some_and(|state| {
                state.active
                    && state.terminal.outcome != ModelSelectionOutcome::CancellationRequested
            })
            && !self.model_request_pending()
    }

    /// Require a connected idle compiler with settled settings and no compile conflict.
    pub fn dataset_compile_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.settings_snapshot.is_some()
            && self
                .workflow
                .dataset
                .as_ref()
                .is_some_and(|state| !state.active)
            && !self.native_settings_unsettled()
            && !self.pending_conflict(ApplicationIntentEndpoint::DatasetCompile)
    }

    /// Allow stopping an active dataset compilation before cancellation has been requested.
    pub fn dataset_stop_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.workflow.dataset.as_ref().is_some_and(|snapshot| {
                snapshot.active
                    && snapshot.terminal.outcome
                        != crate::generated::ArtifactTerminalOutcome::CancellationRequested
            })
            && !self.pending_conflict(ApplicationIntentEndpoint::DatasetStop)
    }

    /// Check launch inputs, preparation, pending conflicts and workflow-specific activity for the
    /// requested page.
    pub fn compute_start_available(&self, settings: &GuiSettingsState, page: FeatureId) -> bool {
        if page == FeatureId::Export
            && !settings.workflows.exportstate.exportonnx
            && !settings.workflows.exportstate.buildtensorrt
        {
            return false;
        }
        let orchestrated = matches!(
            page,
            FeatureId::Train | FeatureId::Validate | FeatureId::Predict
        );
        if self.connection != ConnectionState::Connected
            || self.settings_snapshot.is_none()
            || self.workflow.pending_start.is_some()
            || self.dialog_context.is_some()
            || self.has_pending(ApplicationIntentEndpoint::SettingsReset)
        {
            return false;
        }
        if orchestrated {
            if !model_settings_projection(settings, page)
                .is_some_and(|selection| selection.can_prepare())
            {
                return false;
            }
        } else if self.native_settings_unsettled()
            || self.model_request_pending()
            || !self.model_selection_matches(settings, page)
        {
            return false;
        }
        match page {
            FeatureId::Train => {
                let Some(actions) = Self::compute_endpoints(page) else {
                    return false;
                };
                if self.workflow.output.saved().is_some_and(|saved| {
                    !saved.selection_ready(
                        &settings.workflows.train,
                        &self.workflow.train_continuation,
                    )
                }) {
                    return false;
                }
                self.workflow
                    .train_continuation
                    .can_start(&settings.workflows.train)
                    && self.workflow.training.as_ref().is_some_and(|snapshot| {
                        snapshot.activity == crate::generated::TrainingActivity::Idle
                    })
                    && !self.any_pending(|endpoint| {
                        actions.start.conflicts_with(endpoint)
                            && !matches!(
                                endpoint,
                                ApplicationIntentEndpoint::TrainingOpenRun
                                    | ApplicationIntentEndpoint::TrainingHistory
                            )
                    })
            }
            FeatureId::Validate | FeatureId::Predict | FeatureId::Export => {
                (page != FeatureId::Predict
                    || !self
                        .predict_snapshot
                        .as_ref()
                        .is_some_and(|snapshot| snapshot.inspection.active))
                    && self.compute_start_available_for(self.native_operation(page), page)
            }
            FeatureId::Live | FeatureId::Annotate | FeatureId::Explore => false,
        }
    }

    /// Require an inactive native operation and no pending launch conflict.
    fn compute_start_available_for(
        &self,
        snapshot: Option<&ComputeUiState>,
        page: FeatureId,
    ) -> bool {
        snapshot.is_some_and(|value| !value.active) && self.compute_system_idle(page)
    }

    /// Native activity is independent of preparation and submitted intent settlement.
    pub fn current_native_operation(&self, page: FeatureId) -> Option<&ComputeUiState> {
        if self.connection != ConnectionState::Connected {
            return None;
        }
        self.native_operation(page)
            .filter(|operation| operation.active)
    }

    /// Map active primary actions to the generated execution settings ownership order.
    pub(crate) fn execution_edit_locks(&self) -> crate::generated::ExecutionSettingsMask {
        crate::generated::EXECUTION_SETTINGS_OWNERS
            .map(|feature| self.primary_action_active(feature))
    }

    /// Queued preflight edits may settle until native execution owns the request.
    pub fn execution_edit_submission_availability(
        &self,
    ) -> crate::generated::ExecutionSettingsMask {
        crate::generated::EXECUTION_SETTINGS_OWNERS
            .map(|feature| self.execution_edit_submission_available(feature))
    }

    /// Allow queued edits to settle only while the owning workflow permits preflight submissions.
    pub fn execution_edit_submission_available(&self, page: FeatureId) -> bool {
        match page {
            FeatureId::Train => {
                !self.training_family_pending()
                    && self.workflow.training.as_ref().is_some_and(|state| {
                        state.activity == crate::generated::TrainingActivity::Idle
                            && !state.local.active
                    })
            }
            FeatureId::Validate | FeatureId::Predict => {
                self.current_native_operation(page).is_none() && !self.execution_pending(page)
            }
            _ => false,
        }
    }

    /// Preparation and accepted execution both own the primary Stop presentation.
    pub fn primary_action_active(&self, page: FeatureId) -> bool {
        if self.connection != ConnectionState::Connected {
            return false;
        }
        match page {
            FeatureId::Live => {
                self.live_snapshot
                    .as_ref()
                    .is_some_and(|state| state.running || state.cancellationrequested)
                    || self.any_pending(|endpoint| {
                        matches!(
                            endpoint,
                            ApplicationIntentEndpoint::LiveStart
                                | ApplicationIntentEndpoint::LiveStop
                        )
                    })
            }
            FeatureId::Annotate => {
                self.has_pending(ApplicationIntentEndpoint::AnnotationSave)
                    || self.annotation.save_active()
            }
            FeatureId::Explore => false,
            FeatureId::Train | FeatureId::Validate | FeatureId::Predict | FeatureId::Export => {
                self.workflow.preparation(page).is_some()
                    || self
                        .native_operation(page)
                        .is_some_and(|state| state.active)
                    || self.execution_pending(page)
            }
        }
    }

    /// Require an uncancelled local training activity or an active conflict-free computation.
    fn native_stop_available(&self, page: FeatureId) -> bool {
        let Some(operation) = self.native_operation(page) else {
            return false;
        };
        if operation.terminal.outcome == ComputeOperationOutcome::CancellationRequested {
            return false;
        }
        if page == FeatureId::Train {
            self.workflow.training.as_ref().is_some_and(|snapshot| {
                snapshot.activity == crate::generated::TrainingActivity::Local
            }) && !self.execution_pending(page)
        } else {
            operation.active && self.compute_system_idle(page)
        }
    }

    /// Prefer cancelling preparation when present, otherwise check the native stop gate.
    pub fn compute_stop_available(&self, page: FeatureId) -> bool {
        self.connection == ConnectionState::Connected
            && self.workflow.preparation(page).map_or_else(
                || self.native_stop_available(page),
                |preparation| !preparation.cancelled(),
            )
    }

    /// Allow pause only for a connected video prediction whose native operation can stop.
    pub fn predict_pause_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self
                .predict_snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.video)
            && self.native_stop_available(FeatureId::Predict)
    }

    /// Check for an available device path in a catalog that has finished refreshing.
    pub(crate) fn live_video_available(&self, path: &str) -> bool {
        self.live_video_devices.as_ref().is_some_and(|state| {
            !state.refreshing
                && state.inventory.devices.iter().any(|device| {
                    device.path == path
                        && device.availability
                            == crate::generated::VideoDeviceAvailability::Available
                })
        })
    }

    /// Allow Live policy dispatch when connected and free of conflicting requests.
    pub(crate) fn live_edit_dispatch_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && !self.pending_conflict(ApplicationIntentEndpoint::LiveEditPolicy)
    }

    /// Validate selected GPU and source availability, idle capture and compatible pending work.
    pub fn live_start_available(&self, source: crate::generated::LiveSource) -> bool {
        self.connection == ConnectionState::Connected
            && self.settings_snapshot.as_ref().is_some_and(|installed| {
                let live = &installed.settingsstate.workflows.live;
                installed
                    .cudadevices
                    .iter()
                    .any(|gpu| gpu.ordinal == live.request.deviceid)
                    && (source != crate::generated::LiveSource::VideoDevice
                        || self.live_video_available(&live.videodevicepath))
            })
            && !self.native_settings_unsettled()
            && self
                .live_snapshot
                .as_ref()
                .is_some_and(|snapshot| !snapshot.running && !snapshot.cancellationrequested)
            && !self.any_pending(|endpoint| {
                ApplicationIntentEndpoint::LiveStart.conflicts_with(endpoint)
                    || endpoint == ApplicationIntentEndpoint::LiveReadCatalog
                    || (source == crate::generated::LiveSource::VideoDevice
                        && endpoint == ApplicationIntentEndpoint::LiveRefreshVideoDevices)
            })
    }

    /// Treat pending start as active for withdrawal while applying stop conflicts and
    /// command-specific exclusions.
    fn live_command_available(
        &self,
        mut excludes: impl FnMut(ApplicationIntentEndpoint) -> bool,
    ) -> bool {
        let Some(snapshot) = self.live_snapshot.as_ref() else {
            return false;
        };
        if self.connection != ConnectionState::Connected || snapshot.cancellationrequested {
            return false;
        }
        let mut active = snapshot.running;
        let blocked = self.any_pending(|endpoint| {
            active |= endpoint == ApplicationIntentEndpoint::LiveStart;
            ApplicationIntentEndpoint::LiveStop.conflicts_with(endpoint) || excludes(endpoint)
        });
        active && !blocked
    }

    /// Permit withdrawal of pending or running capture before cancellation begins.
    pub fn live_stop_available(&self) -> bool {
        self.live_command_available(|_| false)
    }

    /// Detect native crop work or a pending crop command.
    pub(crate) fn live_crop_changing(&self) -> bool {
        self.live_snapshot
            .as_ref()
            .is_some_and(|snapshot| snapshot.croppending)
            || self.any_pending(ApplicationIntentEndpoint::is_live_crop)
    }

    /// Require running capture in the requested mode with no crop already in flight.
    pub(crate) fn live_crop_available(&self, mode: crate::generated::LiveCaptureMode) -> bool {
        self.live_snapshot.as_ref().is_some_and(|snapshot| {
            snapshot.running && !snapshot.croppending && snapshot.capture.mode == mode
        }) && self.live_command_available(ApplicationIntentEndpoint::is_live_start_or_crop)
    }

    /// Offer the previous processing crop only when no refusal is outstanding.
    pub(crate) fn live_undo_available(&self) -> bool {
        self.live_crop_available(crate::generated::LiveCaptureMode::Processing)
            && self.live_snapshot.as_ref().is_some_and(|state| {
                state.capture.croprefusal.is_none() && state.capture.previouscrop.is_some()
            })
    }

    /// Allow withdrawal of eligible pending or interactive crop work once per cancellation.
    pub(crate) fn live_cancel_available(&self) -> bool {
        use crate::generated::LiveCaptureMode;
        let mut pending_edit = false;
        !self.workflow.cancelling_live_crop
            && self.live_command_available(|endpoint| {
                pending_edit |= endpoint.is_live_start_or_crop();
                endpoint == ApplicationIntentEndpoint::LiveCancelCropEdit
            })
            && (pending_edit
                || self.live_snapshot.as_ref().is_some_and(|snapshot| {
                    snapshot.croppending
                        || (snapshot.capture.mode != LiveCaptureMode::Processing
                            && snapshot.capture.croprefusal.is_none())
                }))
    }

    /// Borrow connected training state when the request family has no pending command.
    fn available_training(&self) -> Option<&crate::generated::TrainingSnapshot> {
        if self.connection != ConnectionState::Connected || self.training_family_pending() {
            return None;
        }
        self.workflow.training.as_ref()
    }

    /// Require an available training snapshot with idle activity.
    fn idle_training(&self) -> Option<&crate::generated::TrainingSnapshot> {
        self.available_training()
            .filter(|snapshot| snapshot.activity == crate::generated::TrainingActivity::Idle)
    }

    /// Require idle training with settled settings and no provider cancellation.
    fn provider_inputs(&self) -> Option<&crate::generated::TrainingSnapshot> {
        self.idle_training().filter(|snapshot| {
            !snapshot.offers.cancellationrequested && !self.native_settings_unsettled()
        })
    }

    /// Allow refreshing offers when provider inputs are available.
    pub fn provider_query_available(&self) -> bool {
        self.provider_inputs().is_some()
    }

    /// Check whether the requested offer ID exists among selectable provider inputs.
    pub fn provider_select_available(
        &self,
        identity: &crate::generated::ProviderOfferIdentity,
    ) -> bool {
        self.provider_inputs().is_some_and(|snapshot| {
            snapshot
                .offers
                .offers
                .iter()
                .any(|offer| offer.offerid == identity.offerid)
        })
    }

    /// Allow clearing idle offers or cancelling a provider query before cancellation starts.
    pub fn provider_clear_available(&self) -> bool {
        self.available_training().is_some_and(|snapshot| {
            matches!(
                snapshot.activity,
                crate::generated::TrainingActivity::Idle
                    | crate::generated::TrainingActivity::ProviderQuery
            ) && !snapshot.offers.cancellationrequested
        })
    }

    /// Require a selected offer, settled provider inputs and a session that is neither running nor
    /// awaiting reconciliation.
    pub fn remote_start_available(&self) -> bool {
        self.provider_inputs().is_some_and(|snapshot| {
            snapshot.offers.selected.is_some()
                && snapshot.remote.phase != crate::generated::RemoteSessionPhase::Running
                && !snapshot.remote.reconciliationpending
        })
    }

    /// Require idle training and a running remote session free of reconciliation work.
    pub fn remote_stop_available(&self) -> bool {
        self.idle_training().is_some_and(|snapshot| {
            snapshot.remote.phase == crate::generated::RemoteSessionPhase::Running
                && !snapshot.remote.reconciliationpending
        })
    }

    /// Offer retry for an idle workflow with unresolved remote reconciliation.
    pub fn remote_retry_available(&self) -> bool {
        self.idle_training()
            .is_some_and(|snapshot| snapshot.remote.reconciliationpending)
    }

    /// Check that an active uncancelled picker matches its retained context.
    pub fn dialog_stop_available(&self) -> bool {
        let Some(context) = self.dialog_context.as_ref() else {
            return false;
        };
        self.file_dialog.as_ref().is_some_and(|snapshot| {
            snapshot.active && !snapshot.cancellationrequested && snapshot.target == context.target
        }) && !self.pending_conflict(ApplicationIntentEndpoint::FileDialogStop)
    }

    /// Require a loaded page in the current picker and no outstanding dialog command.
    pub fn dialog_browse_available(&self) -> bool {
        self.dialog_stop_available()
            && !self.has_system_pending(crate::generated::ApplicationSystem::FileDialog)
            && self
                .file_dialog
                .as_ref()
                .and_then(|s| s.page.as_ref())
                .is_some_and(|page| !page.loading)
    }

    /// Require a sized window, available source, settled settings and idle Explore service.
    pub fn explore_open_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && !self.native_settings_unsettled()
            && self.window_width != 0
            && self.window_height != 0
            && self
                .settings_snapshot
                .as_ref()
                .is_some_and(|settings| settings.exploresource.available)
            && self
                .explore
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| !snapshot.busy && !snapshot.cancellationrequested)
            && !self.has_explore_pending()
    }

    /// Require a settled preview, a nonempty class selection, an enabled annotation layer and
    /// automatic or explicit output.
    pub fn explore_export_available(&self) -> bool {
        use crate::generated::ExploreExportStatus;
        self.explore_mutation_available()
            && self.settings_snapshot.as_ref().is_some_and(|settings| {
                let output = &settings.settingsstate.workflows.explore.output;
                output.automatic || !output.directory.is_empty()
            })
            && !self.has_explore_pending()
            && !self.explore.desired_open
            && !self.explore.desired_reroll
            && self.explore.desired_filter.is_none()
            && self.explore.desired_overlay.is_none()
            && self.explore.snapshot.as_ref().is_some_and(|snapshot| {
                let overlay = &snapshot.overlay;
                !snapshot.busy
                    && !snapshot.renderpending
                    && !matches!(
                        snapshot.datasetexport.status,
                        ExploreExportStatus::Running | ExploreExportStatus::Cancelling
                    )
                    && !snapshot.dataset.classnames.is_empty()
                    && overlay
                        .classselection
                        .selected_count(snapshot.dataset.classnames.len())
                        > 0
                    && (overlay.showboxes || overlay.showmasks || overlay.showkeypoints)
            })
    }

    /// Allow one cancellation request for a running dataset export.
    pub fn explore_export_cancel_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && !self.has_pending(ApplicationIntentEndpoint::ExploreCancelExport)
            && self.explore.snapshot.as_ref().is_some_and(|snapshot| {
                snapshot.datasetexport.status == crate::generated::ExploreExportStatus::Running
            })
    }

    /// Require an uncancelled busy or ready dataset and no pending Explore operation.
    pub fn explore_stop_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.explore.snapshot.as_ref().is_some_and(|snapshot| {
                (snapshot.busy || snapshot.ready) && !snapshot.cancellationrequested
            })
            && !self.has_explore_pending()
    }

    /// Detect locally submitted stop or native cancellation in progress.
    pub(crate) fn explore_stopping(&self) -> bool {
        self.has_pending(ApplicationIntentEndpoint::ExploreStop)
            || self
                .explore
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.cancellationrequested)
    }

    /// Allow changes to a ready dataset when no filter update is awaiting settlement.
    pub fn explore_mutation_available(&self) -> bool {
        self.explore_filter_edit_available()
            && !self.has_pending(ApplicationIntentEndpoint::ExploreUpdateFilter)
    }

    /// Allow filter editing on a ready connected dataset outside stop, picker and settings
    /// mutations.
    pub fn explore_filter_edit_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && !self.explore_stopping()
            && self.dialog_context.is_none()
            && !self.any_pending(ApplicationIntentEndpoint::is_settings_mutation)
            && self
                .explore
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.ready && !snapshot.cancellationrequested)
    }

    /// Require a connected Explore snapshot with stable settings and no shutdown in progress.
    pub fn explore_augmentation_update_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && !self.explore_stopping()
            && !self.native_settings_unsettled()
            && self
                .explore
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| !snapshot.cancellationrequested)
    }

    /// Allow visible rows to replace queued rendering work under the normal mutation gate.
    pub fn explore_viewport_available(&self) -> bool {
        // Visible rows replace queued work while native rendering is active.
        self.explore_mutation_available()
    }

    /// Require idle native work and no pending Explore request before dispatch.
    pub(crate) fn explore_dispatch_available(&self) -> bool {
        self.explore_augmentation_update_available()
            && !self.has_explore_pending()
            && self
                .explore
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| !snapshot.busy)
    }

    /// Allow import when connected with settled settings and an installed annotation projection.
    pub fn annotation_import_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && !self.native_settings_unsettled()
            && self.annotation.snapshot.as_ref().is_some()
    }

    /// Additionally require a selected detail frame before opening it for annotation.
    pub fn annotation_open_available(&self) -> bool {
        self.annotation_import_available() && self.selected_detail_source().is_some()
    }

    /// Check upscale availability against the current viewer base frame.
    pub fn upscale_start_available(&self) -> bool {
        self.upscale_available_for(self.viewer_base_source().as_ref().map(|(source, _)| source))
    }

    /// Require a connection and a frame with a valid visual source.
    pub(crate) fn upscale_available_for(&self, source: Option<&VisualFrame>) -> bool {
        self.connection == ConnectionState::Connected
            && source.and_then(Self::valid_visual_source).is_some()
    }

    /// Require settled settings, an output directory and a ready revision with no pending save or
    /// load.
    pub fn annotation_save_available(&self) -> bool {
        !self.any_pending(|endpoint| {
            matches!(
                endpoint,
                ApplicationIntentEndpoint::AnnotationSave
                    | ApplicationIntentEndpoint::AnnotationLoad
            )
        }) && !self.annotation.save_active()
            && self.connection == ConnectionState::Connected
            && !self.native_settings_unsettled()
            && self.settings_snapshot.as_ref().is_some_and(|settings| {
                !settings
                    .settingsstate
                    .workflows
                    .annotate
                    .outputdir
                    .is_empty()
            })
            && self
                .annotation
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.ready && snapshot.ui.documentrevision != 0)
    }

    /// Allow editing a connected ready document with a nonzero logical document revision.
    pub fn annotation_edit_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self
                .annotation
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.ready && snapshot.ui.documentrevision != 0)
    }

    /// Enable cancellation for busy annotation work before the native cancellation request.
    pub fn annotation_stop_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self
                .annotation
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.busy && !snapshot.cancellationrequested)
    }

    /// Check whether the model system still owns an outstanding command.
    pub fn model_request_pending(&self) -> bool {
        self.has_system_pending(crate::generated::ApplicationSystem::Model)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view_model::test_support::*;

    #[test]
    fn saved_mutations_and_picker_exclude_only_their_required_edits() {
        use ApplicationIntentEndpoint::*;
        let mut model = bootstrapped();
        for (endpoint, unsettled, allow_edits) in [
            (SettingsSetup, false, true),
            (SettingsUpdate, true, true),
            (SettingsReset, true, false),
            (SettingsLiveProfile, true, false),
            (SettingsLiveSlot, true, false),
            (ExploreUpdateFilter, true, true),
            (ExploreUpdateOverlay, false, true),
        ] {
            let correlation = model.begin_intent(endpoint).unwrap();
            assert_eq!(model.native_settings_unsettled(), unsettled, "{endpoint:?}");
            assert_eq!(model.settings_edit_available(), allow_edits, "{endpoint:?}");
            model.abandon_intent(correlation);
        }
        let fact = crate::generated::FILE_DIALOGS
            .iter()
            .find(|fact| fact.workflows.contains(&FeatureId::Train))
            .unwrap();
        model.register_dialog(fact, FeatureId::Train).unwrap();
        assert!(model.native_settings_unsettled());
        assert!(!model.settings_edit_available());
    }

    #[test]
    fn live_start_dependencies_are_stricter_than_inventory_and_catalog_admission() {
        use crate::generated::{
            LiveSource, LiveVideoDevicesChanged, VideoDeviceAvailability, VideoDeviceFact,
            VideoDeviceInventory, VideoDeviceLink,
        };
        use ApplicationIntentEndpoint::*;
        let mut model = bootstrapped();
        let settings = model.settings_snapshot.as_mut().unwrap();
        let live = &mut settings.settingsstate.workflows.live;
        live.request.deviceid = settings.cudadevices[0].ordinal;
        live.videodevicepath = "/dev/video3".into();
        let device = VideoDeviceFact {
            path: live.videodevicepath.clone(),
            name: "Camera".into(),
            availability: VideoDeviceAvailability::Available,
            link: VideoDeviceLink {
                usbpath: "1-2".into(),
                speedmbps: None,
            },
        };
        model.live_video_devices = Some(LiveVideoDevicesChanged {
            revision: 1,
            refreshing: false,
            inventory: VideoDeviceInventory {
                devices: vec![device],
                error: String::new(),
                truncated: false,
            },
        });
        assert!(model.live_start_available(LiveSource::VideoDevice));
        let inventory = model.begin_intent(LiveRefreshVideoDevices).unwrap();
        assert!(!model.live_start_available(LiveSource::VideoDevice));
        assert!(model.live_start_available(LiveSource::Screen));
        assert!(model.live_start_available(LiveSource::Phone));
        let catalog = model.begin_intent(LiveReadCatalog).unwrap();
        assert!(model.live_edit_dispatch_available());
        for source in [
            LiveSource::VideoDevice,
            LiveSource::Screen,
            LiveSource::Phone,
        ] {
            assert!(!model.live_start_available(source));
        }
        model.live_snapshot = Some(screen_editing());
        let edit = model.begin_intent(LiveApplyCrop).unwrap();
        assert!(model.live_cancel_available());
        let cancel = model.begin_intent(LiveCancelCropEdit).unwrap();
        assert!(!model.live_cancel_available());
        assert!(!model.live_edit_dispatch_available());
        for (correlation, endpoint) in [
            (inventory, LiveRefreshVideoDevices),
            (catalog, LiveReadCatalog),
            (edit, LiveApplyCrop),
            (cancel, LiveCancelCropEdit),
        ] {
            assert_eq!(model.pending_intent(correlation), Some(endpoint));
        }
    }

    #[test]
    fn waiting_phone_guards_reconnect_slots_until_capture_stops() {
        use crate::generated::{LiveCaptureMode, LiveSource};

        let mut model = bootstrapped();
        let state = model.live_snapshot.as_mut().unwrap();
        state.running = true;
        state.capture.source = LiveSource::Phone;
        state.capture.mode = LiveCaptureMode::WaitingForSource;
        state.capture.protectedslots[2] = true;
        assert!(state.capture.routes.is_empty() && state.capture.defaultroutes.is_empty());
        assert!(!model.settings_reset_available());
        model.live_snapshot.as_mut().unwrap().capture.protectedslots[2] = false;
        assert!(model.settings_reset_available());
        let state = model.live_snapshot.as_mut().unwrap();
        state.capture.protectedslots[2] = true;
        state.running = false;
        assert!(model.settings_reset_available());
    }

    #[test]
    fn crop_route_codecs_bound_each_class_name_and_the_number_of_classes() {
        use crate::application_codec::{FromApplicationValue, IntoApplicationValue};
        use crate::generated::{LiveCropRoute, REFLECTED_FIELD_FACTS};

        let field = REFLECTED_FIELD_FACTS
            .iter()
            .find(|f| f.owner == "LiveCropRoute" && f.name == "classes")
            .unwrap();
        let check = |route: &LiveCropRoute, accepted| {
            let named =
                LiveCropRoute::from_application_value(route.clone().into_application_value());
            let positional = LiveCropRoute::from_application_transport_value(
                route.clone().into_application_transport_value(),
            );
            for result in [named, positional] {
                if accepted {
                    assert_eq!(result.as_ref().unwrap(), route);
                } else {
                    assert!(result.is_err());
                }
            }
        };
        let mut route = LiveCropRoute {
            slot: 1,
            classes: vec!["a".into(); field.max_items],
        };
        route.classes[0] = "é".repeat(field.max_bytes / 2) + &"x".repeat(field.max_bytes % 2);
        check(&route, true);
        route.classes[0].push('!');
        check(&route, false);
        route.classes[0].pop();
        route.classes.push("z".into());
        check(&route, false);
    }

    #[test]
    fn generated_crop_refusal_preserves_absence_and_the_reason_byte_limit() {
        use crate::application_codec::{
            FromApplicationValue, IntoApplicationValue, Value, object, take_field,
        };
        use crate::generated::LiveCaptureFacts;

        let mut capture = screen_editing().capture;
        let mut fields = object(capture.clone().into_application_value()).unwrap();
        assert_eq!(
            take_field(&mut fields, "crop_refusal").unwrap(),
            Value::Null
        );
        assert_eq!(
            LiveCaptureFacts::from_application_value(Value::Object(fields)).unwrap(),
            capture
        );
        for reason in [None, Some(String::new()), Some("é".repeat(128))] {
            capture.croprefusal = reason;
            let wire = capture.clone().into_application_transport_value();
            assert_eq!(
                LiveCaptureFacts::from_application_transport_value(wire).unwrap(),
                capture
            );
        }
        capture.croprefusal.as_mut().unwrap().push('!');
        assert!(
            LiveCaptureFacts::from_application_value(capture.into_application_value()).is_err()
        );
    }

    #[test]
    fn refused_crop_can_withdraw_a_pending_correction_but_cannot_resume_or_undo() {
        use crate::generated::LiveCaptureMode;

        let mut model = bootstrapped();
        let mut state = screen_editing();
        model.live_snapshot = Some(state.clone());
        assert!(model.live_cancel_available());
        state.capture.croprefusal = Some(String::new());
        state.capture.fullsource = true;
        state.capture.regions.clear();
        model.live_snapshot = Some(state.clone());
        assert!(!model.live_cancel_available());
        state.croppending = true;
        model.live_snapshot = Some(state.clone());
        assert!(model.live_cancel_available());
        state.croppending = false;
        state.capture.mode = LiveCaptureMode::Processing;
        state.capture.previouscrop = Some(state.capture.defaultcrop.clone());
        model.live_snapshot = Some(state.clone());
        assert!(!model.live_undo_available());
        state.capture.croprefusal = None;
        model.live_snapshot = Some(state);
        assert!(model.live_undo_available());
    }

    #[test]
    fn explore_export_requires_committed_classes_and_types_and_remains_independent_of_browsing() {
        use crate::generated::{ClassName, ExploreClassSelectionMode, ExploreExportStatus};
        let mut model = bootstrapped();
        let snapshot = model.explore.snapshot.as_mut().unwrap();
        snapshot.ready = true;
        assert!(snapshot.dataset.classnames.is_empty());
        assert!(!model.explore_export_available());
        let snapshot = model.explore.snapshot.as_mut().unwrap();
        snapshot.dataset.classnames.push(ClassName {
            value: "pose".into(),
        });
        for flags in 0..8 {
            let overlay = &mut model.explore.snapshot.as_mut().unwrap().overlay;
            overlay.showboxes = flags & 1 != 0;
            overlay.showmasks = flags & 2 != 0;
            overlay.showkeypoints = flags & 4 != 0;
            overlay.showlabels = true;
            assert_eq!(model.explore_export_available(), flags != 0);
        }
        model
            .explore
            .snapshot
            .as_mut()
            .unwrap()
            .overlay
            .classselection
            .mode = ExploreClassSelectionMode::None;
        assert!(!model.explore_export_available());
        let selection = &mut model
            .explore
            .snapshot
            .as_mut()
            .unwrap()
            .overlay
            .classselection;
        selection.mode = ExploreClassSelectionMode::Subset;
        selection.classes.push(0);
        assert!(model.explore_export_available());
        let selection = &mut model
            .explore
            .snapshot
            .as_mut()
            .unwrap()
            .overlay
            .classselection;
        selection.mode = ExploreClassSelectionMode::All;
        selection.classes.clear();
        model.explore.desired_overlay =
            Some(model.explore.snapshot.as_ref().unwrap().overlay.clone());
        assert!(!model.explore_export_available());
        model.explore.desired_overlay = None;
        model
            .explore
            .snapshot
            .as_mut()
            .unwrap()
            .datasetexport
            .status = ExploreExportStatus::Running;
        assert!(!model.explore_export_available());
        assert!(model.explore_export_cancel_available());
        assert!(model.explore_mutation_available());
        model
            .explore
            .snapshot
            .as_mut()
            .unwrap()
            .datasetexport
            .status = ExploreExportStatus::Cancelling;
        assert!(!model.explore_export_cancel_available());
    }

    #[test]
    fn explicit_preparation_keeps_stop_visible_but_cancelled_preparation_cannot_repeat() {
        use crate::view_model::StartPreparation;
        let mut model = bootstrapped();
        for preparation in [
            StartPreparation::Waiting,
            StartPreparation::ResumeQueued,
            StartPreparation::Restoring {
                prior_revision: 1,
                correlation: 1,
                cancelled: false,
            },
            StartPreparation::Restored { prior_revision: 1 },
            StartPreparation::Selecting {
                correlation: 1,
                cancelled: false,
            },
            StartPreparation::Active {
                generation: 1,
                cancelled: false,
            },
            StartPreparation::Stopping {
                generation: 1,
                correlation: 1,
            },
        ] {
            let mut launch = crate::view_model::test_support::pending_start(
                &model.settings_snapshot.as_ref().unwrap().settingsstate,
                FeatureId::Train,
            );
            launch.preparation = preparation;
            model.workflow.pending_start = Some(launch);
            assert!(model.primary_action_active(FeatureId::Train));
            assert_eq!(
                model.compute_stop_available(FeatureId::Train),
                !preparation.cancelled()
            );
            assert!(!model.primary_action_active(FeatureId::Validate));
            model.workflow.cancel_start();
            assert!(!model.compute_stop_available(FeatureId::Train));
            assert_eq!(
                model.primary_action_active(FeatureId::Train),
                model.workflow.pending_start.is_some()
            );
        }
        model.workflow.pending_start = None;
        model.workflow.train_continuation.refresh_requested = true;
        assert!(!model.primary_action_active(FeatureId::Train));
    }

    #[test]
    fn native_activity_survives_cancellation_requested_and_ends_on_each_terminal() {
        for page in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
        ] {
            for outcome in [
                ComputeOperationOutcome::Succeeded,
                ComputeOperationOutcome::Failed,
                ComputeOperationOutcome::Cancelled,
            ] {
                let mut model = bootstrapped();
                let operation = |model: &mut ApplicationModel, active, outcome| {
                    let operation = match page {
                        FeatureId::Train => &mut model.workflow.training.as_mut().unwrap().local,
                        FeatureId::Validate => {
                            &mut model.workflow.validation.as_mut().unwrap().operation
                        }
                        FeatureId::Predict => {
                            &mut model.predict_snapshot.as_mut().unwrap().operation
                        }
                        FeatureId::Export => model.workflow.export.as_mut().unwrap(),
                        _ => unreachable!(),
                    };
                    operation.active = active;
                    operation.terminal.outcome = outcome;
                };
                operation(&mut model, true, ComputeOperationOutcome::Running);
                assert!(model.primary_action_active(page));
                operation(
                    &mut model,
                    true,
                    ComputeOperationOutcome::CancellationRequested,
                );
                assert!(model.primary_action_active(page));
                assert!(!model.compute_stop_available(page));
                operation(&mut model, false, outcome);
                assert!(!model.primary_action_active(page));
            }
        }
        let mut model = bootstrapped();
        model.live_snapshot.as_mut().unwrap().running = true;
        model.live_snapshot.as_mut().unwrap().cancellationrequested = true;
        assert!(model.primary_action_active(FeatureId::Live));
        assert!(!model.live_stop_available());
        model.live_snapshot.as_mut().unwrap().running = false;
        model.live_snapshot.as_mut().unwrap().cancellationrequested = false;
        assert!(!model.primary_action_active(FeatureId::Live));
    }

    #[test]
    fn primary_activity_excludes_navigation_and_capability_work_and_retains_stop_settlement() {
        let mut model = bootstrapped();
        for endpoint in [
            ApplicationIntentEndpoint::ValidationSelectSample,
            ApplicationIntentEndpoint::ValidationSetOverlays,
            ApplicationIntentEndpoint::TrainingInspectCheckpoint,
            ApplicationIntentEndpoint::PredictInspect,
        ] {
            let pending = model.begin_intent(endpoint).unwrap();
            assert!(!model.primary_action_active(FeatureId::Predict));
            assert!(!model.primary_action_active(FeatureId::Validate));
            assert!(!model.primary_action_active(FeatureId::Train));
            model.abandon_intent(pending);
        }
        let resume = model
            .begin_intent(ApplicationIntentEndpoint::TrainingResume)
            .unwrap();
        assert!(model.primary_action_active(FeatureId::Train));
        assert!(!model.compute_stop_available(FeatureId::Train));
        assert!(model.execution_start_pending(FeatureId::Train));
        model.abandon_intent(resume);
        assert!(!model.execution_start_pending(FeatureId::Train));
        for (page, start, stop) in [
            (
                FeatureId::Train,
                ApplicationIntentEndpoint::TrainingStart,
                ApplicationIntentEndpoint::TrainingStop,
            ),
            (
                FeatureId::Validate,
                ApplicationIntentEndpoint::ValidationStart,
                ApplicationIntentEndpoint::ValidationStop,
            ),
            (
                FeatureId::Predict,
                ApplicationIntentEndpoint::PredictStart,
                ApplicationIntentEndpoint::PredictStop,
            ),
            (
                FeatureId::Export,
                ApplicationIntentEndpoint::ExportSystemStart,
                ApplicationIntentEndpoint::ExportSystemStop,
            ),
            (
                FeatureId::Live,
                ApplicationIntentEndpoint::LiveStart,
                ApplicationIntentEndpoint::LiveStop,
            ),
        ] {
            for endpoint in [start, stop] {
                let pending = model.begin_intent(endpoint).unwrap();
                assert_eq!(
                    model.execution_start_pending(page),
                    page != FeatureId::Live && endpoint == start
                );
                assert!(model.primary_action_active(page));
                assert!(!model.compute_stop_available(page));
                model.connection = ConnectionState::Reconnecting;
                assert!(!model.primary_action_active(page));
                model.connection = ConnectionState::Connected;
                model.abandon_intent(pending);
                assert!(!model.primary_action_active(page));
            }
        }
    }

    #[test]
    fn execution_submission_retains_training_capability_guards_and_native_activity() {
        let mut model = bootstrapped();
        for endpoint in [
            ApplicationIntentEndpoint::TrainingInspectCheckpoint,
            ApplicationIntentEndpoint::TrainingPrepareResume,
            ApplicationIntentEndpoint::TrainingResume,
            ApplicationIntentEndpoint::TrainingQuery,
            ApplicationIntentEndpoint::TrainingOpenRun,
            ApplicationIntentEndpoint::TrainingHistory,
        ] {
            let correlation = model.begin_intent(endpoint).unwrap();
            assert!(!model.execution_edit_submission_available(FeatureId::Train));
            assert!(model.current_native_operation(FeatureId::Train).is_none());
            assert!(model.execution_edit_submission_available(FeatureId::Validate));
            model.abandon_intent(correlation);
        }
        for activity in [
            crate::generated::TrainingActivity::ProviderQuery,
            crate::generated::TrainingActivity::Remote,
        ] {
            model.workflow.training.as_mut().unwrap().activity = activity;
            assert!(!model.execution_edit_submission_available(FeatureId::Train));
            assert!(!model.primary_action_active(FeatureId::Train));
        }
        model.workflow.training.as_mut().unwrap().activity =
            crate::generated::TrainingActivity::Idle;
        assert!(model.execution_edit_submission_available(FeatureId::Train));
        for (feature, start, stop) in [
            (
                FeatureId::Validate,
                ApplicationIntentEndpoint::ValidationStart,
                ApplicationIntentEndpoint::ValidationStop,
            ),
            (
                FeatureId::Predict,
                ApplicationIntentEndpoint::PredictStart,
                ApplicationIntentEndpoint::PredictStop,
            ),
        ] {
            for endpoint in [start, stop] {
                let correlation = model.begin_intent(endpoint).unwrap();
                assert!(!model.execution_edit_submission_available(feature));
                assert!(model.current_native_operation(feature).is_none());
                model.abandon_intent(correlation);
            }
            let operation = match feature {
                FeatureId::Validate => &mut model.workflow.validation.as_mut().unwrap().operation,
                FeatureId::Predict => &mut model.predict_snapshot.as_mut().unwrap().operation,
                _ => unreachable!(),
            };
            operation.active = true;
            operation.terminal.outcome = ComputeOperationOutcome::CancellationRequested;
            assert!(!model.execution_edit_submission_available(feature));
            assert!(model.current_native_operation(feature).is_some());
        }
    }

    #[test]
    fn validation_navigation_shares_connection_settings_and_system_admission() {
        let mut model = bootstrapped();
        assert!(model.validation_navigation_available());
        for endpoint in [
            ApplicationIntentEndpoint::ValidationStart,
            ApplicationIntentEndpoint::ValidationStop,
            ApplicationIntentEndpoint::ValidationSetOverlays,
            ApplicationIntentEndpoint::ValidationSelectSample,
            ApplicationIntentEndpoint::ValidationCloseDetail,
            ApplicationIntentEndpoint::SettingsReset,
        ] {
            let pending = model.begin_intent(endpoint).unwrap();
            assert!(!model.validation_navigation_available());
            model.abandon_intent(pending);
            assert!(model.validation_navigation_available());
        }
        model.connection = ConnectionState::Reconnecting;
        assert!(!model.validation_navigation_available());
        model.connection = ConnectionState::Connected;
        model.settings_snapshot = None;
        assert!(!model.validation_navigation_available());
    }

    #[test]
    fn video_controls_wait_for_the_reply_after_an_earlier_state_event() {
        let mut model = bootstrapped();
        let mut snapshot = model.predict_snapshot.clone().unwrap();
        snapshot.revision += 1;
        snapshot.operation.generationfrontier += 1;
        snapshot.operation.terminal.generation = snapshot.operation.generationfrontier;
        snapshot.operation.active = true;
        snapshot.operation.terminal.outcome = ComputeOperationOutcome::Running;
        snapshot.video = true;
        model.reduce_event(ApplicationEvent::PredictPredictChanged(
            crate::generated::PredictChanged {
                snapshot: snapshot.clone(),
            },
        ));
        assert!(model.predict_pause_available());
        assert!(model.compute_stop_available(FeatureId::Predict));
        let pending = model
            .begin_intent(ApplicationIntentEndpoint::PredictPause)
            .unwrap();
        snapshot.revision += 1;
        snapshot.paused = true;
        model.reduce_event(ApplicationEvent::PredictPredictChanged(
            crate::generated::PredictChanged {
                snapshot: snapshot.clone(),
            },
        ));
        assert!(!model.predict_pause_available());
        assert!(!model.compute_stop_available(FeatureId::Predict));
        let mut terminal = snapshot.operation.clone();
        terminal.active = false;
        assert!(!model.compute_start_available_for(Some(&terminal), FeatureId::Predict));
        model.reduce_reply(pending, Ok(ApplicationReply::PredictPause(snapshot)));
        assert!(model.predict_pause_available());
        assert!(model.compute_stop_available(FeatureId::Predict));
        assert!(model.compute_start_available_for(Some(&terminal), FeatureId::Predict));
        model
            .predict_snapshot
            .as_mut()
            .unwrap()
            .operation
            .terminal
            .outcome = ComputeOperationOutcome::CancellationRequested;
        assert!(!model.predict_pause_available());
        model.connection = ConnectionState::Reconnecting;
        assert!(!model.predict_pause_available());
    }
    #[test]
    fn installed_cancellation_facts_close_stop_admission() {
        let mut model = bootstrapped();
        let start = model
            .begin_intent(ApplicationIntentEndpoint::ValidationStart)
            .unwrap();
        let mut validation = model.workflow.validation.clone().unwrap();
        validation.operation.generationfrontier += 1;
        validation.operation.active = true;
        validation.operation.terminal.generation = validation.operation.generationfrontier;
        validation.operation.terminal.outcome = ComputeOperationOutcome::Running;
        model.reduce_reply(
            start,
            Ok(ApplicationReply::ValidationStart(validation.clone())),
        );
        assert!(model.compute_stop_available(FeatureId::Validate));
        let stop = model
            .begin_intent(ApplicationIntentEndpoint::ValidationStop)
            .unwrap();
        validation.operation.terminal.outcome = ComputeOperationOutcome::CancellationRequested;
        model.reduce_reply(stop, Ok(ApplicationReply::ValidationStop(validation)));
        assert!(!model.compute_stop_available(FeatureId::Validate));
    }

    #[test]
    fn settings_settlement_gates_provider_and_remote_start_but_not_terminal_controls() {
        let mut model = bootstrapped();
        let training = model.workflow.training.as_mut().unwrap();
        training.activity = crate::generated::TrainingActivity::Idle;
        training.offers.selected = Some(crate::generated::ProviderOfferIdentity { offerid: 17 });
        training.remote.phase = crate::generated::RemoteSessionPhase::Stopped;
        training.remote.reconciliationpending = false;
        assert!(model.provider_query_available());
        assert!(model.remote_start_available());
        let settings = model
            .begin_intent(ApplicationIntentEndpoint::SettingsUpdate)
            .unwrap();
        assert!(!model.provider_query_available());
        assert!(!model.remote_start_available());
        model.workflow.training.as_mut().unwrap().remote.phase =
            crate::generated::RemoteSessionPhase::Running;
        assert!(model.remote_stop_available());
        model.workflow.training.as_mut().unwrap().remote.phase =
            crate::generated::RemoteSessionPhase::Stopped;
        model
            .workflow
            .training
            .as_mut()
            .unwrap()
            .remote
            .reconciliationpending = true;
        assert!(model.remote_retry_available());
        model.abandon_intent(settings);
    }

    #[test]
    fn explore_stop_closes_ready_gallery_and_detail_and_cancels_opening() {
        let mut model = bootstrapped();
        for mode in [
            crate::generated::ExploreMode::Gallery,
            crate::generated::ExploreMode::Detail,
        ] {
            for (busy, ready) in [(true, false), (false, true), (true, true), (false, false)] {
                let snapshot = model.explore.snapshot.as_mut().unwrap();
                snapshot.mode = mode;
                snapshot.busy = busy;
                snapshot.ready = ready;
                snapshot.cancellationrequested = false;
                assert_eq!(model.explore_stop_available(), busy || ready);
                model
                    .explore
                    .snapshot
                    .as_mut()
                    .unwrap()
                    .cancellationrequested = true;
                assert!(!model.explore_stop_available());
                assert!(!model.explore_mutation_available());
            }
        }
    }

    #[test]
    fn augmentation_toggle_is_admitted_without_a_dataset_but_other_mutations_are_not() {
        let mut model = bootstrapped();
        let snapshot = model.explore.snapshot.as_mut().unwrap();
        snapshot.ready = false;
        snapshot.busy = false;
        snapshot.cancellationrequested = false;
        assert!(model.explore_augmentation_update_available());
        assert!(!model.explore_mutation_available());

        let pending = model
            .begin_intent(ApplicationIntentEndpoint::ExploreUpdateAugmentation)
            .unwrap();
        assert!(model.explore_augmentation_update_available());
        assert!(!model.explore_mutation_available());
        model.abandon_intent(pending);

        model.explore.snapshot.as_mut().unwrap().busy = true;
        assert!(model.explore_augmentation_update_available());
    }
}
