//! Reveal a widget through its measured scroll ancestors, from the innermost out.
use iced::advanced::widget::{self, Id, Operation, operation::Outcome};
use iced::widget::operation::AbsoluteOffset;
use iced::{Rectangle, Task, Vector};
use iced_runtime::futures::MaybeSend;

#[derive(Debug, Clone)]
pub(crate) struct ScrollClip {
    pub(crate) id: Option<Id>,
    pub(crate) bounds: Rectangle,
}

#[derive(Debug, Clone)]
pub(crate) struct ControlBounds {
    pub(crate) target: Rectangle,
    pub(crate) input_area: Option<widget::operation::InputArea>,
    pub(crate) root: Rectangle,
    /// Outermost first. Anonymous scrollers clip their children too.
    pub(crate) ancestors: Vec<ScrollClip>,
}

impl ControlBounds {
    pub(crate) fn named_clip(&self, id: &'static str) -> Option<Rectangle> {
        self.ancestors
            .iter()
            .find(|pane| pane.id.as_ref() == Some(&Id::new(id)))
            .map(|pane| pane.bounds)
    }

    pub(crate) fn viewport(&self) -> Option<Rectangle> {
        self.ancestors
            .iter()
            .try_fold(self.root, |clip, pane| clip.intersection(&pane.bounds))
            .filter(|clip| clip.width > 0.0 && clip.height > 0.0)
    }

    // An enclosing addressable scroller can move this pane later. An anonymous
    // enclosure moves with it, so only their common area can expose a child.
    fn reveal_clip(&self, depth: usize) -> Option<Rectangle> {
        let mut clip = self.ancestors[depth].bounds;
        for parent in self.ancestors[..depth].iter().rev() {
            if parent.id.is_some() {
                return Some(clip);
            }
            clip = clip.intersection(&parent.bounds)?;
        }
        clip.intersection(&self.root)
    }

    pub(crate) fn visible(&self) -> Option<Rectangle> {
        self.target.intersection(&self.viewport()?)
    }
}

pub(crate) struct FindControl {
    target: Id,
    root: Option<Rectangle>,
    found: Option<ControlBounds>,
    translation: Vector,
    ancestors: Vec<ScrollClip>,
    pending: Option<(ScrollClip, Vector)>,
}

impl FindControl {
    pub(crate) fn new(target: Id) -> Self {
        Self {
            target,
            root: None,
            found: None,
            translation: Vector::ZERO,
            ancestors: Vec::new(),
            pending: None,
        }
    }

    fn capture(&mut self, id: Option<&Id>, bounds: Rectangle) {
        // The application's outer stack reports the logical window before
        // traversing the page, modal layers and overlays.
        let root = *self.root.get_or_insert(bounds);
        if id == Some(&self.target) {
            self.found = Some(ControlBounds {
                target: bounds - self.translation,
                input_area: None,
                root,
                ancestors: self.ancestors.clone(),
            });
        }
    }
}

impl Operation<Option<ControlBounds>> for FindControl {
    fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn Operation<Option<ControlBounds>>)) {
        if let Some((pane, offset)) = self.pending.take() {
            let parent = self.translation;
            self.translation += offset;
            self.ancestors.push(pane);
            operate(self);
            self.ancestors.pop();
            self.translation = parent;
        } else {
            operate(self);
        }
    }

    fn container(&mut self, id: Option<&Id>, bounds: Rectangle) {
        self.capture(id, bounds);
    }

    fn scrollable(
        &mut self,
        id: Option<&Id>,
        bounds: Rectangle,
        _content_bounds: Rectangle,
        translation: Vector,
        _state: &mut dyn widget::operation::Scrollable,
    ) {
        self.capture(id, bounds);
        self.pending = Some((
            ScrollClip {
                id: id.cloned(),
                bounds: bounds - self.translation,
            },
            translation,
        ));
    }

    fn field(&mut self, id: Option<&Id>, bounds: Rectangle, field: widget::operation::Field<'_>) {
        if let widget::operation::Field::InputArea(area) = field {
            if id == Some(&self.target)
                && let Some(found) = &mut self.found
            {
                found.input_area = Some(area.translated(-self.translation));
            }
        } else {
            self.capture(id, bounds);
        }
    }

    fn finish(&self) -> Outcome<Option<ControlBounds>> {
        Outcome::Some(self.found.clone())
    }
}

pub(crate) fn measure_control(control: Id) -> Task<Option<ControlBounds>> {
    widget::operate(FindControl::new(control))
}

pub(crate) fn reveal_focused_in<T: MaybeSend + 'static>(panes: &'static [&'static str]) -> Task<T> {
    widget::operate(widget::operation::focusable::find_focused()).then(move |id| {
        measure_control(id.clone()).and_then(move |bounds| {
            crate::integration_control::report_focus_reveal(&id, &bounds);
            if panes.iter().any(|pane| bounds.named_clip(pane).is_some()) {
                reveal_measured(id.clone(), &bounds, |current| Some(current.target))
            } else {
                Task::none()
            }
        })
    })
}

pub(crate) fn reveal_axis(start: f32, size: f32, viewport_start: f32, viewport_size: f32) -> f32 {
    if viewport_size <= 0.0 || size <= 0.0 {
        return 0.0;
    }
    // Scrollable rounds its translation to whole logical pixels. Leave room
    // for that rounding while still requiring the entire target to be visible.
    if start >= viewport_start && start + size <= viewport_start + viewport_size {
        return 0.0;
    }
    let inset = ((viewport_size - size) * 0.5).clamp(0.0, 1.0);
    let viewport_start = viewport_start + inset;
    let viewport_size = viewport_size - inset * 2.0;
    if start < viewport_start || size > viewport_size {
        start - viewport_start
    } else {
        (start + size - viewport_start - viewport_size).max(0.0)
    }
}

pub(crate) fn reveal_measured<T: MaybeSend + 'static>(
    control: Id,
    bounds: &ControlBounds,
    requested: impl Fn(&ControlBounds) -> Option<Rectangle> + Copy + MaybeSend + 'static,
) -> Task<T> {
    reveal_ancestors(control, bounds, bounds.ancestors.len(), requested)
}

fn reveal_ancestors<T: MaybeSend + 'static>(
    control: Id,
    bounds: &ControlBounds,
    remaining: usize,
    requested: impl Fn(&ControlBounds) -> Option<Rectangle> + Copy + MaybeSend + 'static,
) -> Task<T> {
    let Some(mut target) = requested(bounds) else {
        return Task::none();
    };
    for (depth, pane) in bounds.ancestors.iter().enumerate().rev() {
        if depth < remaining
            && let Some(id) = &pane.id
        {
            let Some(clip) = bounds.reveal_clip(depth) else {
                return Task::none();
            };
            let offset = AbsoluteOffset {
                x: reveal_axis(target.x, target.width, clip.x, clip.width),
                y: reveal_axis(target.y, target.height, clip.y, clip.height),
            };
            if offset.x != 0.0 || offset.y != 0.0 {
                // Iced clamps and rounds the actual translation. A fresh path
                // tells the parent which portion of the requested region moved.
                return iced::widget::operation::scroll_by(id.clone(), offset).chain(
                    measure_control(control.clone()).and_then(move |next| {
                        reveal_ancestors(control.clone(), &next, depth, requested)
                    }),
                );
            }
        }
        let Some(exposed) = target.intersection(&pane.bounds) else {
            return Task::none();
        };
        target = exposed;
    }
    Task::none()
}
