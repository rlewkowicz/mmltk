//! Reveal a widget through its measured scroll ancestors, from the innermost out.
use iced::advanced::widget::{self, Id, Operation, operation::Outcome};
use iced::widget::operation::AbsoluteOffset;
use iced::{Rectangle, Task, Vector};
use iced_runtime::futures::MaybeSend;

/// Describes one ancestor viewport along a measured control's scroll path.
#[derive(Debug, Clone)]
pub(crate) struct ScrollClip {
    /// Scrollable control identity, absent for anonymous clipping ancestors.
    pub(crate) id: Option<Id>,
    /// Viewport rectangle translated into logical window coordinates.
    pub(crate) bounds: Rectangle,
}

/// Records a control's measured geometry and all containing scroll viewports.
#[derive(Debug, Clone)]
pub(crate) struct ControlBounds {
    /// Control rectangle after applying ancestor scroll offsets.
    pub(crate) target: Rectangle,
    /// Optional interactive region translated into the same coordinate space.
    pub(crate) input_area: Option<widget::operation::InputArea>,
    /// Logical bounds of the outer application stack.
    pub(crate) root: Rectangle,
    /// Outermost first. Anonymous scrollers clip their children too.
    pub(crate) ancestors: Vec<ScrollClip>,
}

impl ControlBounds {
    /// Find the viewport of a named scroll ancestor.
    pub(crate) fn named_clip(&self, id: &'static str) -> Option<Rectangle> {
        self.ancestors
            .iter()
            .find(|pane| pane.id.as_ref() == Some(&Id::new(id)))
            .map(|pane| pane.bounds)
    }

    /// Intersect the root and all scroll ancestors, rejecting an empty visible area.
    pub(crate) fn viewport(&self) -> Option<Rectangle> {
        self.ancestors
            .iter()
            .try_fold(self.root, |clip, pane| clip.intersection(&pane.bounds))
            .filter(|clip| clip.width > 0.0 && clip.height > 0.0)
    }

    /// Intersect anonymous enclosures until a named parent can independently reveal this pane.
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

    /// Return the portion of the target inside its effective viewport.
    pub(crate) fn visible(&self) -> Option<Rectangle> {
        self.target.intersection(&self.viewport()?)
    }
}

/// Collects control geometry during an Iced operation traversal.
pub(crate) struct FindControl {
    /// Widget ID sought in the rendered tree.
    target: Id,
    /// First reported bounds representing the logical window.
    root: Option<Rectangle>,
    /// Latest matching geometry with its captured ancestor path.
    found: Option<ControlBounds>,
    /// Accumulated logical scroll offset for the current traversal.
    translation: Vector,
    /// Scroll clips enclosing the currently visited widget.
    ancestors: Vec<ScrollClip>,
    /// Viewport and offset to apply when descending into the next scrollable subtree.
    pending: Option<(ScrollClip, Vector)>,
}

impl FindControl {
    /// Start a lookup with no measured root or target.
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

    /// Remember the outer stack bounds and snapshot the current path on an ID match.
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
    /// Apply the pending scroll translation to descendants and restore the parent path afterward.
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

    /// Inspect container bounds for the requested identity.
    fn container(&mut self, id: Option<&Id>, bounds: Rectangle) {
        self.capture(id, bounds);
    }

    /// Record this pane and defer its translation until child traversal.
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

    /// Attach translated input geometry to a matched field or capture ordinary field bounds.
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

    /// Return a copy of the measured control or absence if unmatched.
    fn finish(&self) -> Outcome<Option<ControlBounds>> {
        Outcome::Some(self.found.clone())
    }
}

/// Request a widget traversal yielding optional window-relative control geometry.
pub(crate) fn measure_control(control: Id) -> Task<Option<ControlBounds>> {
    widget::operate(FindControl::new(control))
}

/// Reveal the focused control only when contained in one of the named panes.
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

/// Compute signed logical scroll distance along one axis, allowing for whole-pixel rounding and
/// aligning oversized targets at the start.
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

/// Reveal the requested subregion of a measured control through its scroll ancestors.
pub(crate) fn reveal_measured<T: MaybeSend + 'static>(
    control: Id,
    bounds: &ControlBounds,
    requested: impl Fn(&ControlBounds) -> Option<Rectangle> + Copy + MaybeSend + 'static,
) -> Task<T> {
    reveal_ancestors(control, bounds, bounds.ancestors.len(), requested)
}

/// Scroll from the innermost addressable pane outward, remeasuring after each clamped or rounded
/// movement.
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
