use super::{Message, Outcome, ReviewAction};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::presentation_surface::{SurfaceGesture, SurfaceGestureKind, annotation_draw_matches};
use crate::studio::annotation_review::{self as site, Action};
use crate::view::shared::image_assist::{self, ClickTool};
use crate::view_model::ApplicationModel;
use std::collections::VecDeque;

/// Serializes assistance commands against one retained training sample.
#[derive(Default)]
pub(super) struct Editor {
    /// Show the expanded color controls in the review editor.
    advanced_color: bool,
    /// Review identity excluding recipe advances that settle individual commands.
    source: Option<AnnotationReviewTarget>,
    /// Ordered commands retained through submission and observed settlement.
    queue: VecDeque<Command>,
    /// Tracks whether the first command may be dispatched.
    delivery: Delivery,
    /// Interprets the next press as navigation, sampling or seeding.
    pub(super) tool: ClickTool,
    /// Suppress duplicate actions until release or gesture cancellation.
    pressed: bool,
}

/// One assistance operation with any pending recipe adjustments.
struct Command {
    /// Target and drawn frame associated with this operation.
    request: AnnotationAssistRequest,
    /// Uncommitted changes replayed in order over the native recipe.
    fields: Vec<image_assist::Change>,
    /// Most recent slider eligible for replacement within this command.
    slider: Option<image_assist::Slider>,
}

impl Command {
    /// Wrap a request without any local field changes.
    fn new(request: AnnotationAssistRequest) -> Self {
        Self {
            request,
            fields: Vec::new(),
            slider: None,
        }
    }
    /// Replace consecutive updates to the same slider while preserving other edits.
    fn edit(&mut self, change: image_assist::Change) {
        if image_assist::replace_slider(&mut self.slider, change.slider()) {
            self.fields.pop();
        }
        self.fields.push(change);
    }
    /// Replay pending recipe, opacity and inversion changes into a working copy.
    fn apply_fields(&self, state: &mut AnnotationAssistState) {
        for field in &self.fields {
            match field {
                image_assist::Change::Recipe(edit) => edit.apply(&mut state.recipe),
                image_assist::Change::Opacity(value) => state.opacity = *value,
                image_assist::Change::Invert(value) => state.inverted = *value,
            }
        }
    }
    /// Rebase previews and history operations while preserving drawn targets for clicks and
    /// application.
    fn prepare(&mut self, s: &AnnotationSnapshot) {
        use AnnotationAssistOperation::{Cancel, Preview, RedoSeed, UndoSeed};
        match self.request.operation {
            Preview => {
                let mut state = s.assist.clone();
                self.apply_fields(&mut state);
                self.request = request(s, &state, Preview);
            }
            Cancel | UndoSeed | RedoSeed => {
                self.request.target = s.reviewtarget.clone();
                self.request.drawn = default_drawn();
            }
            _ => {} // Physical clicks and Apply keep their original drawn target.
        }
    }
}

/// Reason the queue cannot advance automatically.
#[derive(Clone, Copy)]
enum Stop {
    /// Submission failed or settled without advancing the recipe.
    Refused,
    /// A disconnected submission may already have executed.
    Uncertain(
        /// Last known worker admission revision, if acknowledged.
        Option<u64>,
    ),
    /// The retained command has yet to reach the worker.
    Unsent,
}

/// Dispatch and retry state of the oldest queued operation.
#[derive(Clone, Copy, Default)]
enum Delivery {
    /// The next queued request may be prepared.
    #[default]
    Ready,
    /// Await admission or a later idle snapshot.
    Submitted {
        /// Transport identity required to match a reply.
        correlation: u64,
        /// Worker revision that a subsequent snapshot must surpass.
        admission: Option<u64>,
    },
    /// Keep the head available for an explicit retry.
    Stopped {
        /// Interruption displayed beside the pending operation.
        cause: Stop,
        /// A retry is already requested for this command.
        retry: bool,
    },
}

