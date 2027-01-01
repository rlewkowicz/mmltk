use super::UiError;
use crate::generated::{
    AnnotationApplicationEvent, AnnotationApplicationReply, AnnotationCandidateRequest,
};

/// Tracks the installed annotation document, review candidate and save settlement.
#[derive(Debug, Clone, Default)]
pub struct AnnotationModel {
    /// Holds the latest accepted native document state.
    pub snapshot: Option<crate::generated::AnnotationSnapshot>,
    /// Keeps the accepted review result for the selected candidate.
    pub candidate: Option<crate::generated::AnnotationCandidateResult>,
    /// Identifies the requested document epoch, review meaning and candidate index.
    pub(crate) selected_candidate: Option<AnnotationCandidateRequest>,
    /// Correlates the outstanding candidate read with its eventual reply.
    pending_candidate: Option<u64>,
    /// Remembers the admitted logical save revision until an idle observation settles it.
    save_admission: Option<u64>,
    /// Tracks the highest idle UI revision even when snapshots arrive out of order.
    settled_revision: u64,
    /// Associates the last completed save with its first terminal logical revision.
    save_terminal: Option<SaveTerminal>,
}

/// The first logical UI revision carrying this actual save's terminal result.
/// Display-frame revisions never associate failure detail with a document command.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct SaveTerminal {
    /// Identifies the input document epoch that owned the save.
    document: u64,
    /// Distinguishes successive save attempts on the same document.
    generation: u64,
    /// Records the terminal outcome used to identify save failures.
    status: crate::generated::AnnotationSaveStatus,
    /// Binds error detail to a logical UI change independently of display frames.
    ui_revision: u64,
}

impl AnnotationModel {
    /// Replace the review target and clear any outstanding read and previously displayed result.
    pub(crate) fn select_candidate(&mut self, request: AnnotationCandidateRequest) {
        self.selected_candidate = Some(request);
        self.pending_candidate = None;
        self.candidate = None;
    }

    /// Remember the correlation of the submitted candidate read.
    pub(crate) fn candidate_submitted(&mut self, id: u64) {
        self.pending_candidate = Some(id);
    }

    /// Check the document epoch, target meaning and index against the installed snapshot.
    fn candidate_current(&self, request: &AnnotationCandidateRequest) -> bool {
        self.snapshot.as_ref().is_some_and(|state| {
            request.epoch == state.inputdocumentepoch
                && request.meaning == state.reviewtarget.meaning
                && request.index < state.candidatecount
        })
    }

    /// Report whether an admitted save still awaits idle settlement.
    pub fn save_active(&self) -> bool {
        self.save_admission.is_some()
    }

