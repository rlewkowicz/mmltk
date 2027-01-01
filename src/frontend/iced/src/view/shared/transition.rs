//! Retained, top-anchored intrinsic-height disclosure for ordinary form content.
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, widget};
use iced::animation::{Animation, Easing};
use iced::time::Instant;
use iced::{Element, Event, Length, Rectangle, Size, Vector};

/// Keep this widget mounted with a stable identity, even when its body is hidden.
/// A reservation retains only the largest measured height for its generation and
/// width. Passing `None` releases it; a new generation starts a fresh reservation.
pub fn disclosure<'a, Message: 'a>(
    id: impl Into<widget::Id>,
    visible: bool,
    content: impl Into<crate::fluent_theme::Element<'a, Message>>,
) -> HeightTransition<'a, Message> {
    HeightTransition {
        id: id.into(),
        visible,
        animate_resize: false,
        reservation: None,
        content: content.into(),
    }
}

/// Reveals retained form content from the top by animating its measured height.
pub struct HeightTransition<
    'a,
    Message,
    Theme = crate::fluent_theme::Theme,
    Renderer = iced::Renderer,
> {
    /// Stable identity used to distinguish retained content from a replacement.
    id: widget::Id,
    /// Whether the disclosure is requested open.
    visible: bool,
    /// Optional generation retaining the largest measured height at the current width.
    reservation: Option<u64>,
    /// Whether height changes beyond opening and closing should animate.
    animate_resize: bool,
    /// Child kept mounted even when the visible extent collapses.
    content: Element<'a, Message, Theme, Renderer>,
}

impl<Message, Theme, Renderer> HeightTransition<'_, Message, Theme, Renderer> {
    /// Animate replacement/metric reflow as well as visibility. Ordinary nested
    /// disclosures forward their children's already animated intrinsic extent.
    pub fn animate_resize(mut self) -> Self {
        self.animate_resize = true;
        self
    }

    /// Enable animated resize and reserve peak height for a generation, releasing it on absence.
    pub fn reserve(mut self, generation: Option<u64>) -> Self {
        self.reservation = generation;
        self.animate_resize = true;
        self
    }
}

/// Tracks committed disclosure geometry, timing and child input exposure.
#[derive(Clone)]
struct State {
    /// Identity associated with the retained animation and child tree.
    id: widget::Id,
    /// Interpolation between displayed and requested heights in logical pixels.
    motion: Animation<f32>,
    /// Time used to sample the displayed height.
    instant: Instant,
    /// Last redraw timestamp processed to avoid duplicate layout invalidation.
    last_redraw: Option<Instant>,
    /// Whether an initial measurement established a baseline height.
    installed: bool,
    /// Visibility requested at the previous measurement.
    visible: bool,
    /// Whether the child accepted interaction before this update.
    interactive: bool,
    /// Previous visibility and hover state for retiring tooltip interaction.
    exposure: Exposure,
    /// Last measured width in logical pixels, delimiting height reservations.
    width: f32,
    /// Generation associated with the retained maximum height.
    reservation: Option<u64>,
    /// Largest requested height in logical pixels for this generation and width.
    reserved: f32,
}

/// Classifies the visible child area for pointer and tooltip handling.
#[derive(Clone, Copy, PartialEq, PartialOrd)]
enum Exposure {
    /// The child has no exposed interactive area.
    Hidden,
    /// The child is exposed without pointer hover.
    Visible,
    /// The pointer is inside the exposed portion of the child.
    Hovered,
}

impl State {
    /// Initialize a collapsed transition without a committed measurement.
    fn new(id: widget::Id) -> Self {
        Self {
            id,
            motion: animation(0.0),
            instant: Instant::now(),
            last_redraw: None,
            installed: false,
            visible: false,
            interactive: false,
            exposure: Exposure::Hidden,
            width: 0.0,
            reservation: None,
            reserved: 0.0,
        }
    }