/// Use the generated empty frame when no drawn identity applies.
fn default_drawn() -> VisualFrame {
    default_request_annotationAssistdrawn().expect("native assist frame default")
}
/// Capture review target, current draw and recipe for one operation.
fn request(
    s: &AnnotationSnapshot,
    state: &AnnotationAssistState,
    operation: AnnotationAssistOperation,
) -> AnnotationAssistRequest {
    AnnotationAssistRequest {
        target: s.reviewtarget.clone(),
        drawn: crate::presentation_surface::drawn_annotation(None).unwrap_or_else(default_drawn),
        operation,
        application: default_request_annotationAssistapplication()
            .expect("native mask application"),
        recipe: state.recipe.clone(),
        click: default_request_annotationAssistclick().expect("native seed default"),
        inverted: state.inverted,
        opacity: state.opacity,
    }
}
impl Editor {
    /// Remove the settled head and enable the next request.
    fn retire(&mut self) {
        self.queue.pop_front();
        self.delivery = Delivery::Ready;
    }
    /// Record an interruption only while a command remains queued.
    fn retain_stopped(&mut self, cause: Stop, retry: bool) {
        if !self.queue.is_empty() {
            self.delivery = Delivery::Stopped { cause, retry };
        }
    }
    /// Pause on failure unless cancellation is next in line.
    fn stop(&mut self, cause: Stop) {
        if self
            .queue
            .get(1)
            .is_some_and(|c| c.request.operation == AnnotationAssistOperation::Cancel)
        {
            self.retire();
        } else {
            self.retain_stopped(cause, false);
        }
    }
    /// Reset on source replacement and settle submitted revisions without replaying obsolete seed
    /// edits.
    pub(super) fn sync(&mut self, s: &AnnotationSnapshot) {
        // Recipe revisions settle commands within the same review source.
        let source = Some(AnnotationReviewTarget {
            reciperevision: 0,
            ..s.reviewtarget.clone()
        });
        if self.source != source {
            *self = Self {
                source,
                ..Default::default()
            };
            return;
        }
        if s.busy {
            return;
        }
        let Some(head) = self.queue.front() else {
            return;
        };
        let advanced = s.reviewtarget.reciperevision > head.request.target.reciperevision;
        match self.delivery {
            Delivery::Submitted {
                admission: Some(revision),
                ..
            } if s.uirevision > revision => {
                if advanced {
                    self.retire();
                } else {
                    self.stop(Stop::Refused);
                }
            }
            Delivery::Stopped { cause, .. }
                if s.reviewtarget.reciperevision != head.request.target.reciperevision
                    && (matches!(cause, Stop::Uncertain(_))
                        || matches!(cause, Stop::Refused)
                            && !matches!(
                                head.request.operation,
                                AnnotationAssistOperation::Preview
                                    | AnnotationAssistOperation::Cancel
                            )) =>
            {
                // This exact submitted target has executed or been superseded.
                // An undo from that revision must never consume a newer seed.
                self.retire();
                self.retain_stopped(Stop::Unsent, false);
            }
            Delivery::Stopped {
                cause: Stop::Uncertain(Some(admission)),
                retry,
            } if s.uirevision > admission => {
                // The recovered worker settled this admission without advancing its recipe.
                self.retain_stopped(Stop::Refused, retry);
            }
            _ => {}
        }
    }
    /// Preserve uncertain work and disarm pointer input on transport loss.
    pub(super) fn disconnect(&mut self) {
        let cause = match self.delivery {
            Delivery::Submitted { admission, .. } => Stop::Uncertain(admission),
            Delivery::Stopped { cause, .. } => cause,
            Delivery::Ready => Stop::Unsent,
        };
        self.retain_stopped(cause, false);
        self.release_pointer();
    }
    /// Return to navigation and clear the press latch.
    pub(super) fn release_pointer(&mut self) {
        self.tool = ClickTool::Navigate;
        self.pressed = false;
    }
    /// Apply admission or refusal only to the matching submission.
    pub(super) fn reply(&mut self, id: u64, admission: Option<u64>) {
        if let Delivery::Submitted { correlation, .. } = self.delivery
            && correlation == id
        {
            if admission.is_some() {
                self.delivery = Delivery::Submitted {
                    correlation,
                    admission,
                };
            } else {
                self.stop(Stop::Refused);
            }
        }
    }
    /// Track a sent correlation or stop the queue on refusal.
    pub(super) fn submitted(&mut self, id: Option<u64>) {
        if self.queue.is_empty() {
            return;
        }
        if let Some(correlation) = id {
            self.delivery = Delivery::Submitted {
                correlation,
                admission: None,
            };
        } else {
            self.stop(Stop::Refused);
        }
    }
    /// Prepare the head only for an idle training review eligible for dispatch.
    pub(super) fn next(&mut self, s: &AnnotationSnapshot) -> Option<AnnotationAssistRequest> {
        self.sync(s);
        if s.busy
            || s.trainingsource.is_none()
            || !matches!(
                self.delivery,
                Delivery::Ready | Delivery::Stopped { retry: true, .. }
            )
        {
            return None;
        }
        let head = self.queue.front_mut()?;
        head.prepare(s);
        Some(head.request.clone())
    }
    /// Reject stale targets and busy ordinary requests while preserving history order and
    /// prioritizing cancellation.
    pub(super) fn enqueue(
        &mut self,
        s: &AnnotationSnapshot,
        r: AnnotationAssistRequest,
    ) -> Option<Outcome> {
        self.sync(s);
        if r.target != s.reviewtarget {
            return None;
        }
        if r.operation == AnnotationAssistOperation::Cancel {
            if matches!(self.delivery, Delivery::Submitted { .. }) {
                self.queue.truncate(1);
            } else {
                self.queue.clear();
                self.delivery = Delivery::Ready;
            }
            self.release_pointer();
        } else if !matches!(
            r.operation,
            AnnotationAssistOperation::UndoSeed | AnnotationAssistOperation::RedoSeed
        ) && (!self.queue.is_empty() || s.busy)
        {
            return None;
        }
        self.queue.push_back(Command::new(r));
        Some(Outcome::PreviewQueued)
    }
    /// Request one new dispatch for a stopped command.
    pub(super) fn retry(&mut self) -> Option<Outcome> {
        let Delivery::Stopped { retry, .. } = &mut self.delivery else {
            return None;
        };
        if std::mem::replace(retry, true) {
            return None;
        }
        Some(Outcome::PreviewQueued)
    }
    /// Protect submitted and interrupted operations from further coalescing.
    fn protected_head(&self) -> bool {
        !matches!(self.delivery, Delivery::Ready)
    }
    /// Apply assistance input locally and compose pending previews behind any protected head.
    pub(super) fn edit(
        &mut self,
        s: &AnnotationSnapshot,
        m: image_assist::Message,
    ) -> Option<Outcome> {
        use image_assist::Message::*;
        self.sync(s);
        if s.trainingsource.is_none() {
            return None;
        }
        if !matches!(m, Edit(_))
            && let Some(command) = self.queue.back_mut()
        {
            command.slider = None;
        }
        match m {
            AdvancedColor(open) => {
                self.advanced_color = open;
                None
            }
            ClickTool(tool) => {
                self.tool = tool;
                self.pressed = false;
                None
            }
            Finish => None,
            Undo | Redo => {
                let op = if matches!(m, Undo) {
                    AnnotationAssistOperation::UndoSeed
                } else {
                    AnnotationAssistOperation::RedoSeed
                };
                self.enqueue(s, request(s, &s.assist, op))
            }
            Edit(change) => {
                // The delivered or refused head remains immutable. Later fields
                // compose on the native recipe when their own preview is sent.
                if self.queue.len() <= usize::from(self.protected_head())
                    || self
                        .queue
                        .back()
                        .is_none_or(|c| c.request.operation != AnnotationAssistOperation::Preview)
                {
                    self.queue.push_back(Command::new(request(
                        s,
                        &s.assist,
                        AnnotationAssistOperation::Preview,
                    )));
                }
                self.queue.back_mut().unwrap().edit(change);
                Some(Outcome::PreviewQueued)
            }
        }
    }
    /// Borrow native state or overlay pending changes since the most recent cancellation.
    fn displayed<'a>(
        &self,
        s: &'a AnnotationSnapshot,
    ) -> std::borrow::Cow<'a, AnnotationAssistState> {
        let mut state = std::borrow::Cow::Borrowed(&s.assist);
        for command in &self.queue {
            if command.request.operation == AnnotationAssistOperation::Cancel {
                state = std::borrow::Cow::Borrowed(&s.assist);
            } else if !command.fields.is_empty() {
                command.apply_fields(state.to_mut());
            }
        }
        state
    }
    /// Submit one seed or pick per new press against a matching idle draw.
    pub(super) fn gesture(
        &mut self,
        s: &AnnotationSnapshot,
        frame: &VisualFrame,
        g: SurfaceGesture,
    ) -> Option<Outcome> {
        if !g.sample.pressed || g.kind == SurfaceGestureKind::Cancel {
            self.pressed = false;
            return None;
        }
        if g.kind != SurfaceGestureKind::Pointer
            || std::mem::replace(&mut self.pressed, true)
            || s.busy
            || !self.queue.is_empty()
            || !annotation_draw_matches(frame, None)
        {
            return None;
        }
        let click = self.tool.interpret(g.sample)?;
        let op = if click.seed.is_some() {
            AnnotationAssistOperation::Seed
        } else {
            AnnotationAssistOperation::Pick
        };
        let mut r = request(s, &s.assist, op);
        if let Some(operation) = click.seed {
            r.click.operation = operation;
            r.click.shape = click.shape;
        }
        (r.click.x, r.click.y) = click.point;
        self.enqueue(s, r)
    }
    /// Render training review when available, retaining the displayed recipe and frame for
    /// subsequent actions.
    pub(super) fn view<'a>(&'a self, model: &'a ApplicationModel) -> Option<Element<'a, Message>> {
        let snapshot = model.annotation.snapshot.as_ref()?;
        let source = snapshot.trainingsource.as_ref()?;
        let target = &snapshot.reviewtarget;
        let state = self.displayed(snapshot);
        let drawn = crate::presentation_surface::drawn_annotation(None).is_some();
        let can_click = drawn && !snapshot.busy && self.queue.is_empty();
        let edit = image_assist::Editor {
            advanced_color: self.advanced_color,
            id: "annotation.review.assist".into(),
            recipe: &state.recipe,
            inverted: state.inverted,
            suppress: false,
            opacity: state.opacity,
            opacity_bounds: constraint_annotationassistrequestopacity(),
            opacity_enabled: true,
            tool: self.tool,
            can_click,
            can_redo: snapshot.assist.canredo,
        };
        let ready = snapshot.assist.preview
            && can_click
            && crate::presentation_surface::drawn_annotation(Some(target.reciperevision)).is_some();
        let blocked = self.queue.front().and_then(|head| match self.delivery {
            Delivery::Stopped { cause, retry } => Some(Interrupted {
                operation: head.request.operation,
                unsent: matches!(cause, Stop::Unsent),
                refused: matches!(cause, Stop::Refused),
                retry: !snapshot.busy && !retry,
            }),
            _ => None,
        });
        let count = snapshot.candidatecount;
        let current = model
            .annotation
            .selected_candidate
            .as_ref()
            .filter(|request| request.epoch == target.epoch && request.meaning == target.meaning)
            .map_or(0, |request| request.index.min(count.saturating_sub(1)));
        let candidate = model.annotation.candidate.as_ref().map(|result| {
            let facts = &result.candidate;
            Candidate {
                decision: &facts.decision,
                class_name: snapshot
                    .ui
                    .scene
                    .categories
                    .get(facts.decision.classreference as usize)
                    .map(|name| name.value.as_str()),
                proposal: coordinates(&facts.proposalxyxy),
                visible: coordinates(&facts.visiblexyxy),
            }
        });
        let save = &snapshot.trainingsave;
        let pending =
            save.generation > 0 && save.sample.disposition == LiveSampleDisposition::Pending;
        let uncertain =
            save.generation > 0 && save.sample.disposition == LiveSampleDisposition::Uncertain;
        let data = AnnotationReview {
            source,
            profile: source.crop.and_then(|_| {
                let region = &source.sampleregion;
                crate::view::shared::learning_profiles::for_crop(model, region.width, region.height)
                    .map(|profile| profile.label.as_str())
            }),
            target,
            count,
            current,
            previous: current.saturating_sub(1),
            next: current + 1,
            candidate,
            blocked,
            drawn,
            ready,
            preview: self.queue.is_empty() && !snapshot.busy,
            retry: blocked.is_some_and(|stopped| stopped.retry),
            back: true,
            cancel: true,
            publication: save,
            save: !source.destination.is_empty()
                && source.saveerror.is_empty()
                && !snapshot.busy
                && !pending
                && !uncertain,
            confirm: uncertain,
        };
        // Apply and preview must retain the displayed recipe and drawn image.
        // Capture them once across all modes, cloning only the requested one.
        let displayed = request(snapshot, &state, AnnotationAssistOperation::Preview);
        Some(site::view(&site::State::default(), &data, edit.view()).map(
            move |action| match action {
                Action::ReviewAssist(message) => Message::AssistEdit(message),
                Action::ReviewInspect(index) => {
                    Message::Review(ReviewAction::Inspect(AnnotationCandidateRequest {
                        epoch: target.epoch,
                        meaning: target.meaning,
                        index,
                    }))
                }
                Action::ReviewApply(application) => {
                    Message::Review(ReviewAction::Assist(AnnotationAssistRequest {
                        operation: AnnotationAssistOperation::Apply,
                        application,
                        ..displayed.clone()
                    }))
                }
                Action::ReviewPreview => Message::Review(ReviewAction::Assist(displayed.clone())),
                Action::ReviewRetry => Message::RetryAssist,
                Action::ReviewCancel => Message::CancelAssist,
                Action::ReviewBack => Message::ReturnLive,
                Action::ReviewSave => Message::Review(ReviewAction::Save(target.clone())),
                Action::ReviewConfirm => Message::Review(ReviewAction::Confirm(save.clone())),
            },
        ))
    }
    /// Discard unsent edits and enqueue cancellation after any submitted operation.
    pub(super) fn cancel(&mut self, s: &AnnotationSnapshot) -> Option<Outcome> {
        self.enqueue(s, request(s, &s.assist, AnnotationAssistOperation::Cancel))
    }
}

