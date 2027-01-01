use super::notices::{Origin, failure};
use super::reduction::merge_record;
use super::*;
use crate::generated::{
    FileDialogApplicationEvent, FileDialogApplicationReply, FileDialogOpen, LiveSlotTarget,
};

/// Preserves the destination of a file picker independently of its current visibility.
#[derive(Debug, Clone)]
pub struct DialogContext {
    /// Identifies the settings field or model artifact that will receive the selection.
    pub target: FileDialogTarget,
    /// Borrows the picker title from the generated dialog catalog.
    pub title: &'static str,
    /// Pins a Live model selection to the slot that initiated browsing.
    live_target: Option<LiveSlotTarget>,
}

impl DialogContext {
    /// Look up a nonzero stable field ID with an optional workflow restriction.
    pub(super) fn field(id: u64, feature: Option<FeatureId>) -> Option<&'static FileDialogFact> {
        crate::generated::FILE_DIALOGS.iter().find(|fact| {
            id != 0
                && fact.stable_field_id == id
                && feature.is_none_or(|page| fact.workflows.contains(&page))
        })
    }

    /// Check that this exact static fact is the catalog entry for the workflow and field.
    pub(super) fn owns(fact: &FileDialogFact, feature: FeatureId) -> bool {
        Self::field(fact.stable_field_id, Some(feature))
            .is_some_and(|entry| std::ptr::eq(fact, entry))
    }

    /// Create an ordinary field context with the catalog title and no Live slot.
    fn ordinary(fact: &FileDialogFact) -> Self {
        Self {
            target: FileDialogTarget::SettingsFieldTarget(crate::generated::SettingsFieldTarget {
                stableid: fact.stable_field_id,
            }),
            title: fact.title,
            live_target: None,
        }
    }

    /// Recover dialog metadata from a registered target or return none for an unknown entry.
    fn resolve(
        target: FileDialogTarget,
        feature: Option<FeatureId>,
        live_target: Option<LiveSlotTarget>,
    ) -> Option<Self> {
        let title = match &target {
            FileDialogTarget::SettingsFieldTarget(value) => {
                Self::field(value.stableid, feature)?.title
            }
            FileDialogTarget::ModelArtifactTarget(value) => {
                crate::generated::MODEL_ARTIFACT_DIALOGS
                    .iter()
                    .find(|fact| fact.target == *value)?
                    .dialog
                    .title
                    .as_ref()
            }
        };
        Some(Self {
            target,
            title,
            live_target,
        })
    }
}

/// Distinguishes snapshot sources for picker validation and retirement.
enum DialogObservation {
    /// Restores picker state from an initial connection snapshot.
    Bootstrap,
    /// Requires the picker to remain active during a change notification.
    Changed,
    /// Carries completion or failure for an inactive picker.
    Terminal(
        /// Supplies native failure detail only when the operation failed.
        Option<String>,
    ),
    /// Marks a correlated response to a picker command.
    Reply,
}

impl crate::generated::FileDialogApplicationProjection<UiError> for ApplicationModel {
    /// Recover the active picker and its destination on bootstrap.
    fn project_filedialog_snapshot(&mut self, snapshot: FileDialogSnapshot) -> Result<(), UiError> {
        self.observe_dialog(snapshot, DialogObservation::Bootstrap)
    }

    /// Route changes and terminal notifications through picker lifecycle validation.
    fn project_filedialog_event(
        &mut self,
        event: FileDialogApplicationEvent,
    ) -> Result<(), UiError> {
        let (snapshot, source) = match event {
            FileDialogApplicationEvent::FileDialogChanged(value) => {
                (value.snapshot, DialogObservation::Changed)
            }
            FileDialogApplicationEvent::FileDialogCompleted(value) => {
                (value.snapshot, DialogObservation::Terminal(None))
            }
            FileDialogApplicationEvent::FileDialogFailed(value) => (
                value.snapshot,
                DialogObservation::Terminal(Some(value.detail)),
            ),
        };
        self.project_dialog_update(snapshot, source)?;
        Ok(())
    }

