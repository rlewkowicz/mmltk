//! Reveal a widget through its measured scroll ancestors, from the innermost out.
use iced::advanced::widget::{self, Id, Operation, operation::Outcome};
use iced::widget::operation::AbsoluteOffset;
use iced::{Rectangle, Task, Vector};
use iced_runtime::futures::MaybeSend;

#[derive(Debug, Clone, Default)]
pub(crate) struct ControlBounds {
    pub(crate) target: Rectangle,
    pub(crate) page: Rectangle,
    pub(crate) horizontal: Rectangle,
    pub(crate) nested: Vec<(Id, Rectangle)>,
}

pub(crate) struct FindControl {
    target: Id,
    translation: Vector,
    pending_translation: Vector,
    bounds: ControlBounds,
    ancestors: Vec<(Id, Rectangle)>,
    pending_pane: Option<(Id, Rectangle)>,
}

impl FindControl {
    pub(crate) fn new(target: Id) -> Self {
        Self {
            target,
            translation: Vector::ZERO,
            pending_translation: Vector::ZERO,
            bounds: ControlBounds::default(),
            ancestors: Vec::new(),
            pending_pane: None,
        }
    }
    fn capture(&mut self, id: Option<&Id>, bounds: Rectangle) {
        if id == Some(&self.target) {
            // The shell can also contain covered scroll panes. Only ancestors
            // of this target can clip it or participate in revealing it.
            self.bounds.page = Rectangle::default();
            self.bounds.horizontal = Rectangle::default();
            self.bounds.nested.clear();
            for (pane, clip) in &self.ancestors {
                if pane == &Id::from(crate::view::PAGE_SCROLL_ID) {
                    self.bounds.page = *clip;
                } else if pane == &Id::from(crate::view::HORIZONTAL_SCROLL_ID) {
                    self.bounds.horizontal = *clip;
                } else {
                    self.bounds.nested.push((pane.clone(), *clip));
                }
            }
            self.bounds.target = Rectangle {
                x: bounds.x - self.translation.x,
                y: bounds.y - self.translation.y,
                ..bounds
            };
        }
    }
}

impl Operation<ControlBounds> for FindControl {
    fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn Operation<ControlBounds>)) {
        let parent_translation = self.translation;
        self.translation += self.pending_translation;
        self.pending_translation = Vector::ZERO;
        let depth = self.ancestors.len();
        self.ancestors.extend(self.pending_pane.take());
        operate(self);
        self.ancestors.truncate(depth);
        self.translation = parent_translation;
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
        _state: &mut dyn iced::advanced::widget::operation::Scrollable,
    ) {
        self.capture(id, bounds);
        let visible = Rectangle {
            x: bounds.x - self.translation.x,
            y: bounds.y - self.translation.y,
            ..bounds
        };
        self.pending_pane = id.map(|pane| (pane.clone(), visible));
        self.pending_translation += translation;
    }

    fn field(&mut self, id: Option<&Id>, bounds: Rectangle, _: widget::operation::Field<'_>) {
        self.capture(id, bounds);
    }

    fn finish(&self) -> Outcome<ControlBounds> {
        Outcome::Some(self.bounds.clone())
    }
}

pub(crate) fn measure_control(control: Id) -> Task<ControlBounds> {
    widget::operate(FindControl::new(control))
}

pub(crate) fn reveal_focused_in<T: MaybeSend + 'static>(panes: &'static [&'static str]) -> Task<T> {
    widget::operate(widget::operation::focusable::find_focused()).then(move |id| {
        measure_control(id.clone()).then(move |bounds| {
            if bounds
                .nested
                .iter()
                .any(|(pane, _)| panes.iter().any(|&id| pane == &Id::from(id)))
            {
                reveal_measured(id.clone(), bounds, |current| Some(current.target))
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

impl ControlBounds {
    pub(crate) fn viewport(&self) -> Option<Rectangle> {
        self.nested.iter().try_fold(
            self.page.intersection(&self.horizontal)?,
            |clip, (_, pane)| clip.intersection(pane),
        )
    }
    pub(crate) fn visible(&self) -> Option<Rectangle> {
        self.target
            .intersection(&self.viewport()?)
            .filter(|bounds| bounds.width > 0.0 && bounds.height > 0.0)
    }
}

pub(crate) fn reveal_measured<T: MaybeSend + 'static>(
    control: Id,
    bounds: ControlBounds,
    requested: impl Fn(&ControlBounds) -> Option<Rectangle> + Copy + MaybeSend + 'static,
) -> Task<T> {
    let Some(target) = requested(&bounds) else {
        return Task::none();
    };
    if bounds.nested.is_empty() {
        return scroll_target_into_view(target, bounds.page, bounds.horizontal);
    }
    // Reveal from the innermost scroller out. Remeasure after each step:
    // scroll limits can clamp the requested offset.
    let mut task = Task::none();
    for (pane, _) in bounds.nested.into_iter().rev() {
        task = task.chain(measure_control(control.clone()).then(move |current| {
            let Some((_, clip)) = current.nested.iter().find(|(id, _)| id == &pane) else {
                return Task::none();
            };
            let Some(target) = requested(&current) else {
                return Task::none();
            };
            iced::widget::operation::scroll_by(
                pane.clone(),
                AbsoluteOffset {
                    x: reveal_axis(target.x, target.width, clip.x, clip.width),
                    y: reveal_axis(target.y, target.height, clip.y, clip.height),
                },
            )
        }));
    }
    task.chain(measure_control(control.clone()).then(move |current| {
        requested(&current).map_or_else(Task::none, |mut target| {
            // The outer page can reveal only the portion exposed by an inner
            // list. Oversize rows retain their visible portion without jumping
            // past the list's viewport.
            for (_, pane) in &current.nested {
                if let Some(exposed) = target.intersection(pane) {
                    target = exposed;
                }
            }
            scroll_target_into_view(target, current.page, current.horizontal)
        })
    }))
}
pub(crate) fn scroll_target_into_view<T: MaybeSend + 'static>(
    target: Rectangle,
    page: Rectangle,
    horizontal: Rectangle,
) -> Task<T> {
    let x = reveal_axis(target.x, target.width, horizontal.x, horizontal.width);
    let y = reveal_axis(target.y, target.height, page.y, page.height);
    let mut task = Task::none();
    if y != 0.0 {
        task = iced::widget::operation::scroll_by(
            crate::view::PAGE_SCROLL_ID,
            AbsoluteOffset { x: 0.0, y },
        );
    }
    if x != 0.0 {
        task = task.chain(iced::widget::operation::scroll_by(
            crate::view::HORIZONTAL_SCROLL_ID,
            AbsoluteOffset { x, y: 0.0 },
        ));
    }
    task
}