    /// Validate logical and display revisions, preserving idle settlement even for overtaken
    /// commands.
    pub(super) fn install_snapshot(
        &mut self,
        mut incoming: crate::generated::AnnotationSnapshot,
    ) -> Result<Observation, UiError> {
        if incoming.uirevision > incoming.revision {
            return Err(UiError::protocol(
                "invalid Annotation full-state UI revision",
            ));
        }
        let mut observation = match &self.snapshot {
            Some(installed) => super::reduction::compare_revision(
                installed.revision,
                incoming.revision,
                || incoming == *installed,
                || UiError::protocol("inconsistent Annotation snapshot revision"),
            )?,
            None => Observation::Installed,
        };
        // Retain ordered idle settlement even when a later unrelated command
        // has overtaken it, or when the Save admission reply arrives last.
        if !incoming.busy {
            self.settled_revision = self.settled_revision.max(incoming.uirevision);
            if self
                .save_admission
                .is_some_and(|revision| revision <= self.settled_revision)
            {
                self.save_admission = None;
            }
        }
        if observation == Observation::Stale {
            let installed = self
                .snapshot
                .as_ref()
                .expect("stale against installed state");
            if incoming.uirevision != installed.uirevision {
                return Ok(Observation::Stale);
            }
            // Equal UI revisions preserve the first terminal detail for a save.
            incoming.revision = installed.revision;
            if incoming != *installed {
                return Err(UiError::protocol("inconsistent Annotation UI revision"));
            }
            observation = Observation::Current;
        } else if observation == Observation::Installed {
            self.snapshot = Some(incoming);
        }
        if self
            .selected_candidate
            .as_ref()
            .is_some_and(|row| !self.candidate_current(row))
        {
            self.selected_candidate = None;
            self.pending_candidate = None;
            self.candidate = None;
        }
        let state = self
            .snapshot
            .as_ref()
            .expect("accepted Annotation snapshot");
        if state.ui.savegeneration == 0
            || state.ui.savestatus == crate::generated::AnnotationSaveStatus::Idle
        {
            self.save_terminal = None;
        } else if self.save_terminal.is_none_or(|terminal| {
            terminal.document != state.inputdocumentepoch
                || terminal.generation != state.ui.savegeneration
                || terminal.status != state.ui.savestatus
                || state.uirevision < terminal.ui_revision
        }) {
            self.save_terminal = Some(SaveTerminal {
                document: state.inputdocumentepoch,
                generation: state.ui.savegeneration,
                status: state.ui.savestatus,
                ui_revision: state.uirevision,
            });
        }
        Ok(observation)
    }

    /// Reset transient document state while retaining the last terminal save identity.
    pub(super) fn bootstrap_baseline(&self) -> Self {
        Self {
            save_terminal: self.save_terminal,
            ..Self::default()
        }
    }

    /// Match failure detail only to the exact failed document and terminal UI revision.
    fn save_failure_event(&self, document: u64, revision: u64) -> bool {
        self.save_terminal.is_some_and(|terminal| {
            terminal.document == document
                && terminal.ui_revision == revision
                && terminal.status == crate::generated::AnnotationSaveStatus::Failed
        })
    }
}

use super::{ApplicationModel, Observation};

impl crate::generated::AnnotationApplicationProjection<UiError> for ApplicationModel {
    /// Install a full annotation projection without additional failure detail.
    fn project_annotation_snapshot(
        &mut self,
        value: crate::generated::AnnotationSnapshot,
    ) -> Result<(), UiError> {
        self.install_annotation_snapshot(value, None).map(|_| ())
    }

    /// Merge changes or failures and refresh foreground selection for a newly installed change.
    fn project_annotation_event(
        &mut self,
        event: AnnotationApplicationEvent,
    ) -> Result<(), UiError> {
        let observation = match event {
            AnnotationApplicationEvent::AnnotationChanged(value) => {
                self.install_annotation_snapshot(value.snapshot, None)
            }
            AnnotationApplicationEvent::AnnotationFailed(value) => {
                self.install_annotation_snapshot(value.snapshot, Some(value.detail))?;
                return Ok(());
            }
        };
        if observation? == Observation::Installed
            && self.presentation_model.foreground()
                == Some(crate::generated::PresentationSourceKind::Annotation)
        {
            self.set_foreground_visual(Some(crate::generated::PresentationSourceKind::Annotation));
        }
        Ok(())
    }