    /// Require the reply target retained by the correlation even after the modal closes.
    fn project_filedialog_reply(
        &mut self,
        correlation: u64,
        reply: FileDialogApplicationReply,
    ) -> Result<(), UiError> {
        let snapshot = reply.into_snapshot();
        // reduce_reply checked the generated endpoint. The pending correlation still
        // owns its target after a terminal event has retired the modal.
        if self.pending_dialog_target(correlation) != Some(&snapshot.target) {
            self.clear_pending_dialog_context(correlation);
            return Err(UiError::protocol(
                "FileDialog reply target did not match its pending context",
            ));
        }
        self.project_dialog_update(snapshot, DialogObservation::Reply)?;
        Ok(())
    }
}

impl ApplicationModel {
    /// Validate workflow ownership and reject pending edits or busy state before registering a
    /// field.
    pub(crate) fn open_settings_field(
        &mut self,
        stable_id: u64,
        feature: FeatureId,
        local_edits: bool,
    ) -> Result<FileDialogOpen, UiError> {
        let fact = DialogContext::field(stable_id, Some(feature)).ok_or_else(|| UiError {
            kind: UiErrorKind::InvalidIntent,
            title: "File selection unavailable",
            detail: "The requested file field is not available on the active page.".to_owned(),
        })?;
        if local_edits || !self.ordinary_dialog_available() {
            return Err(UiError::busy(
                "A file selection request is already active or pending.",
            ));
        }
        self.register_dialog_context(DialogContext::ordinary(fact))
    }

    /// Register a catalog dialog only for an owning workflow.
    pub fn register_dialog(
        &mut self,
        fact: &'static FileDialogFact,
        feature: FeatureId,
    ) -> Result<FileDialogOpen, UiError> {
        if !DialogContext::owns(fact, feature) {
            return Err(UiError::invalid(
                "The selected file dialog is unavailable for this workflow.",
            ));
        }
        self.register_dialog_context(DialogContext::ordinary(fact))
    }

    /// Validate the model target and capture the current slot for Live artifact selection.
    pub fn register_model_dialog(
        &mut self,
        target: &FileDialogTarget,
    ) -> Result<FileDialogOpen, UiError> {
        let FileDialogTarget::ModelArtifactTarget(artifact) = target else {
            return Err(UiError::invalid(
                "The selected file target is not a model artifact.",
            ));
        };
        let live_target = if artifact.workflow == FeatureId::Live {
            Some(
                self.settings_snapshot
                    .as_ref()
                    .ok_or_else(|| UiError::invalid("Live model settings are unavailable."))?
                    .live_slot_target(),
            )
        } else {
            None
        };
        let context =
            DialogContext::resolve(target.clone(), None, live_target).ok_or_else(|| {
                UiError::invalid("The selected model artifact is unavailable for this workflow.")
            })?;
        self.register_dialog_context(context)
    }

    /// Reserve a single picker destination and return its open command unless another picker is
    /// pending.
    fn register_dialog_context(
        &mut self,
        context: DialogContext,
    ) -> Result<FileDialogOpen, UiError> {
        if self.dialog_context.is_some()
            || self.has_system_pending(crate::generated::ApplicationSystem::FileDialog)
        {
            return Err(UiError::busy(
                "Finish the current file selection before opening another.",
            ));
        }
        let target = context.target.clone();
        self.dialog_context = Some(context);
        Ok(FileDialogOpen { target })
    }

    /// Clone the active or pending context for use outside the model borrow.
    pub fn dialog_context(&self) -> Option<DialogContext> {
        self.dialog_context.clone()
    }

    /// Release the picker destination without changing the installed snapshot.
    pub fn clear_dialog_context(&mut self) {
        self.dialog_context = None;
    }

    /// Discard context only when its destination matches the specified target.
    pub(super) fn clear_dialog_target_if_matches(&mut self, target: &FileDialogTarget) {
        if self
            .dialog_context
            .as_ref()
            .is_some_and(|context| &context.target == target)
        {
            self.clear_dialog_context();
        }
    }

    /// Retire a malformed first response while preserving the context of an admitted picker.
    fn project_dialog_update(
        &mut self,
        snapshot: FileDialogSnapshot,
        source: DialogObservation,
    ) -> Result<(), UiError> {
        // Retire a malformed first reply or terminal for a pending Open. Once
        // admitted, the installed picker keeps its context through rejected data.
        let opening = !matches!(source, DialogObservation::Changed)
            && self
                .file_dialog
                .as_ref()
                .is_none_or(|current| !current.active && current.generation < snapshot.generation)
            && self
                .dialog_context
                .as_ref()
                .is_some_and(|context| context.target == snapshot.target);
        if let Err(error) = self.observe_dialog(snapshot, source) {
            if opening {
                self.clear_dialog_context();
            }
            return Err(error);
        }
        Ok(())
    }