/// Borrowed training review controls and current publication evidence.
pub(crate) struct AnnotationReview<'a> {
    /// Capture and save facts retained with this sample.
    pub(crate) source: &'a VisualTrainingSource,
    /// Matching learning profile label for a known crop size.
    pub(crate) profile: Option<&'a str>,
    /// Exact sample and recipe revision used for review actions.
    pub(crate) target: &'a AnnotationReviewTarget,
    /// Number of candidates available for inspection.
    pub(crate) count: u32,
    /// Selected candidate index clamped to the current sample, defaulting to zero.
    pub(crate) current: u32,
    /// Preceding candidate index saturated at zero.
    pub(crate) previous: u32,
    /// Following candidate index, disabled by the template when it reaches the candidate count.
    pub(crate) next: u32,
    /// Inspection facts returned for the selected detection.
    pub(crate) candidate: Option<Candidate<'a>>,
    /// Interrupted operation and available recovery actions.
    pub(crate) blocked: Option<Interrupted>,
    /// An annotation frame is available for interaction.
    pub(crate) drawn: bool,
    /// An idle preview matches the drawn recipe revision with no pending commands.
    pub(crate) ready: bool,
    /// Allow preview requests when the worker and local queue are idle.
    pub(crate) preview: bool,
    /// Enable another attempt after an interruption while idle.
    pub(crate) retry: bool,
    /// Offer navigation back to live capture.
    pub(crate) back: bool,
    /// Expose cancellation of the current assistance operation.
    pub(crate) cancel: bool,
    /// Borrow the latest training save generation and disposition.
    pub(crate) publication: &'a AnnotationTrainingSave,
    /// Allow saving to a valid destination without pending or uncertain publication.
    pub(crate) save: bool,
    /// Offer confirmation of a previously uncertain training save.
    pub(crate) confirm: bool,
}