    /// Settle save admission or accept a candidate only for the current correlated selection.
    fn project_annotation_reply(
        &mut self,
        correlation: u64,
        reply: AnnotationApplicationReply,
    ) -> Result<(), UiError> {
        let snapshot = match reply {
            AnnotationApplicationReply::Snapshot(endpoint, snapshot) => {
                if endpoint == crate::generated::ApplicationIntentEndpoint::AnnotationSave {
                    self.annotation.save_admission = (snapshot.busy
                        && snapshot.uirevision > self.annotation.settled_revision)
                        .then_some(snapshot.uirevision);
                }
                snapshot
            }
            AnnotationApplicationReply::ReadCandidate(row) => {
                if self.annotation.pending_candidate == Some(correlation)
                    && self.annotation.selected_candidate.as_ref() == Some(&row.request)
                    && self.annotation.candidate_current(&row.request)
                {
                    self.annotation.pending_candidate = None;
                    self.annotation.candidate = Some(row);
                }
                return Ok(());
            }
        };
        self.install_annotation_snapshot(snapshot, None)?;
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::super::test_support::{annotation_candidate, bootstrapped};
    use super::*;
    use crate::generated::{
        AnnotationApplicationProjection, ApplicationReply, dispatch_application_reply,
    };

    fn inspecting_candidates() -> ApplicationModel {
        let mut model = bootstrapped();
        let mut state = model.annotation.snapshot.clone().unwrap();
        state.revision += 1;
        state.uirevision = state.revision;
        state.inputdocumentepoch = 2;
        state.reviewtarget.meaning = 5;
        state.candidatecount = 2;
        model.annotation.install_snapshot(state).unwrap();
        model
    }

    #[test]
    fn inspection_replies_require_the_selected_row_and_its_document() {
        let mut model = inspecting_candidates();
        let mut state = model.annotation.snapshot.clone().unwrap();
        let first = annotation_candidate(2, 5, 0);
        let second = annotation_candidate(2, 5, 1);
        model.annotation.select_candidate(first.request.clone());
        model.annotation.candidate_submitted(3);
        model.annotation.select_candidate(second.request.clone());
        // Local transport refuses B, leaving the selected row available to retry.
        model
            .project_annotation_reply(3, AnnotationApplicationReply::ReadCandidate(first.clone()))
            .unwrap();
        assert!(model.annotation.candidate.is_none());
        assert_eq!(
            model.annotation.selected_candidate.as_ref(),
            Some(&second.request)
        );
        model.annotation.select_candidate(second.request.clone());
        model.annotation.candidate_submitted(4);
        model
            .project_annotation_reply(3, AnnotationApplicationReply::ReadCandidate(first.clone()))
            .unwrap();
        assert!(model.annotation.candidate.is_none());
        for (correlation, row) in [(3, second.clone()), (4, first.clone())] {
            model
                .project_annotation_reply(
                    correlation,
                    AnnotationApplicationReply::ReadCandidate(row),
                )
                .unwrap();
            assert_eq!(model.annotation.pending_candidate, Some(4));
            assert!(model.annotation.candidate.is_none());
        }
        model
            .project_annotation_reply(4, AnnotationApplicationReply::ReadCandidate(second.clone()))
            .unwrap();
        assert_eq!(model.annotation.pending_candidate, None);
        assert_eq!(model.annotation.candidate, Some(second));
        model.annotation.select_candidate(first.request.clone());
        assert!(model.annotation.candidate.is_none());
        model.annotation.candidate_submitted(5);
        state.revision += 1;
        state.uirevision = state.revision;
        state.inputdocumentepoch += 1;
        model.annotation.install_snapshot(state).unwrap();
        model
            .project_annotation_reply(5, AnnotationApplicationReply::ReadCandidate(first))
            .unwrap();
        assert!(model.annotation.candidate.is_none());
    }

    #[test]
    fn candidate_selection_and_retry_expire_with_their_source() {
        let row = annotation_candidate(2, 5, 1);
        for (epoch, meaning, count) in [(3, 5, 2), (2, 6, 2), (2, 5, 1)] {
            for delivered in [false, true] {
                let mut model = inspecting_candidates();
                let mut state = model.annotation.snapshot.clone().unwrap();
                model.annotation.select_candidate(row.request.clone());
                model.annotation.candidate_submitted(7);
                let reply = || AnnotationApplicationReply::ReadCandidate(row.clone());
                if delivered {
                    model.project_annotation_reply(7, reply()).unwrap();
                    assert_eq!(model.annotation.candidate.as_ref(), Some(&row));
                }
                state.revision += 1;
                state.uirevision = state.revision;
                state.inputdocumentepoch = epoch;
                state.reviewtarget.meaning = meaning;
                state.candidatecount = count;
                model.annotation.install_snapshot(state).unwrap();
                assert!(model.annotation.selected_candidate.is_none());
                assert!(model.annotation.pending_candidate.is_none());
                assert!(model.annotation.candidate.is_none());
                // A stale selection submitted after replacement also fails the reply gate.
                model.annotation.select_candidate(row.request.clone());
                model.annotation.candidate_submitted(8);
                model.project_annotation_reply(8, reply()).unwrap();
                assert_eq!(model.annotation.pending_candidate, Some(8));
                assert!(model.annotation.candidate.is_none());
            }
        }
    }

    #[test]
    fn annotation_conflicts_validate_before_idle_and_reconcile_older_display_revisions() {
        let mut model = AnnotationModel::default();
        let mut installed = bootstrapped().annotation.snapshot.unwrap();
        installed.revision = 12;
        installed.uirevision = 10;
        installed.busy = true;
        assert_eq!(
            model.install_snapshot(installed.clone()),
            Ok(Observation::Installed)
        );
        assert_eq!(
            model.install_snapshot(installed.clone()),
            Ok(Observation::Current)
        );
        model.save_admission = Some(9);
        let mut incoming = installed.clone();
        incoming.busy = false;
        incoming.uirevision = 13;
        assert_eq!(
            model.install_snapshot(incoming.clone()),
            Err(UiError::protocol(
                "invalid Annotation full-state UI revision"
            ))
        );
        assert_eq!(model.settled_revision, 0);
        assert!(model.save_active());
        incoming.uirevision = 10;
        assert_eq!(
            model.install_snapshot(incoming.clone()),
            Err(UiError::protocol(
                "inconsistent Annotation snapshot revision"
            ))
        );
        assert_eq!(model.settled_revision, 0);
        assert!(model.save_active());
        incoming.revision = 11;
        assert_eq!(
            model.install_snapshot(incoming.clone()),
            Err(UiError::protocol("inconsistent Annotation UI revision"))
        );
        assert_eq!(model.settled_revision, 10);
        assert!(!model.save_active());
        incoming.busy = true;
        assert_eq!(model.install_snapshot(incoming), Ok(Observation::Current));
        assert_eq!(model.snapshot, Some(installed));
    }

    fn save_observations(model: &ApplicationModel) -> [crate::generated::AnnotationSnapshot; 3] {
        let mut admitted = model.annotation.snapshot.clone().unwrap();
        admitted.revision += 1;
        admitted.uirevision = admitted.revision;
        admitted.busy = true;
        let mut idle = admitted.clone();
        idle.revision += 1;
        idle.uirevision = idle.revision;
        idle.busy = false;
        let mut later = idle.clone();
        later.revision += 1;
        later.uirevision = later.revision;
        later.busy = true;
        [admitted, idle, later]
    }

    #[test]
    fn overtaken_idle_settles_save_without_displacing_newer_work() {
        for reply_first in [false, true] {
            let mut model = bootstrapped();
            let [admitted, idle, busy] = save_observations(&model);
            let admission = ApplicationReply::AnnotationSave(admitted);
            model.annotation.install_snapshot(busy.clone()).unwrap();
            if reply_first {
                dispatch_application_reply(&mut model, 1, admission).unwrap();
                assert!(model.annotation.save_active());
                assert_eq!(
                    model.annotation.install_snapshot(idle),
                    Ok(Observation::Stale)
                );
            } else {
                assert_eq!(
                    model.annotation.install_snapshot(idle),
                    Ok(Observation::Stale)
                );
                dispatch_application_reply(&mut model, 1, admission).unwrap();
            }
            assert!(!model.annotation.save_active());
            assert_eq!(model.annotation.settled_revision, busy.uirevision - 1);
            assert_eq!(model.annotation.snapshot, Some(busy));
        }
    }

    #[test]
    fn accepted_save_survives_reply_until_native_settlement_in_either_order() {
        for terminal_first in [false, true] {
            let mut model = bootstrapped();
            let [admitted, terminal, later] = save_observations(&model);
            if terminal_first {
                model.annotation.install_snapshot(terminal.clone()).unwrap();
            }
            dispatch_application_reply(&mut model, 1, ApplicationReply::AnnotationSave(admitted))
                .unwrap();
            assert_eq!(model.annotation.save_active(), !terminal_first);
            model.annotation.install_snapshot(terminal.clone()).unwrap();
            assert!(!model.annotation.save_active());
            model.annotation.install_snapshot(later).unwrap();
            assert!(
                !model.annotation.save_active(),
                "unrelated work cannot restart save animation"
            );
        }
    }

    #[test]
    fn an_unrelated_command_cannot_revive_a_save_whose_terminal_event_preceded_its_reply() {
        let mut model = bootstrapped();
        let [admitted, idle, later] = save_observations(&model);
        model.annotation.install_snapshot(idle).unwrap();
        model.annotation.install_snapshot(later).unwrap();
        dispatch_application_reply(&mut model, 1, ApplicationReply::AnnotationSave(admitted))
            .unwrap();
        assert!(!model.annotation.save_active());
    }

    #[test]
    fn stale_document_observations_preserve_the_latest_ui() {
        let mut model = bootstrapped().annotation;
        let previous = model.snapshot.clone().unwrap();
        let mut current = previous.clone();
        current.revision += 2;
        current.uirevision = current.revision;
        model.install_snapshot(current.clone()).unwrap();
        assert_eq!(
            model.install_snapshot(previous).unwrap(),
            Observation::Stale
        );
        assert_eq!(model.snapshot.as_ref(), Some(&current));
    }
}

impl ApplicationModel {
    /// Merge the snapshot and route current failure details to the save or document notice.
    fn install_annotation_snapshot(
        &mut self,
        snapshot: crate::generated::AnnotationSnapshot,
        mut failure: Option<String>,
    ) -> Result<Observation, UiError> {
        let previous_save = self.annotation.save_terminal;
        let observation = self.annotation.install_snapshot(snapshot)?;
        if observation != Observation::Stale {
            let state = self
                .annotation
                .snapshot
                .as_ref()
                .expect("accepted Annotation snapshot");
            let save_detail = if self
                .annotation
                .save_failure_event(state.inputdocumentepoch, state.uirevision)
            {
                failure.take()
            } else {
                None
            };
            self.notices.terminal(
                super::notices::Origin::Annotation,
                state.inputdocumentepoch,
                state.uirevision,
                || failure.map(super::notices::failure),
            );
            let newly_observed = previous_save != self.annotation.save_terminal;
            if save_detail.is_some() || newly_observed || self.notices.bootstrapping() {
                self.observe_annotation_save(save_detail, newly_observed);
            }
        }
        Ok(observation)
    }
}

impl ApplicationModel {
    /// Update the save notice from terminal status and any matching failure detail.
    fn observe_annotation_save(&mut self, detail: Option<String>, newly_observed: bool) {
        let Some(state) = &self.annotation.snapshot else {
            return;
        };
        self.notices.terminal(super::notices::Origin::AnnotationSave, state.inputdocumentepoch, state.ui.savegeneration, || {
            use crate::generated::AnnotationSaveStatus;
            if state.ui.savegeneration == 0 || (!newly_observed && detail.is_none()) { return None; }
            match state.ui.savestatus {
                AnnotationSaveStatus::Failed => Some(super::notices::failure(detail.unwrap_or_else(|| "Annotation document save failed".into()))),
                AnnotationSaveStatus::Uncertain => Some(super::notices::warning("Annotation save uncertain", "The annotation save could not be confirmed. Check the destination before trying again.")),
                _ => None,
            }
        });
    }
}
