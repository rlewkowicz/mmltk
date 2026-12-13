use super::{Message, Outcome, ReviewAction};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::presentation_surface::{SurfaceGesture, SurfaceGestureKind, annotation_draw_matches};
use crate::view::shared::{
    controls::{choice, grid},
    image_assist::{self, ClickTool},
    status_text,
};
use crate::view_model::ApplicationModel;
use iced::widget::{column, text};
use std::collections::VecDeque;

#[derive(Default)]
pub(super) struct Editor {
    advanced_color: bool,
    source: Option<(u64, u64, u64, u64, Option<u16>)>,
    queue: VecDeque<Command>,
    delivery: Delivery,
    pub(super) tool: ClickTool,
    pressed: bool,
}

struct Command {
    request: AnnotationAssistRequest,
    fields: Vec<image_assist::Change>,
    slider: Option<image_assist::Slider>,
}

impl Command {
    fn new(request: AnnotationAssistRequest) -> Self {
        Self {
            request,
            fields: Vec::new(),
            slider: None,
        }
    }
    fn edit(&mut self, change: image_assist::Change) {
        let slider = change.slider();
        if slider.is_some() && slider == self.slider {
            self.fields.pop();
        }
        self.slider = slider;
        self.fields.push(change);
    }
    fn apply_fields(&self, state: &mut AnnotationAssistState) {
        for field in &self.fields {
            match field {
                image_assist::Change::Recipe(edit) => edit.apply(&mut state.recipe),
                image_assist::Change::Opacity(value) => state.opacity = *value,
                image_assist::Change::Invert(value) => state.inverted = *value,
            }
        }
    }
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
                self.request.drawn = crate::generated::default_request_annotationAssistdrawn()
                    .expect("native assist frame default");
            }
            _ => {} // Physical clicks and Apply keep their original drawn target.
        }
    }
}

#[derive(Clone, Copy)]
enum Stop {
    Refused,
    Uncertain(Option<u64>),
    Unsent,
}

#[derive(Clone, Copy, Default)]
enum Delivery {
    #[default]
    Ready,
    Submitted {
        correlation: u64,
        admission: Option<u64>,
    },
    Stopped {
        cause: Stop,
        retry: bool,
    },
}