impl crate::studio::Page for AnnotationReview<'_> {
    /// Bind the training review template to annotation controls.
    const FEATURE: FeatureId = FeatureId::Annotate;
}

/// One way to apply the currently rendered mask.
pub(crate) struct Application {
    /// Generated operation for creating or modifying an annotation.
    pub(crate) mode: AnnotationMaskApplication,
    /// The displayed preview and target permit this operation.
    pub(crate) enabled: bool,
}

impl AnnotationReview<'_> {
    /// Require a category for mask creation and an object for other modes.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Application> {
        ANNOTATION_MASK_APPLICATION_VALUES
            .iter()
            .copied()
            .map(|mode| Application {
                mode,
                enabled: self.ready
                    && if mode == AnnotationMaskApplication::Create {
                        self.target.category.is_some()
                    } else {
                        self.target.object != 0
                    },
            })
    }
}

/// Decision and formatted geometry of an inspected detection.
pub(crate) struct Candidate<'a> {
    /// Model decision borrowed from the returned candidate.
    pub(crate) decision: &'a LiveDecision,
    /// Catalog label when the class reference resolves.
    pub(crate) class_name: Option<&'a str>,
    /// Proposed box coordinates before visibility clipping.
    pub(crate) proposal: String,
    /// Candidate box coordinates after visibility clipping.
    pub(crate) visible: String,
}