    /// Resolve the current extent, resetting width-dependent reservations and continuing
    /// interrupted motion from the displayed height.
    fn measure(
        &mut self,
        size: Size,
        visible: bool,
        reservation: Option<u64>,
        animate_resize: bool,
        now: Instant,
    ) -> f32 {
        let width_changed = self.width != size.width;
        if width_changed || reservation != self.reservation {
            self.reserved = 0.0;
        }
        self.width = size.width;
        self.reservation = reservation;
        let mut target = if visible { size.height } else { 0.0 };
        if reservation.is_some() {
            self.reserved = self.reserved.max(target);
            target = self.reserved;
        }
        let visibility_changed = self.visible != visible;
        self.visible = visible;
        if !self.installed
            || width_changed
            || (!visibility_changed && !animate_resize && self.motion.value() != target)
        {
            // Width changes remeasure rather than carrying a wide layout's reservation.
            self.motion = animation(target);
            self.installed = true;
            self.instant = now;
        } else if self.motion.value() != target {
            // Start at the displayed extent, including interrupted transitions.
            self.motion = animation(self.motion.interpolate(self.instant)).go(target, now);
            self.instant = now + crate::gui_inspector::parity::elapsed().unwrap_or_default();
        } else if crate::gui_inspector::parity::elapsed().is_none() {
            self.instant = now;
        }
        self.motion.interpolate(self.instant)
    }

    /// Sample a redraw timestamp and report motion at either end of the interval.
    fn advance(&mut self, now: Instant) -> bool {
        let changing = self.motion.is_animating(self.instant);
        self.instant = now;
        changing || self.motion.is_animating(now)
    }
}

impl<Message, Theme, Renderer> Widget<Message, Theme, Renderer>
    for HeightTransition<'_, Message, Theme, Renderer>
