use super::notices::{Origin, failure};
use super::reduction::merge_record;
use super::*;

#[derive(Debug, Clone)]
pub struct DialogContext {
    pub target: FileDialogTarget,
    pub title: &'static str,
}

impl DialogContext {
    fn resolve(target: FileDialogTarget, feature: Option<FeatureId>) -> Option<Self> {
        let title = match &target {
            FileDialogTarget::SettingsFieldTarget(value) => {
                crate::generated::FILE_DIALOGS
                    .iter()
                    .find(|fact| {
                        fact.stable_field_id == value.stableid
                            && feature.is_none_or(|feature| fact.workflows.contains(&feature))
                    })?
                    .title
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
        Some(Self { target, title })
    }
}

enum DialogObservation {
    Bootstrap,
    Changed,
    Terminal(Option<String>),
    Reply,
}

impl crate::generated::FileDialogApplicationProjection<UiError> for ApplicationModel {
    fn project_filedialog_snapshot(&mut self, snapshot: FileDialogSnapshot) -> Result<(), UiError> {
        self.observe_dialog(snapshot, DialogObservation::Bootstrap)
    }

    fn project_filedialog_event(&mut self, event: ApplicationEvent) {
        let (snapshot, source) = match event {
            ApplicationEvent::FileDialogFileDialogChanged(value) => {
                (value.snapshot, DialogObservation::Changed)
            }
            ApplicationEvent::FileDialogFileDialogCompleted(value) => {
                (value.snapshot, DialogObservation::Terminal(None))
            }
            ApplicationEvent::FileDialogFileDialogFailed(value) => (
                value.snapshot,
                DialogObservation::Terminal(Some(value.detail)),
            ),
            _ => unreachable!("generated FileDialog dispatch supplied another system event"),
        };
        self.project_dialog_update(snapshot, source);
    }

    fn project_filedialog_reply(&mut self, correlation: u64, reply: ApplicationReply) {
        let snapshot = match reply {
            ApplicationReply::FileDialogOpen(value)
            | ApplicationReply::FileDialogBrowse(value)
            | ApplicationReply::FileDialogStop(value) => value,
            _ => unreachable!("generated FileDialog dispatch supplied another system reply"),
        };
        // reduce_reply checked the generated endpoint. The pending correlation still
        // owns its target after a terminal event has retired the modal.
        if self.pending_dialog_target(correlation) != Some(&snapshot.target) {
            self.clear_pending_dialog_context(correlation);
            self.report_error(
                Origin::Protocol,
                UiError::protocol("FileDialog reply target did not match its pending context"),
            );
            return;
        }
        self.project_dialog_update(snapshot, DialogObservation::Reply);
    }
}

impl ApplicationModel {
    pub fn register_dialog(
        &mut self,
        fact: &'static FileDialogFact,
        feature: FeatureId,
    ) -> Result<(), UiError> {
        let target = FileDialogTarget::SettingsFieldTarget(crate::generated::SettingsFieldTarget {
            stableid: fact.stable_field_id,
        });
        let context = DialogContext::resolve(target, Some(feature)).ok_or_else(|| {
            UiError::invalid("The selected file dialog is unavailable for this workflow.")
        })?;
        self.register_dialog_context(context)
    }

    pub fn register_model_dialog(&mut self, target: &FileDialogTarget) -> Result<(), UiError> {
        if !matches!(target, FileDialogTarget::ModelArtifactTarget(_)) {
            return Err(UiError::invalid(
                "The selected file target is not a model artifact.",
            ));
        }
        let context = DialogContext::resolve(target.clone(), None).ok_or_else(|| {
            UiError::invalid("The selected model artifact is unavailable for this workflow.")
        })?;
        self.register_dialog_context(context)
    }

    fn register_dialog_context(&mut self, context: DialogContext) -> Result<(), UiError> {
        if self.dialog_context.is_some()
            || self.has_system_pending(crate::generated::ApplicationSystem::FileDialog)
        {
            return Err(UiError::busy(
                "Finish the current file selection before opening another.",
            ));
        }
        self.dialog_context = Some(context);
        Ok(())
    }

    pub fn dialog_context(&self) -> Option<DialogContext> {
        self.dialog_context.clone()
    }

    pub fn clear_dialog_context(&mut self) {
        self.dialog_context = None;
    }

    pub(super) fn clear_dialog_target_if_matches(&mut self, target: &FileDialogTarget) {
        if self
            .dialog_context
            .as_ref()
            .is_some_and(|context| &context.target == target)
        {
            self.clear_dialog_context();
        }
    }

    fn project_dialog_update(&mut self, snapshot: FileDialogSnapshot, source: DialogObservation) {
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
            self.report_error(Origin::Protocol, error);
        }
    }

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
                DialogContext::resolve(snapshot.target.clone(), None)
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
                    if incoming.target != current.target {
                        return Err(UiError::protocol(
                            "File picker target changed during selection",
                        ));
                    }
                    Self::validate_dialog_selection(&incoming)?;
                }
                return merge_record(current, incoming, |value| value.revision, "FileDialog");
            }
        }
        if !bootstrap {
            let expected = self
                .dialog_context
                .as_ref()
                .map(|context| &context.target)
                .or_else(|| self.pending_file_dialog_target());
            if expected != Some(&incoming.target) {
                return Err(UiError::protocol(
                    "FileDialog observation did not match its initiating target",
                ));
            }
        }
        Self::validate_dialog_selection(&incoming)?;
        self.file_dialog = Some(incoming);
        Ok(Observation::Installed)
    }

    fn validate_dialog_selection(snapshot: &FileDialogSnapshot) -> Result<(), UiError> {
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