/// Recovery controls for the retained head of the queue.
#[derive(Clone, Copy)]
pub(crate) struct Interrupted {
    /// Assistance action awaiting resolution.
    pub(crate) operation: AnnotationAssistOperation,
    /// The pending operation was never submitted.
    pub(crate) unsent: bool,
    /// The submission was rejected or failed to advance its recipe.
    pub(crate) refused: bool,
    /// The worker is idle with no retry already scheduled.
    retry: bool,
}

/// Format four coordinates to two decimals, labeling missing or nonfinite values unavailable.
fn coordinates(values: &[Option<f32>; 4]) -> String {
    use std::fmt::Write as _;
    let mut text = String::with_capacity(48);
    for value in values {
        if !text.is_empty() {
            text.push_str(", ");
        }
        if let Some(value) = value.filter(|value| value.is_finite()) {
            let _ = write!(text, "{value:.2}");
        } else {
            text.push_str("unavailable");
        }
    }
    text
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view::annotation::{Component, tests::Controls};

    fn held_review() -> ApplicationModel {
        let mut model = crate::view_model::test_support::bootstrapped();
        let live = model.live_snapshot.as_ref().unwrap();
        let s = model.annotation.snapshot.as_mut().unwrap();
        s.busy = false;
        s.trainingsource = Some(VisualTrainingSource {
            document: crate::generated::default_request_upscaleStartdocument().unwrap(),
            frame: default_request_annotationConfirmTrainingSamplesample()
                .unwrap()
                .frame,
            model: 1,
            hold: 2,
            policyrevision: 1,
            settingsversion: 1,
            editrevision: 1,
            capture: default_livepolicyregion().unwrap().binding,
            crop: None,
            sampleregion: default_livepolicyregion().unwrap().binding.sampled,
            original: None,
            artifact: String::new(),
            destination: String::new(),
            bin: String::new(),
            size: live.savegeometry.size,
            target: live.savegeometry.extent.clone(),
            resize: live.savegeometry.resize,
            saveerror: String::new(),
            classdomain: live.catalog.domain,
        });
        model
    }

    fn held_source() -> AnnotationSnapshot {
        held_review().annotation.snapshot.unwrap()
    }

    #[test]
    fn proposal_buttons_keep_the_held_identity_and_stop_at_both_ends() {
        use crate::view_model::test_support::annotation_candidate;
        let mut model = held_review();
        let editor = Editor::default();
        let mut controls = Controls::new(265.0);
        let previous = "annotation.review.previous";
        let inspect = "annotation.review.inspect";
        let next = "annotation.review.next";
        let empty = controls.inspect(editor.view(&model).unwrap());
        assert!(empty.region_order(&[previous, inspect, next]).is_empty());
        assert!(matches!(
            controls.click(editor.view(&model).unwrap(), "annotation.review.return"),
            Some(Message::ReturnLive)
        ));
        let snapshot = model.annotation.snapshot.as_mut().unwrap();
        snapshot.inputdocumentepoch = 4;
        snapshot.reviewtarget.epoch = 4;
        snapshot.reviewtarget.meaning = 17;
        snapshot.candidatecount = 3;
        let mut click =
            |model: &ApplicationModel, id: &str| controls.click(editor.view(model).unwrap(), id);
        assert!(click(&model, previous).is_none());
        for (id, index) in [(next, 1), (next, 2), (inspect, 2), (previous, 1)] {
            let Some(Message::Review(ReviewAction::Inspect(request))) = click(&model, id) else {
                panic!("missing proposal request from {id}");
            };
            assert_eq!(request, annotation_candidate(4, 17, index).request);
            model.annotation.select_candidate(request);
            if index == 2 {
                assert!(click(&model, next).is_none());
            }
        }
    }

    #[test]
    fn review_buttons_retry_the_preview_and_send_the_waiting_cancel_once() {
        let mut model = held_review();
        let snapshot = model.annotation.snapshot.as_mut().unwrap();
        snapshot.reviewtarget.reciperevision = 3;
        snapshot.assist.opacity = 0.375;
        snapshot.assist.inverted = true;
        let mut page = Component::default();
        page.rebase(&model);
        let mut controls = Controls::new(265.0);
        let mut settings = crate::view::settings::installed_settings_model();
        let mut click =
            |page: &mut Component, model: &mut ApplicationModel, id: &str, label: &str| {
                let panel = controls.inspect(page.review.view(model).unwrap());
                assert_eq!(panel.text_under(id), Some(label));
                let message = controls.click(page.review.view(model).unwrap(), id);
                if let Some(event) = &message {
                    assert!(matches!(
                        page.update(model, &mut settings, event.clone()).unwrap(),
                        Some(Outcome::PreviewQueued)
                    ));
                }
                message
            };
        let preview = "annotation.review.preview";
        let Some(Message::Review(ReviewAction::Assist(request))) =
            click(&mut page, &mut model, preview, "Preview selection")
        else {
            panic!("missing held preview");
        };
        let snapshot = model.annotation.snapshot.as_ref().unwrap();
        assert_eq!(request.operation, AnnotationAssistOperation::Preview);
        assert_eq!(request.target, snapshot.reviewtarget);
        assert_eq!(request.recipe, snapshot.assist.recipe);
        assert_eq!((request.inverted, request.opacity), (true, 0.375));
        assert_eq!(page.next_assist(&model), Some(request.clone()));
        page.assist_sent(None);
        assert!(page.next_assist(&model).is_none());
        model.annotation.snapshot.as_mut().unwrap().busy = true;
        assert!(click(&mut page, &mut model, preview, "Retry Preview").is_none());
        model.annotation.snapshot.as_mut().unwrap().busy = false;
        assert!(matches!(
            click(&mut page, &mut model, preview, "Retry Preview"),
            Some(Message::RetryAssist)
        ));
        assert!(click(&mut page, &mut model, preview, "Retry Preview").is_none());
        assert_eq!(page.next_assist(&model), Some(request));
        page.assist_sent(Some(51));
        assert!(click(&mut page, &mut model, preview, "Preview selection").is_none());
        assert!(matches!(
            click(
                &mut page,
                &mut model,
                "annotation.review.cancel",
                "Cancel selection"
            ),
            Some(Message::CancelAssist)
        ));
        assert!(page.next_assist(&model).is_none());

        // Recovery observes the accepted preview. The queued cancellation now
        // needs an explicit Send against the advanced recipe.
        page.assist_disconnected();
        let snapshot = model.annotation.snapshot.as_mut().unwrap();
        snapshot.reviewtarget.reciperevision += 1;
        snapshot.uirevision += 1;
        snapshot.revision = snapshot.uirevision;
        page.rebase(&model);
        assert!(page.next_assist(&model).is_none());
        assert!(matches!(
            click(&mut page, &mut model, preview, "Send Cancel"),
            Some(Message::RetryAssist)
        ));
        assert!(click(&mut page, &mut model, preview, "Send Cancel").is_none());
        let cancel = page.next_assist(&model).unwrap();
        assert_eq!(cancel.operation, AnnotationAssistOperation::Cancel);
        assert_eq!(
            cancel.target,
            model.annotation.snapshot.as_ref().unwrap().reviewtarget
        );
    }

    #[test]
    fn uncertain_publication_checks_the_original_receipt_and_blocks_a_new_save() {
        let mut model = held_review();
        let editor = Editor::default();
        let mut controls = Controls::new(265.0);
        let save = "annotation.review.save";
        let confirm = "annotation.review.confirm";
        assert!(controls.click(editor.view(&model).unwrap(), save).is_none());
        let snapshot = model.annotation.snapshot.as_mut().unwrap();
        snapshot.trainingsource.as_mut().unwrap().destination = "/samples".into();
        snapshot.reviewtarget.revision = 12;
        let target = snapshot.reviewtarget.clone();
        assert!(matches!(
            controls.click(editor.view(&model).unwrap(), save),
            Some(Message::Review(ReviewAction::Save(request))) if request == target
        ));
        let receipt = &mut model.annotation.snapshot.as_mut().unwrap().trainingsave;
        receipt.generation = 3;
        receipt.epoch = 1;
        receipt.revision = 9;
        receipt.sample.segment = 5;
        receipt.sample.ordinal = 8;
        receipt.sample.origin = LiveSampleOrigin::Reviewed;
        receipt.sample.disposition = LiveSampleDisposition::Pending;
        let pending = controls.inspect(editor.view(&model).unwrap());
        assert!(pending.region_width(confirm).is_none());
        assert!(controls.click(editor.view(&model).unwrap(), save).is_none());

        let receipt = &mut model.annotation.snapshot.as_mut().unwrap().trainingsave;
        receipt.sample.disposition = LiveSampleDisposition::Uncertain;
        let original = receipt.clone();
        let panel = controls.inspect(editor.view(&model).unwrap());
        assert_eq!(
            panel.text_under(confirm),
            Some("Check original publication")
        );
        assert!(controls.click(editor.view(&model).unwrap(), save).is_none());
        assert!(matches!(
            controls.click(editor.view(&model).unwrap(), confirm),
            Some(Message::Review(ReviewAction::Confirm(request))) if request == original
        ));
    }

    #[test]
    fn review_recipe_toggle_delivers_its_typed_action_from_the_whole_row() {
        let model = held_review();
        let editor = Editor::default();
        image_assist::check_toggle_input(
            editor.view(&model).expect("held sample controls"),
            "annotation.review.assist.color".into(),
            910.0,
            true,
            |message| {
                matches!(
                    message,
                    Message::AssistEdit(image_assist::Message::Edit(image_assist::Change::Recipe(
                        image_assist::RecipeEdit::ColorEnabled(_)
                    )))
                )
            },
        );
    }

    #[test]
    fn queued_fields_follow_the_native_pick_and_current_seed_order() {
        let mut s = held_source();
        s.reviewtarget.reciperevision = 3;
        s.assist.recipe.seeds.push(AssistSeed {
            operation: AssistSeedOperation::Subtract,
            x: 2,
            y: 4,
            shape: AssistSeedShape::Connected,
        });
        let mut editor = Editor::default();
        editor.enqueue(&s, request(&s, &s.assist, AnnotationAssistOperation::Pick));
        let pick = editor.next(&s).unwrap();
        assert_eq!(pick.operation, AnnotationAssistOperation::Pick);
        assert_eq!(pick.target, s.reviewtarget);
        editor.submitted(Some(51));
        use image_assist::{Change, RecipeEdit};
        let tolerance = |channel, value| {
            Change::Recipe(RecipeEdit::Tolerance(
                AssistColorMember::OuterPlus,
                channel,
                value,
            ))
        };
        let hue = |value| tolerance(AnnotationColorChannel::Hue, value);
        let saturation = tolerance(AnnotationColorChannel::Saturation, 0.4);
        let connected = Change::Recipe(RecipeEdit::Connected(true));
        for field in [
            hue(8.0),
            hue(10.0),
            saturation,
            hue(20.0),
            connected,
            hue(25.0),
            Change::Opacity(0.25),
            hue(30.0),
        ] {
            editor.edit(&s, image_assist::Message::Edit(field));
        }
        editor.edit(&s, image_assist::Message::Finish);
        editor.edit(&s, image_assist::Message::Edit(hue(33.0)));
        assert_eq!(
            editor.queue.back().unwrap().fields,
            [
                hue(10.0),
                saturation,
                hue(20.0),
                connected,
                hue(25.0),
                Change::Opacity(0.25),
                hue(30.0),
                hue(33.0),
            ]
        );
        editor.reply(51, Some(s.uirevision + 1));
        s.uirevision += 2;
        s.reviewtarget.reciperevision += 1;
        s.assist.recipe.color.swatch.hue = 85.0;
        s.assist.swatch = Some(s.assist.recipe.color.swatch.clone());
        let next = editor.next(&s).unwrap();
        assert_eq!(next.operation, AnnotationAssistOperation::Preview);
        assert_eq!(next.target, s.reviewtarget);
        assert_ne!(next.target.reciperevision, pick.target.reciperevision);
        assert_eq!(next.recipe.color.swatch, s.assist.recipe.color.swatch);
        assert_eq!(next.recipe.seeds, s.assist.recipe.seeds);
        assert!(next.recipe.connected);
        assert_eq!(next.recipe.color.outerplus.saturation, 0.4);
        assert_eq!(
            (next.opacity, next.recipe.color.outerplus.hue),
            (0.25, 33.0)
        );
        assert_eq!(
            editor.displayed(&s).recipe.color.swatch,
            s.assist.recipe.color.swatch
        );
        s.reviewtarget.object ^= 1;
        assert!(editor.next(&s).is_none());
        assert_eq!(editor.displayed(&s).as_ref(), &s.assist);
    }

    #[test]
    fn recovered_undo_cannot_consume_a_second_seed() {
        let mut s = held_source();
        s.assist.recipe.seeds = (1..=2)
            .map(|x| AssistSeed {
                operation: AssistSeedOperation::Add,
                x,
                y: 3,
                shape: AssistSeedShape::Connected,
            })
            .collect();
        let mut editor = Editor::default();
        editor.edit(&s, image_assist::Message::Undo);
        assert_eq!(
            editor.next(&s).unwrap().operation,
            AnnotationAssistOperation::UndoSeed
        );
        editor.submitted(Some(9));
        editor.disconnect();
        s.assist.recipe.seeds.pop();
        s.reviewtarget.reciperevision += 1;
        editor.edit(
            &s,
            image_assist::Message::Edit(image_assist::Change::Opacity(0.8)),
        );
        let next = editor.next(&s).unwrap();
        assert_eq!(next.operation, AnnotationAssistOperation::Preview);
        assert_eq!(next.recipe.seeds, s.assist.recipe.seeds);
        assert_eq!(next.recipe.seeds.len(), 1);
    }

    #[test]
    fn later_slider_input_leaves_a_refused_head_for_explicit_retry() {
        let mut s = held_source();
        s.assist.recipe.seeds.push(AssistSeed {
            operation: AssistSeedOperation::Add,
            x: 1,
            y: 2,
            shape: AssistSeedShape::Connected,
        });
        let mut editor = Editor::default();
        editor.edit(&s, image_assist::Message::Undo);
        let undo = editor.next(&s).unwrap();
        editor.submitted(None);
        editor.edit(
            &s,
            image_assist::Message::Edit(image_assist::Change::Opacity(0.6)),
        );
        assert_eq!(editor.displayed(&s).opacity, 0.6);
        assert!(editor.next(&s).is_none());
        assert!(editor.retry().is_some() && editor.retry().is_none());
        assert_eq!(editor.next(&s).unwrap(), undo);
        editor.submitted(Some(13));
        editor.reply(13, Some(s.uirevision + 1));
        s.uirevision += 2;
        s.reviewtarget.reciperevision += 1;
        s.assist.recipe.seeds.clear();
        let preview = editor.next(&s).unwrap();
        assert_eq!(preview.operation, AnnotationAssistOperation::Preview);
        assert_eq!(preview.opacity, 0.6);
        assert!(preview.recipe.seeds.is_empty());
    }
    #[test]
    fn cancel_waits_for_both_the_preview_admission_and_its_terminal_revision() {
        for reply_first in [false, true] {
            let mut model = crate::view_model::test_support::bootstrapped();
            let s = model.annotation.snapshot.as_mut().unwrap();
            let mut editor = Editor::default();
            editor.sync(s);
            editor.enqueue(s, request(s, &s.assist, AnnotationAssistOperation::Preview));
            editor.submitted(Some(31));
            editor.cancel(s);
            if reply_first {
                editor.reply(31, Some(70));
            }
            s.busy = false;
            s.uirevision = 71;
            s.reviewtarget.reciperevision += 1;
            editor.sync(s);
            if !reply_first {
                assert!(matches!(editor.delivery, Delivery::Submitted { .. }));
                editor.reply(31, Some(70));
                editor.sync(s);
            }
            assert!(matches!(editor.delivery, Delivery::Ready));
            assert_eq!(
                editor.queue.front().unwrap().request.operation,
                AnnotationAssistOperation::Cancel
            );
            editor.submitted(None);
            editor.reply(31, None);
            assert!(editor.retry().is_some() && editor.retry().is_none());
            editor.submitted(Some(32));
            editor.reply(31, None);
            assert!(matches!(
                editor.delivery,
                Delivery::Submitted {
                    correlation: 32,
                    ..
                }
            ));
        }
    }
}