where
    Renderer: renderer::Renderer,
{
    /// Preserve the child's width request while sizing height to the transition.
    fn size(&self) -> Size<Length> {
        Size::new(self.content.as_widget().size().width, Length::Shrink)
    }

    /// Associate retained disclosure state with the Iced tree.
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<State>()
    }
    /// Initialize animation and exposure for the disclosure's identity.
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(State::new(self.id.clone()))
    }

    /// Replace retained state and children only when the disclosure identity changes.
    fn diff(&mut self, tree: &mut widget::Tree) {
        if tree.state.downcast_ref::<State>().id != self.id {
            tree.state = self.state();
            tree.children.clear();
        }
        tree.diff_children(std::slice::from_mut(&mut self.content));
    }

    /// Measure the child at unconstrained height and evaluate intrinsic probes without committing
    /// speculative transition state.
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let child_limits = layout::Limits::new(
            Size::new(limits.min().width, 0.0),
            Size::new(limits.max().width, f32::INFINITY),
        );
        let child =
            self.content
                .as_widget_mut()
                .layout(&mut tree.children[0], renderer, &child_limits);
        // Intrinsic sizing can probe several widths before the final one.
        // Evaluate the same transition without committing speculative time,
        // visibility, width changes or reservation resets.
        let state = tree.state.downcast_mut::<State>();
        let mut probe;
        let state = if crate::studio::intrinsic_measurement() {
            probe = state.clone();
            &mut probe
        } else {
            state
        };
        let height = state.measure(
            Size::new(limits.max().width, child.size().height),
            self.visible,
            self.reservation,
            self.animate_resize,
            crate::studio::layout_instant(),
        );
        layout::Node::with_children(Size::new(child.size().width, height), vec![child])
    }

    /// Advance visible animation, retire closing interactions and restrict input and focus to
    /// exposed content.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &Renderer,
        shell: &mut Shell<'_, Message>,
        viewport: &Rectangle,
    ) {
        let bounds = layout.bounds();
        // A zero-height opening still needs its first frame. Offscreen/hidden
        // ancestors do not receive continuing redraw requests from this owner.
        let on_screen = Rectangle {
            height: bounds.height.max(1.0),
            ..bounds
        }
        .intersection(viewport)
        .is_some();
        if let Event::Window(iced::window::Event::RedrawRequested(now)) = event
            && crate::gui_inspector::parity::elapsed().is_none()
        {
            let state = tree.state.downcast_mut::<State>();
            // Iced can replay one redraw after layout invalidation. Sample and
            // invalidate once per timestamp, while retaining the next-frame request.
            if state.last_redraw != Some(*now) {
                state.last_redraw = Some(*now);
                let changed = state.advance(*now);
                if on_screen && (changed || state.motion.interpolate(*now) != bounds.height) {
                    shell.invalidate_layout();
                }
            }
            if on_screen && state.motion.is_animating(*now) {
                shell.request_redraw();
            }
        }
        let state = tree.state.downcast_mut::<State>();
        let cancel_input = state.interactive && !self.visible;
        state.interactive = self.visible;
        let clip = bounds
            .intersection(viewport)
            .filter(|clip| clip.height > 0.0 && self.visible);
        let exposure = match clip {
            Some(clip) if cursor.is_over(clip) => Exposure::Hovered,
            Some(_) => Exposure::Visible,
            None => Exposure::Hidden,
        };
        if exposure < state.exposure {
            // The rejected movement must not reach a captured drag handler.
            iced::widget::tooltip::pointer_left(&mut tree.children[0], clip.is_some(), shell);
        }
        state.exposure = exposure;
        let child_layout = layout.children().next().unwrap();
        if cancel_input {
            // Closing a disclosure abandons its child actions.
            drop(cancel_widget_input(
                &mut self.content,
                &mut tree.children[0],
                child_layout,
                renderer,
                shell,
                viewport,
            ));
        }
        if cancel_input
            || (self.visible && bounds.height < layout.children().next().unwrap().bounds().height)
        {
            self.content.as_widget_mut().operate(
                &mut tree.children[0],
                layout.children().next().unwrap(),
                renderer,
                &mut UnfocusClipped(self.visible.then_some(bounds)),
            );
        }
        // Retained descendants need both halves of the window focus lifecycle,
        // even when clipped or folded. A folded subtree has no input target.
        let lifecycle = matches!(
            event,
            Event::Window(iced::window::Event::Focused | iced::window::Event::Unfocused)
                | Event::Keyboard(iced::keyboard::Event::ModifiersChanged(_))
        );
        if !self.visible && lifecycle {
            self.content.as_widget_mut().update(
                &mut tree.children[0],
                event,
                child_layout,
                mouse::Cursor::Unavailable,
                renderer,
                &mut shell.local(&mut Vec::new()),
                &Rectangle::default(),
            );
            return;
        }
        let clip = match clip {
            Some(clip) => clip,
            // Scrolling can remove a still-mounted control before its accepted
            // gesture ends. Retire that custody without offering a hit target;
            // nested disclosures must deliver the same release to their child.
            None if self.visible
                && (lifecycle
                    || matches!(
                        event,
                        Event::Mouse(mouse::Event::ButtonReleased(_))
                            | Event::Touch(
                                iced::touch::Event::FingerLifted { .. }
                                    | iced::touch::Event::FingerLost { .. }
                            )
                    )) =>
            {
                Rectangle::default()
            }
            None => return,
        };
        let cursor = clipped_cursor(cursor, clip);
        match event {
            Event::Touch(iced::touch::Event::FingerPressed { .. }
                | iced::touch::Event::FingerMoved { .. })
                | Event::Mouse(mouse::Event::CursorMoved { .. })
                // Iced scrollers translate the cursor and viewport, while the
                // original event remains in the child's normal event convention.
                if cursor.position().is_none() => return,
            _ => {}
        }
        self.content.as_widget_mut().update(
            &mut tree.children[0],
            event,
            layout.children().next().unwrap(),
            cursor,
            renderer,
            shell,
            &clip,
        );
    }

    /// Clip the top-anchored child to the animated extent and current viewport.
    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        let Some(clip) = layout
            .bounds()
            .intersection(viewport)
            .filter(|clip| clip.height > 0.0)
        else {
            return;
        };
        renderer.with_layer(clip, |renderer| {
            self.content.as_widget().draw(
                &tree.children[0],
                renderer,
                theme,
                style,
                layout.children().next().unwrap(),
                clipped_cursor(cursor, clip),
                &clip,
            )
        });
    }

    /// Expose the disclosure boundary and filter descendant operations to the revealed area.
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        operation.container(Some(&self.id), layout.bounds());
        if self.visible && layout.bounds().height > 0.0 {
            operation.traverse(&mut |operation| {
                self.content.as_widget_mut().operate(
                    &mut tree.children[0],
                    layout.children().next().unwrap(),
                    renderer,
                    &mut VisibleOperation {
                        operation,
                        clip: layout.bounds(),
                    },
                )
            });
        }
    }

    /// Forward pointer feedback only inside the visible intersection.
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &Renderer,
    ) -> mouse::Interaction {
        let Some(clip) = layout
            .bounds()
            .intersection(viewport)
            .filter(|clip| self.visible && cursor.is_over(*clip))
        else {
            return mouse::Interaction::None;
        };
        self.content.as_widget().mouse_interaction(
            &tree.children[0],
            layout.children().next().unwrap(),
            cursor,
            &clip,
            renderer,
        )
    }

    /// Permit popups only for a fully revealed body intersecting the viewport.
    fn overlay<'b>(
        &'b mut self,
        tree: &'b mut widget::Tree,
        layout: Layout<'b>,
        renderer: &Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'b, Message, Theme, Renderer>> {
        let child = layout.children().next().unwrap();
        // Popups only escape a fully revealed body; clipped/outgoing controls
        // cannot leave an independently interactive overlay behind.
        if !self.visible
            || layout.bounds().height < child.bounds().height
            || !(layout.bounds() + translation).intersects(viewport)
        {
            return None;
        }
        self.content.as_widget_mut().overlay(
            &mut tree.children[0],
            child,
            renderer,
            viewport,
            translation,
        )
    }
}