    /// Validate event activity and generation, restore bootstrap context and settle terminal
    /// notices.
    fn observe_dialog(
        &mut self,
        snapshot: FileDialogSnapshot,
        source: DialogObservation,
    ) -> Result<(), UiError> {
        let generation = snapshot.generation;
        let active = snapshot.active;
        if matches!(
            (&source, active),
            (DialogObservation::Terminal(_), true) | (DialogObservation::Changed, false)
        ) {
            return Err(UiError::protocol(
                "FileDialog event disagrees with the picker state",
            ));
        }
        let bootstrap = matches!(source, DialogObservation::Bootstrap);
        let recovered = if bootstrap && active {
            Some(
                DialogContext::resolve(snapshot.target.clone(), None, snapshot.livetarget.clone())
                    .ok_or_else(|| UiError::protocol("Unknown active file picker target"))?,
            )
        } else {
            None
        };
        let observation = self.merge_dialog_record(snapshot, bootstrap)?;
        if observation == Observation::Stale {
            return Ok(());
        }
        if active {
            if let Some(context) = recovered {
                self.dialog_context = Some(context);
            }
            self.notices.ongoing(Origin::Dialog, 0, generation);
        } else {
            // A replay of the last terminal can arrive while the next Open
            // is pending, even if both pickers have the same target.
            if observation == Observation::Installed || matches!(source, DialogObservation::Reply) {
                self.clear_dialog_context();
            }
            self.notices
                .terminal(Origin::Dialog, 0, generation, || match source {
                    DialogObservation::Terminal(detail) => detail.map(failure),
                    _ => None,
                });
        }
        Ok(())
    }

    /// Order picker generations and enforce consistency of transitions within the current
    /// generation.
    fn merge_dialog_record(
        &mut self,
        incoming: FileDialogSnapshot,
        bootstrap: bool,
    ) -> Result<Observation, UiError> {
        if let Some(current) = self.file_dialog.as_mut() {
            if incoming.generation < current.generation {
                return Ok(Observation::Stale);
            }
            if incoming.generation == current.generation {
                if incoming.target != current.target || incoming.livetarget != current.livetarget {
                    return Err(UiError::protocol(
                        "File picker target changed during selection",
                    ));
                }
                if !current.active && incoming.revision != current.revision {
                    return if incoming.active {
                        Ok(Observation::Stale)
                    } else {
                        Err(UiError::protocol(
                            "inconsistent final FileDialog snapshot revision",
                        ))
                    };
                }
                if incoming.revision > current.revision {
                    Self::validate_dialog_selection(&incoming)?;
                }
                return merge_record(current, incoming, |value| value.revision, "FileDialog");
            }
        }
        if !bootstrap {
            let context = self.dialog_context.as_ref();
            let expected = context
                .map(|context| &context.target)
                .or_else(|| self.pending_file_dialog_target());
            if expected != Some(&incoming.target)
                || context.and_then(|dialog| dialog.live_target.as_ref())
                    != incoming.livetarget.as_ref()
            {
                return Err(UiError::protocol(
                    "FileDialog observation did not match its initiating target",
                ));
            }
        }
        Self::validate_dialog_selection(&incoming)?;
        self.file_dialog = Some(incoming);
        Ok(Observation::Installed)
    }

    /// Reject mismatched selection destinations and require a slot exactly for Live model targets.
    fn validate_dialog_selection(snapshot: &FileDialogSnapshot) -> Result<(), UiError> {
        let live_model = matches!(&snapshot.target, FileDialogTarget::ModelArtifactTarget(artifact)
            if artifact.workflow == FeatureId::Live);
        if live_model != snapshot.livetarget.is_some() {
            return Err(UiError::protocol(
                "Invalid Live model target on file picker",
            ));
        }
        if snapshot
            .selection
            .as_ref()
            .is_some_and(|selection| selection.target != snapshot.target)
        {
            return Err(UiError::protocol(
                "FileDialog selection did not match its initiating target",
            ));
        }
        Ok(())
    }
}