fn source(s: &AnnotationSnapshot) -> (u64, u64, u64, u64, Option<u16>) {
    let t = &s.reviewtarget;
    (t.epoch, t.meaning, t.revision, t.object, t.category)
}
fn request(
    s: &AnnotationSnapshot,
    state: &AnnotationAssistState,
    operation: AnnotationAssistOperation,
) -> AnnotationAssistRequest {
    AnnotationAssistRequest {
        target: s.reviewtarget.clone(),
        drawn: crate::presentation_surface::drawn_annotation(None).unwrap_or_else(|| {
            crate::generated::default_request_annotationAssistdrawn()
                .expect("native assist frame default")
        }),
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
    fn retire(&mut self) {
        self.queue.pop_front();
        self.delivery = Delivery::Ready;
    }
    fn stop(&mut self, cause: Stop) {
        if self
            .queue
            .get(1)
            .is_some_and(|c| c.request.operation == AnnotationAssistOperation::Cancel)
        {
            self.retire();
        } else {
            self.delivery = Delivery::Stopped {
                cause,
                retry: false,
            };
        }
    }
    pub(super) fn sync(&mut self, s: &AnnotationSnapshot) {
        if self.source != Some(source(s)) {
            *self = Self {
                source: Some(source(s)),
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
                if !self.queue.is_empty() {
                    self.delivery = Delivery::Stopped {
                        cause: Stop::Unsent,
                        retry: false,
                    };
                }
            }
            Delivery::Stopped {
                cause: Stop::Uncertain(Some(admission)),
                retry,
            } if s.uirevision > admission => {
                // The recovered worker settled this admission without advancing its recipe.
                self.delivery = Delivery::Stopped {
                    cause: Stop::Refused,
                    retry,
                };
            }
            _ => {}
        }
    }
    pub(super) fn disconnect(&mut self) {
        let cause = match self.delivery {
            Delivery::Submitted { admission, .. } => Stop::Uncertain(admission),
            Delivery::Stopped { cause, .. } => cause,
            Delivery::Ready => Stop::Unsent,
        };
        if !self.queue.is_empty() {
            self.delivery = Delivery::Stopped {
                cause,
                retry: false,
            };
        }
        self.release_pointer();
    }
    pub(super) fn release_pointer(&mut self) {
        self.tool = ClickTool::Navigate;
        self.pressed = false;
    }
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
    pub(super) fn retry(&mut self) -> Option<Outcome> {
        let Delivery::Stopped { retry, .. } = &mut self.delivery else {
            return None;
        };
        if std::mem::replace(retry, true) {
            return None;
        }
        Some(Outcome::PreviewQueued)
    }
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
                let reserved = usize::from(!matches!(self.delivery, Delivery::Ready));
                if self.queue.len() <= reserved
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
        let op = match self.tool {
            ClickTool::Navigate => return None,
            ClickTool::Pick => AnnotationAssistOperation::Pick,
            ClickTool::Seed(_) | ClickTool::Brush(_) => AnnotationAssistOperation::Seed,
        };
        let mut r = request(s, &s.assist, op);
        if let ClickTool::Seed(mode) | ClickTool::Brush(mode) = self.tool {
            r.click.operation = mode;
            r.click.shape = if matches!(self.tool, ClickTool::Brush(_)) {
                AssistSeedShape::Brush
            } else {
                AssistSeedShape::Connected
            };
        }
        r.click.x = g.sample.content_x as u32;
        r.click.y = g.sample.content_y as u32;
        self.enqueue(s, r)
    }
    pub(super) fn view<'a>(&'a self, model: &'a ApplicationModel) -> Element<'a, Message> {
        let Some(s) = &model.annotation.snapshot else {
            return column![].into();
        };
        let Some(src) = &s.trainingsource else {
            return column![].into();
        };
        let t = &s.reviewtarget;
        let display = self.displayed(s);
        let state = display.as_ref();
        let drawn = crate::presentation_surface::drawn_annotation(None).is_some();
        let can_click = drawn && !s.busy && self.queue.is_empty();
        let mut content = column![
            status_text(format!(
                "Capture {}/{} · model {} · {:?} · {} × {}",
                src.frame.session,
                src.frame.sequence,
                src.model,
                src.classdomain,
                src.capture.sampled.width,
                src.capture.sampled.height
            )),
            status_text(src.artifact.as_str()),
            choice(
                "annotation.review.return".into(),
                "Return to Live",
                false,
                Some(Message::ReturnLive)
            ),
            text(format!("{} raw proposals", s.candidatecount)),
            status_text(format!(
                "Document {} · selection {} · recipe {}",
                t.revision, t.object, t.reciperevision
            ))
        ]
        .spacing(6);
        if s.candidatecount > 0 {
            let current = model
                .annotation
                .selected_candidate
                .as_ref()
                .filter(|r| r.epoch == t.epoch && r.meaning == t.meaning)
                .map_or(0, |r| r.index.min(s.candidatecount - 1));
            let inspect = |i| {
                Message::Review(ReviewAction::Inspect(AnnotationCandidateRequest {
                    epoch: t.epoch,
                    meaning: t.meaning,
                    index: i,
                }))
            };
            content = content.push(grid(140.0, 3).extend([
                choice(
                    "annotation.review.previous".into(),
                    "Previous",
                    false,
                    current.checked_sub(1).map(inspect),
                ),
                choice(
                    "annotation.review.inspect".into(),
                    format!("Inspect {}", current + 1),
                    false,
                    Some(inspect(current)),
                ),
                choice(
                    "annotation.review.next".into(),
                    "Next",
                    false,
                    (current + 1 < s.candidatecount).then(|| inspect(current + 1)),
                ),
            ]));
        }
        if let Some(c) = &model.annotation.candidate {
            let f = &c.candidate;
            let d = &f.decision;
            let coordinates = |coords: &[Option<f32>; 4]| {
                coords
                    .iter()
                    .map(|v| {
                        v.filter(|v| v.is_finite())
                            .map_or_else(|| "unavailable".into(), |x| format!("{x:.2}"))
                    })
                    .collect::<Vec<_>>()
                    .join(", ")
            };
            let class = match src.classdomain {
                ClassReferenceDomain::RawOutputSlot => {
                    format!("Raw output slot {}", d.classreference)
                }
                ClassReferenceDomain::Foreground => {
                    s.ui.scene
                        .categories
                        .get(d.classreference as usize)
                        .map_or_else(
                            || format!("Class {}", d.classreference),
                            |name| name.value.clone(),
                        )
                }
            };
            content = content
                .push(status_text(format!(
                    "{class} · region {} proposal {} · {}",
                    d.region,
                    d.candidate,
                    crate::view::live::classes::decision(d)
                )))
                .push(status_text(format!(
                    "Pre-clip XYXY [{}] · visible XYXY [{}]",
                    coordinates(&f.proposalxyxy),
                    coordinates(&f.visiblexyxy)
                )));
        }
        let edit = image_assist::Editor {
            advanced_color: self.advanced_color,
            id: "annotation.review.assist".into(),
            recipe: &state.recipe,
            inverted: state.inverted,
            opacity: state.opacity,
            opacity_bounds: constraint_annotationassistrequestopacity(),
            opacity_enabled: true,
            tool: self.tool,
            can_click,
            can_redo: s.assist.canredo,
        };
        content = content.push(edit.view().map(Message::AssistEdit));
        let ready = s.assist.preview
            && can_click
            && crate::presentation_surface::drawn_annotation(Some(t.reciperevision)).is_some();
        let mut apply = grid(105.0, 4);
        for &mode in ANNOTATION_MASK_APPLICATION_VALUES {
            let available = ready
                && (if mode == AnnotationMaskApplication::Create {
                    t.category.is_some()
                } else {
                    t.object != 0
                });
            let mut r = request(s, state, AnnotationAssistOperation::Apply);
            r.application = mode;
            apply = apply.push(choice(
                format!("annotation.review.apply.{mode:?}"),
                format!("{mode:?}"),
                false,
                available.then(|| Message::Review(ReviewAction::Assist(r))),
            ));
        }
        let blocked = self.queue.front().and_then(|head| match self.delivery {
            Delivery::Stopped { cause, retry } => Some((head.request.operation, cause, retry)),
            _ => None,
        });
        let preview = if let Some((operation, cause, retry)) = blocked {
            let verb = if matches!(cause, Stop::Unsent) {
                "Send"
            } else {
                "Retry"
            };
            choice(
                "annotation.review.preview".into(),
                format!("{verb} {operation:?}"),
                false,
                (!s.busy && !retry).then_some(Message::RetryAssist),
            )
        } else {
            choice(
                "annotation.review.preview".into(),
                "Preview selection",
                false,
                (self.queue.is_empty() && !s.busy).then(|| {
                    Message::Review(ReviewAction::Assist(request(
                        s,
                        state,
                        AnnotationAssistOperation::Preview,
                    )))
                }),
            )
        };
        content = content.push(preview).push(apply).push(choice(
            "annotation.review.cancel".into(),
            "Cancel selection",
            false,
            Some(Message::CancelAssist),
        ));
        if !ready {
            content = content.push(text(if !drawn {
                "Waiting for the reviewed image to be drawn"
            } else {
                "Preview the current selection before applying it"
            }));
        }
        if ready && t.object == 0 {
            content = content.push(text(
                "Select an object to replace, add or subtract its mask",
            ));
        }
        if ready && t.category.is_none() {
            content = content.push(text("Select a class to create a mask"));
        }
        let save = &s.trainingsave;
        let pending =
            save.generation > 0 && save.sample.disposition == LiveSampleDisposition::Pending;
        let uncertain =
            save.generation > 0 && save.sample.disposition == LiveSampleDisposition::Uncertain;
        content = content
            .push(status_text(format!(
                "Training destination · {} · {} × {} · {:?}",
                src.destination, src.target.width, src.target.height, src.resize
            )))
            .push(choice(
                "annotation.review.save".into(),
                "Save reviewed training sample",
                false,
                (!src.destination.is_empty()
                    && src.saveerror.is_empty()
                    && !s.busy
                    && !pending
                    && !uncertain)
                    .then(|| Message::Review(ReviewAction::Save(t.clone()))),
            ));
        if let Some((operation, cause, _)) = blocked {
            let detail = match cause {
                Stop::Refused => "was refused",
                Stop::Uncertain(_) => "lost its delivery confirmation",
                Stop::Unsent => "is waiting for delivery",
            };
            content = content.push(status_text(format!(
                "{operation:?} {detail}. Later changes are retained."
            )));
        }
        if !src.saveerror.is_empty() {
            content = content.push(status_text(src.saveerror.as_str()));
        }
        if save.generation != 0 {
            content = content.push(status_text(format!(
                "{:?} · segment {} · #{} · {} · {}",
                save.sample.disposition,
                save.sample.segment,
                save.sample.ordinal,
                save.sample.path,
                save.detail
            )));
        }
        if uncertain {
            content = content.push(choice(
                "annotation.review.confirm".into(),
                "Check original publication",
                false,
                Some(Message::Review(ReviewAction::Confirm(save.clone()))),
            ));
        }
        crate::view::shared::card("Review held sample", "", content)
    }
    pub(super) fn cancel(&mut self, s: &AnnotationSnapshot) -> Option<Outcome> {
        self.enqueue(s, request(s, &s.assist, AnnotationAssistOperation::Cancel))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn held_source() -> AnnotationSnapshot {
        let mut model = crate::view_model::test_support::bootstrapped();
        let live = model.live_snapshot.take().unwrap();
        let mut s = model.annotation.snapshot.take().unwrap();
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
            original: None,
            artifact: String::new(),
            destination: String::new(),
            bin: String::new(),
            size: live.savegeometry.size,
            target: live.savegeometry.extent,
            resize: live.savegeometry.resize,
            saveerror: String::new(),
            classdomain: live.catalog.domain,
        });
        s
    }

    #[test]
    fn review_recipe_toggle_delivers_its_typed_action_from_the_whole_row() {
        let mut model = crate::view_model::test_support::bootstrapped();
        model.annotation.snapshot = Some(held_source());
        let editor = Editor::default();
        image_assist::check_toggle_input(
            editor.view(&model),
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
        s.assist.recipe.seeds.push(AssistSeed {
            operation: AssistSeedOperation::Subtract,
            x: 2,
            y: 4,
            shape: AssistSeedShape::Connected,
        });
        let mut editor = Editor::default();
        editor.enqueue(&s, request(&s, &s.assist, AnnotationAssistOperation::Pick));
        assert_eq!(
            editor.next(&s).unwrap().operation,
            AnnotationAssistOperation::Pick
        );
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