impl<'a, Message: 'a, Theme: 'a, Renderer: renderer::Renderer + 'a>
    From<HeightTransition<'a, Message, Theme, Renderer>> for Element<'a, Message, Theme, Renderer>
{
    /// Mount the height transition as a themed widget element.
    fn from(value: HeightTransition<'a, Message, Theme, Renderer>) -> Self {
        Element::new(value)
    }
}

/// Retire the current pointer without moving keyboard focus. The original
/// gesture owner may publish its terminal cancellation or settle its slider.
pub(crate) fn cancel_widget_input<M, T, R: renderer::Renderer>(
    content: &mut Element<'_, M, T, R>,
    tree: &mut widget::Tree,
    layout: Layout<'_>,
    renderer: &R,
    shell: &Shell<'_, M>,
    viewport: &Rectangle,
) -> Vec<M> {
    // Capture belongs to the synthetic event. Only terminal messages may
    // escape, and the covering or retiring owner chooses their disposition.
    let mut terminal = Vec::new();
    content.as_widget_mut().update(
        tree,
        &Event::Touch(iced::touch::Event::FingerLost {
            id: iced::touch::Finger(0),
            position: iced::Point::ORIGIN,
        }),
        layout,
        mouse::Cursor::Unavailable,
        renderer,
        &mut shell.local(&mut terminal),
        viewport,
    );
    terminal
}

/// Create a quick ease-in-out transition at the supplied logical height.
fn animation(height: f32) -> Animation<f32> {
    Animation::new(height).quick().easing(Easing::EaseInOut)
}

/// Hide the cursor from children when it lies outside the clip.
fn clipped_cursor(cursor: mouse::Cursor, clip: Rectangle) -> mouse::Cursor {
    if cursor.is_over(clip) {
        cursor
    } else {
        mouse::Cursor::Unavailable
    }
}

/// Require positive bounds fully inside the clip with tolerance for floating-point layout roundoff.
fn contains(clip: Rectangle, bounds: Rectangle) -> bool {
    // Nested fractional layouts add the same edge in different orders. Admit
    // that floating-point roundoff without exposing a visibly clipped control.
    let tolerance = 4.0
        * f32::EPSILON
        * clip
            .x
            .abs()
            .max(clip.y.abs())
            .max(clip.width)
            .max(clip.height)
            .max(1.0);
    bounds.height > 0.0
        && bounds.width > 0.0
        && clip.height > 0.0
        && clip.width > 0.0
        && bounds.x + tolerance >= clip.x
        && bounds.y + tolerance >= clip.y
        && bounds.x + bounds.width <= clip.x + clip.width + tolerance
        && bounds.y + bounds.height <= clip.y + clip.height + tolerance
}

