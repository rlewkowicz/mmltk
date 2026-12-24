use super::model_selection::model_settings_projection;
use super::*;

impl ApplicationModel {
    pub fn validation_navigation_available(&self) -> bool {
        self.settings_edit_available()
            && !self.has_system_pending(crate::generated::ApplicationSystem::Validation)
    }

    pub fn native_settings_unsettled(&self) -> bool {
        self.has_pending(ApplicationIntentEndpoint::ExploreUpdateFilter)
            || self.native_settings_update_pending()
    }

    fn native_settings_update_pending(&self) -> bool {
        self.has_pending(ApplicationIntentEndpoint::SettingsUpdate)
            || self.has_pending(ApplicationIntentEndpoint::SettingsReset)
            || self.has_pending(ApplicationIntentEndpoint::SettingsLiveProfile)
            || self.dialog_context.is_some()
    }

    pub fn settings_edit_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.settings_snapshot.is_some()
            && self.dialog_context.is_none()
            && !self.has_pending(ApplicationIntentEndpoint::SettingsReset)
            && !self.has_pending(ApplicationIntentEndpoint::SettingsLiveProfile)
    }

    pub fn workflow_settings_edit_available(&self, feature: FeatureId) -> bool {
        self.settings_edit_available()
            && (feature == FeatureId::Live || !self.primary_action_active(feature))
    }

    pub(crate) fn model_edit_available(&self, workflow: FeatureId) -> bool {
        if workflow == FeatureId::Export {
            self.settings_edit_available()
        } else {
            self.workflow_settings_edit_available(workflow)
        }
    }

    pub fn settings_reset_available(&self) -> bool {
        self.settings_edit_available() && !self.native_settings_unsettled()
    }

    pub fn file_dialog_open_available(&self, fact: &FileDialogFact, feature: FeatureId) -> bool {
        self.connection == ConnectionState::Connected
            && fact.stable_field_id != 0
            && crate::generated::FILE_DIALOGS
                .iter()
                .any(|candidate| std::ptr::eq(candidate, fact))
            && fact.workflows.contains(&feature)
            && self.dialog_context.is_none()
            && !self.native_settings_unsettled()
            && self
                .file_dialog
                .as_ref()
                .is_some_and(|snapshot| !snapshot.active)
            && !self.has_system_pending(crate::generated::ApplicationSystem::FileDialog)
    }

    pub(crate) fn training_family_pending(&self) -> bool {
        self.has_system_pending(crate::generated::ApplicationSystem::Training)
    }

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
        model_settings_projection(settings, page).is_some_and(|effective| effective.can_prepare())
    }

    pub fn model_stop_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.model_snapshot.as_ref().is_some_and(|state| {
                state.active
                    && state.terminal.outcome != ModelSelectionOutcome::CancellationRequested
            })
            && !self.model_request_pending()
    }

    pub fn dataset_compile_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.settings_snapshot.is_some()
            && self
                .workflow
                .dataset
                .as_ref()
                .is_some_and(|state| !state.active)
            && !self.native_settings_unsettled()
            && !self.has_pending(ApplicationIntentEndpoint::DatasetCompile)
            && !self.has_pending(ApplicationIntentEndpoint::DatasetStop)
    }

    pub fn dataset_stop_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.workflow.dataset.as_ref().is_some_and(|snapshot| {
                snapshot.active
                    && snapshot.terminal.outcome
                        != crate::generated::ArtifactTerminalOutcome::CancellationRequested
            })
            && !self.has_pending(ApplicationIntentEndpoint::DatasetCompile)
            && !self.has_pending(ApplicationIntentEndpoint::DatasetStop)
    }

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
                if self
                    .workflow
                    .output
                    .saved()
                    .is_some_and(|saved| !saved.continuation_selected)
                {
                    return false;
                }
                let continuation = &self.workflow.train_continuation;
                let inspected = settings.workflows.train.modelsource
                    != crate::generated::ModelSelectionSource::Custom
                    || (continuation.matches(&settings.workflows.train)
                        && continuation.checkpoint().is_some());
                inspected
                    && self.workflow.training.as_ref().is_some_and(|snapshot| {
                        snapshot.activity == crate::generated::TrainingActivity::Idle
                    })
                    && (!self.training_family_pending()
                        || self.has_pending(ApplicationIntentEndpoint::TrainingOpenRun)
                        || self.has_pending(ApplicationIntentEndpoint::TrainingHistory))
            }
            FeatureId::Validate => self.compute_start_available_for(
                self.workflow
                    .validation
                    .as_ref()
                    .map(|snapshot| &snapshot.operation),
                ApplicationIntentEndpoint::ValidationStart,
            ),
            FeatureId::Predict => {
                !self
                    .predict_snapshot
                    .as_ref()
                    .is_some_and(|snapshot| snapshot.inspection.active)
                    && self.compute_start_available_for(
                        self.predict_snapshot
                            .as_ref()
                            .map(|snapshot| &snapshot.operation),
                        ApplicationIntentEndpoint::PredictStart,
                    )
            }
            FeatureId::Export => self.compute_start_available_for(
                self.workflow.export.as_ref(),
                ApplicationIntentEndpoint::ExportSystemStart,
            ),
            FeatureId::Live | FeatureId::Annotate | FeatureId::Explore => false,
        }
    }

    pub(super) fn compute_start_available_for(
        &self,
        snapshot: Option<&ComputeUiState>,
        start: ApplicationIntentEndpoint,
    ) -> bool {
        snapshot.is_some_and(|value| !value.active)
            && !self.has_system_pending(crate::generated::application_intent_system(start))
    }

    /// Native activity is independent of preparation and submitted intent settlement.
    pub fn current_native_operation(&self, page: FeatureId) -> Option<&ComputeUiState> {
        if self.connection != ConnectionState::Connected {
            return None;
        }
        let operation = match page {
            FeatureId::Train => &self.workflow.training.as_ref()?.local,
            FeatureId::Validate => &self.workflow.validation.as_ref()?.operation,
            FeatureId::Predict => &self.predict_snapshot.as_ref()?.operation,
            FeatureId::Export => self.workflow.export.as_ref()?,
            _ => return None,
        };
        operation.active.then_some(operation)
    }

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

    pub fn execution_edit_submission_available(&self, page: FeatureId) -> bool {
        let (start, stop) = match page {
            FeatureId::Train => {
                return !self.training_family_pending()
                    && self.workflow.training.as_ref().is_some_and(|state| {
                        state.activity == crate::generated::TrainingActivity::Idle
                            && !state.local.active
                    });
            }
            FeatureId::Validate => (
                ApplicationIntentEndpoint::ValidationStart,
                ApplicationIntentEndpoint::ValidationStop,
            ),
            FeatureId::Predict => (
                ApplicationIntentEndpoint::PredictStart,
                ApplicationIntentEndpoint::PredictStop,
            ),
            _ => return false,
        };
        self.current_native_operation(page).is_none()
            && !self.has_pending(start)
            && !self.has_pending(stop)
    }

    /// Preparation and accepted execution both own the primary Stop presentation.
    pub fn primary_action_active(&self, page: FeatureId) -> bool {
        if self.connection != ConnectionState::Connected {
            return false;
        }
        if self
            .workflow
            .pending_start
            .as_ref()
            .is_some_and(|pending| pending.feature == page)
        {
            return true;
        }
        let (active, start, stop) = match page {
            FeatureId::Train => (
                self.workflow
                    .training
                    .as_ref()
                    .is_some_and(|state| state.local.active)
                    || self.has_pending(ApplicationIntentEndpoint::TrainingResume),
                ApplicationIntentEndpoint::TrainingStart,
                ApplicationIntentEndpoint::TrainingStop,
            ),
            FeatureId::Validate => (
                self.workflow
                    .validation
                    .as_ref()
                    .is_some_and(|state| state.operation.active),
                ApplicationIntentEndpoint::ValidationStart,
                ApplicationIntentEndpoint::ValidationStop,
            ),
            FeatureId::Predict => (
                self.predict_snapshot
                    .as_ref()
                    .is_some_and(|state| state.operation.active),
                ApplicationIntentEndpoint::PredictStart,
                ApplicationIntentEndpoint::PredictStop,
            ),
            FeatureId::Export => (
                self.workflow
                    .export
                    .as_ref()
                    .is_some_and(|state| state.active),
                ApplicationIntentEndpoint::ExportSystemStart,
                ApplicationIntentEndpoint::ExportSystemStop,
            ),
            FeatureId::Live => (
                self.live_snapshot
                    .as_ref()
                    .is_some_and(|state| state.running || state.cancellationrequested),
                ApplicationIntentEndpoint::LiveStart,
                ApplicationIntentEndpoint::LiveStop,
            ),
            FeatureId::Annotate => {
                return self.has_pending(ApplicationIntentEndpoint::AnnotationSave)
                    || self.annotation.save_active();
            }
            FeatureId::Explore => return false,
        };
        active || self.has_pending(start) || self.has_pending(stop)
    }

    pub fn compute_stop_available(&self, page: FeatureId) -> bool {
        if self
            .workflow
            .pending_start
            .as_ref()
            .is_some_and(|pending| pending.feature == page)
        {
            return self.connection == ConnectionState::Connected
                && self
                    .workflow
                    .pending_start
                    .as_ref()
                    .is_some_and(|pending| !pending.preparation.cancelled());
        }
        let (snapshot, stop) = match page {
            FeatureId::Validate => (
                self.workflow
                    .validation
                    .as_ref()
                    .map(|snapshot| &snapshot.operation),
                ApplicationIntentEndpoint::ValidationStop,
            ),
            FeatureId::Predict => (
                self.predict_snapshot
                    .as_ref()
                    .map(|snapshot| &snapshot.operation),
                ApplicationIntentEndpoint::PredictStop,
            ),
            FeatureId::Export => (
                self.workflow.export.as_ref(),
                ApplicationIntentEndpoint::ExportSystemStop,
            ),
            _ => return false,
        };
        self.connection == ConnectionState::Connected
            && snapshot.is_some_and(|value| {
                value.active
                    && value.terminal.outcome != ComputeOperationOutcome::CancellationRequested
            })
            && !self.has_system_pending(crate::generated::application_intent_system(stop))
    }

    pub fn predict_pause_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.predict_snapshot.as_ref().is_some_and(|snapshot| {
                snapshot.video
                    && snapshot.operation.active
                    && snapshot.operation.terminal.outcome
                        != ComputeOperationOutcome::CancellationRequested
            })
            && !self.has_system_pending(crate::generated::ApplicationSystem::Predict)
    }

    pub fn training_stop_available(&self) -> bool {
        if self
            .workflow
            .pending_start
            .as_ref()
            .is_some_and(|pending| pending.feature == FeatureId::Train)
        {
            return self.connection == ConnectionState::Connected
                && self
                    .workflow
                    .pending_start
                    .as_ref()
                    .is_some_and(|pending| !pending.preparation.cancelled());
        }
        self.connection == ConnectionState::Connected
            && self.workflow.training.as_ref().is_some_and(|snapshot| {
                snapshot.activity == crate::generated::TrainingActivity::Local
                    && snapshot.local.terminal.outcome
                        != ComputeOperationOutcome::CancellationRequested
            })
            && !self.has_pending(ApplicationIntentEndpoint::TrainingStart)
            && !self.has_pending(ApplicationIntentEndpoint::TrainingResume)
            && !self.has_pending(ApplicationIntentEndpoint::TrainingStop)
    }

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

    pub(crate) fn live_edit_dispatch_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.pending.values().all(|pending| {
                use ApplicationIntentEndpoint::{LiveReadCatalog, LiveRefreshVideoDevices};
                crate::generated::application_intent_system(pending.endpoint)
                    != crate::generated::ApplicationSystem::Live
                    || matches!(pending.endpoint, LiveReadCatalog | LiveRefreshVideoDevices)
            })
    }

    pub fn live_start_available(&self, source: crate::generated::LiveSource) -> bool {
        self.connection == ConnectionState::Connected
            && self.settings_snapshot.as_ref().is_some_and(|installed| {
                let live = &installed.settingsstate.workflows.live;
                installed
                    .cudadevices
                    .iter()
                    .any(|gpu| gpu.ordinal == live.request.deviceid)
                    && (source == crate::generated::LiveSource::Screen
                        || self.live_video_available(&live.videodevicepath))
            })
            && !self.native_settings_unsettled()
            && self
                .live_snapshot
                .as_ref()
                .is_some_and(|snapshot| !snapshot.running && !snapshot.cancellationrequested)
            && !self.pending.values().any(|pending| {
                crate::generated::application_intent_system(pending.endpoint)
                    == crate::generated::ApplicationSystem::Live
                    && (pending.endpoint != ApplicationIntentEndpoint::LiveRefreshVideoDevices
                        || source == crate::generated::LiveSource::VideoDevice)
            })
    }

    pub fn live_stop_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.live_snapshot.as_ref().is_some_and(|snapshot| {
                !snapshot.cancellationrequested
                    && (snapshot.running || self.has_pending(ApplicationIntentEndpoint::LiveStart))
            })
            && !self.has_pending(ApplicationIntentEndpoint::LiveStop)
    }

    pub(crate) fn live_crop_changing(&self) -> bool {
        self.live_snapshot
            .as_ref()
            .is_some_and(|snapshot| snapshot.croppending)
            || [
                ApplicationIntentEndpoint::LiveBeginCropEdit,
                ApplicationIntentEndpoint::LiveApplyCrop,
                ApplicationIntentEndpoint::LiveUndoCrop,
                ApplicationIntentEndpoint::LiveCancelCropEdit,
            ]
            .into_iter()
            .any(|endpoint| self.has_pending(endpoint))
    }

    pub(crate) fn live_crop_available(&self, mode: crate::generated::LiveCaptureMode) -> bool {
        self.live_stop_available()
            && !self.has_pending(ApplicationIntentEndpoint::LiveStart)
            && !self.live_crop_changing()
            && self
                .live_snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.running && snapshot.capture.mode == mode)
    }

    pub(crate) fn live_undo_available(&self) -> bool {
        self.live_crop_available(crate::generated::LiveCaptureMode::Processing)
            && self.live_snapshot.as_ref().is_some_and(|state| {
                state.capture.croprefusal.is_none() && state.capture.previouscrop.is_some()
            })
    }

    pub(crate) fn live_cancel_available(&self) -> bool {
        use crate::generated::LiveCaptureMode;
        self.live_stop_available()
            && !self.has_pending(ApplicationIntentEndpoint::LiveCancelCropEdit)
            && !self.workflow.cancelling_live_crop
            && (self.has_pending(ApplicationIntentEndpoint::LiveStart)
                || self.live_snapshot.as_ref().is_some_and(|snapshot| {
                    snapshot.running
                        && (self.live_crop_changing()
                            || (snapshot.capture.mode != LiveCaptureMode::Processing
                                && snapshot.capture.croprefusal.is_none()))
                }))
    }

    pub fn provider_query_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && !self.native_settings_unsettled()
            && self.workflow.training.as_ref().is_some_and(|snapshot| {
                snapshot.activity == crate::generated::TrainingActivity::Idle
                    && !snapshot.offers.cancellationrequested
            })
            && !self.training_family_pending()
    }

    pub fn provider_select_available(
        &self,
        identity: &crate::generated::ProviderOfferIdentity,
    ) -> bool {
        self.provider_query_available()
            && self.workflow.training.as_ref().is_some_and(|snapshot| {
                snapshot
                    .offers
                    .offers
                    .iter()
                    .any(|offer| offer.offerid == identity.offerid)
            })
    }

    pub fn provider_clear_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.workflow.training.as_ref().is_some_and(|snapshot| {
                (snapshot.activity == crate::generated::TrainingActivity::Idle
                    || snapshot.activity == crate::generated::TrainingActivity::ProviderQuery)
                    && !snapshot.offers.cancellationrequested
            })
            && !self.training_family_pending()
    }

    pub fn remote_start_available(&self) -> bool {
        !self.native_settings_unsettled()
            && self.provider_query_available()
            && self.workflow.training.as_ref().is_some_and(|snapshot| {
                snapshot.offers.selected.is_some()
                    && snapshot.remote.phase != crate::generated::RemoteSessionPhase::Running
                    && !snapshot.remote.reconciliationpending
            })
    }

    pub fn remote_stop_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.workflow.training.as_ref().is_some_and(|snapshot| {
                snapshot.activity == crate::generated::TrainingActivity::Idle
                    && snapshot.remote.phase == crate::generated::RemoteSessionPhase::Running
                    && !snapshot.remote.reconciliationpending
            })
            && !self.training_family_pending()
    }

    pub fn remote_retry_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.workflow.training.as_ref().is_some_and(|snapshot| {
                snapshot.activity == crate::generated::TrainingActivity::Idle
                    && snapshot.remote.reconciliationpending
            })
            && !self.training_family_pending()
    }

    pub fn dialog_stop_available(&self) -> bool {
        let Some(context) = self.dialog_context.as_ref() else {
            return false;
        };
        self.file_dialog.as_ref().is_some_and(|snapshot| {
            snapshot.active && !snapshot.cancellationrequested && snapshot.target == context.target
        }) && !self.has_pending(ApplicationIntentEndpoint::FileDialogStop)
    }

    pub fn dialog_browse_available(&self) -> bool {
        self.dialog_stop_available()
            && !self.has_system_pending(crate::generated::ApplicationSystem::FileDialog)
            && self
                .file_dialog
                .as_ref()
                .and_then(|s| s.page.as_ref())
                .is_some_and(|page| !page.loading)
    }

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

    pub fn explore_export_cancel_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && !self.has_pending(ApplicationIntentEndpoint::ExploreCancelExport)
            && self.explore.snapshot.as_ref().is_some_and(|snapshot| {
                snapshot.datasetexport.status == crate::generated::ExploreExportStatus::Running
            })
    }

    pub fn explore_stop_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self.explore.snapshot.as_ref().is_some_and(|snapshot| {
                (snapshot.busy || snapshot.ready) && !snapshot.cancellationrequested
            })
            && !self.has_explore_pending()
    }

    pub(crate) fn explore_stopping(&self) -> bool {
        self.has_pending(ApplicationIntentEndpoint::ExploreStop)
            || self
                .explore
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.cancellationrequested)
    }

    pub fn explore_mutation_available(&self) -> bool {
        self.explore_filter_edit_available()
            && !self.has_pending(ApplicationIntentEndpoint::ExploreUpdateFilter)
    }

    pub fn explore_filter_edit_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && !self.explore_stopping()
            && !self.native_settings_update_pending()
            && self
                .explore
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.ready && !snapshot.cancellationrequested)
    }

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

    pub fn explore_viewport_available(&self) -> bool {
        // Visible rows replace queued work while native rendering is active.
        self.explore_mutation_available()
    }

    pub(crate) fn explore_dispatch_available(&self) -> bool {
        self.explore_augmentation_update_available()
            && !self.has_explore_pending()
            && self
                .explore
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| !snapshot.busy)
    }

    pub fn annotation_import_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && !self.native_settings_unsettled()
            && self.annotation.snapshot.as_ref().is_some()
    }

    pub fn annotation_open_available(&self) -> bool {
        self.annotation_import_available() && self.selected_detail_source().is_some()
    }

    pub fn upscale_start_available(&self) -> bool {
        self.upscale_available_for(self.viewer_base_source().as_ref().map(|(source, _)| source))
    }

    pub(crate) fn upscale_available_for(&self, source: Option<&VisualFrame>) -> bool {
        self.connection == ConnectionState::Connected
            && source.and_then(Self::valid_visual_source).is_some()
    }

    pub fn annotation_save_available(&self) -> bool {
        !self.has_pending(ApplicationIntentEndpoint::AnnotationSave)
            && !self.has_pending(ApplicationIntentEndpoint::AnnotationLoad)
            && !self.annotation.save_active()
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

    pub fn annotation_edit_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self
                .annotation
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.ready && snapshot.ui.documentrevision != 0)
    }

    pub fn annotation_stop_available(&self) -> bool {
        self.connection == ConnectionState::Connected
            && self
                .annotation
                .snapshot
                .as_ref()
                .is_some_and(|snapshot| snapshot.busy && !snapshot.cancellationrequested)
    }

    pub fn model_request_pending(&self) -> bool {
        self.has_system_pending(crate::generated::ApplicationSystem::Model)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view_model::test_support::*;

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
        use crate::view_model::{PendingStart, StartInputs, StartPreparation};
        let mut model = bootstrapped();
        for preparation in [
            StartPreparation::Waiting,
            StartPreparation::ResumeQueued,
            StartPreparation::Restoring {
                correlation: 1,
                cancelled: false,
            },
            StartPreparation::Restored,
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
            model.workflow.pending_start = Some(PendingStart {
                validation_preview: crate::generated::default_request_validationStartpreview()
                    .unwrap(),
                prediction_preview: crate::generated::default_request_predictStartpreview()
                    .unwrap(),
                prediction_saving: crate::generated::default_request_predictStartsaving().unwrap(),
                prediction_population: 0,
                feature: FeatureId::Train,
                inputs: StartInputs::capture(
                    &model.settings_snapshot.as_ref().unwrap().settingsstate,
                    FeatureId::Train,
                )
                .unwrap(),
                preparation,
                resume_checkpoint: None,
            });
            assert!(model.primary_action_active(FeatureId::Train));
            assert_eq!(model.training_stop_available(), !preparation.cancelled());
            assert!(!model.primary_action_active(FeatureId::Validate));
            model.workflow.cancel_start();
            assert!(!model.training_stop_available());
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
        ] {
            let pending = model.begin_intent(endpoint).unwrap();
            assert!(!model.primary_action_active(FeatureId::Validate));
            assert!(!model.primary_action_active(FeatureId::Train));
            model.abandon_intent(pending);
        }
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
        assert!(
            !model.compute_start_available_for(
                Some(&terminal),
                ApplicationIntentEndpoint::PredictStart
            )
        );
        model.reduce_reply(pending, Ok(ApplicationReply::PredictPause(snapshot)));
        assert!(model.predict_pause_available());
        assert!(model.compute_stop_available(FeatureId::Predict));
        assert!(
            model.compute_start_available_for(
                Some(&terminal),
                ApplicationIntentEndpoint::PredictStart
            )
        );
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