/// Releases focus from controls no longer fully revealed.
struct UnfocusClipped(
    /// Current visible rectangle, absent to release focus throughout the body.
    Option<Rectangle>,
);
impl widget::Operation for UnfocusClipped {
    /// Visit all descendants that could retain focus after clipping.
    fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
        operate(self);
    }
    /// Clear focus unless the entire control remains inside the visible rectangle.
    fn focusable(
        &mut self,
        _id: Option<&widget::Id>,
        bounds: Rectangle,
        state: &mut dyn widget::operation::Focusable,
    ) {
        if !self.0.is_some_and(|clip| contains(clip, bounds)) {
            state.unfocus();
        }
    }
}

/// Widget operations have no viewport parameter. Filter their geometry here so
/// focus traversal and accessibility see the same reveal as rendering/input.
struct VisibleOperation<'a> {
    /// Borrowed operation receiving only permitted descendant observations.
    operation: &'a mut dyn widget::Operation,
    /// Disclosure bounds used to filter focus and accessibility operations.
    clip: Rectangle,
}
impl widget::Operation for VisibleOperation<'_> {
    /// Preserve clipping while traversing nested widget operations.
    fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
        let clip = self.clip;
        self.operation
            .traverse(&mut |operation| operate(&mut VisibleOperation { operation, clip }));
    }
    /// Forward contained or intersected layout boundaries, including fully contained collapsed
    /// containers.
    fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
        // Retain contained layout boundaries, including collapsed disclosures.
        // Their zero extent never admits a field, focus stop or input target.
        if bounds.is_within(&self.clip) {
            self.operation.container(id, bounds);
        } else if let Some(bounds) = self.clip.intersection(&bounds) {
            self.operation.container(id, bounds);
        }
    }
    /// Expose field metadata only for fully revealed positive bounds.
    fn field(
        &mut self,
        id: Option<&widget::Id>,
        bounds: Rectangle,
        field: widget::operation::Field<'_>,
    ) {
        if contains(self.clip, bounds) {
            self.operation.field(id, bounds, field);
        }
    }
    /// Forward visible focus stops and release focus from clipped controls.
    fn focusable(
        &mut self,
        id: Option<&widget::Id>,
        bounds: Rectangle,
        state: &mut dyn widget::operation::Focusable,
    ) {
        if contains(self.clip, bounds) {
            self.operation.focusable(id, bounds, state);
        } else {
            state.unfocus();
        }
    }
    /// Permit text editing operations only for entirely exposed inputs.
    fn text_input(
        &mut self,
        id: Option<&widget::Id>,
        bounds: Rectangle,
        state: &mut dyn widget::operation::TextInput,
    ) {
        if contains(self.clip, bounds) {
            self.operation.text_input(id, bounds, state);
        }
    }
    /// Report displayed text with bounds restricted to the visible intersection.
    fn text(&mut self, id: Option<&widget::Id>, bounds: Rectangle, text: &str) {
        if let Some(bounds) = self.clip.intersection(&bounds) {
            self.operation.text(id, bounds, text);
        }
    }
    /// Expose scroll operations only for fully contained panes.
    fn scrollable(
        &mut self,
        id: Option<&widget::Id>,
        bounds: Rectangle,
        content: Rectangle,
        translation: Vector,
        state: &mut dyn widget::operation::Scrollable,
    ) {
        if contains(self.clip, bounds) {
            self.operation
                .scrollable(id, bounds, content, translation, state);
        }
    }
    /// Restrict custom widget operations to fully visible descendants.
    fn custom(
        &mut self,
        id: Option<&widget::Id>,
        bounds: Rectangle,
        state: &mut dyn std::any::Any,
    ) {
        if contains(self.clip, bounds) {
            self.operation.custom(id, bounds, state);
        }
    }
}

#[cfg(test)]
pub(crate) mod tests;
