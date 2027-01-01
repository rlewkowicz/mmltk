use super::*;
use crate::message::Message as AppMessage;
use crate::studio::status_notice::{MENU, MenuCommand};
use crate::studio::{
    NOTICE_MENU_PADDING_X, NOTICE_MENU_PADDING_Y, NOTICE_MENU_WIDTH, NOTICE_TEXT_SIZE,
};
use crate::view::modal::Surface;
use iced::advanced::Renderer as _;
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, widget};
use iced::widget::overlay::menu;
use iced::{Color, Event, Length, Point, Rectangle, Size, Vector};

/// Render a warning triangle 18 logical pixels wide and tall for the full Status trigger.
pub fn warning_icon<'a>() -> Element<'a, Message> {
    /// Draws a high-contrast warning mark on the header canvas.
    struct Triangle;
    impl iced::widget::canvas::Program<Message, Theme> for Triangle {
        /// Keep the warning glyph stateless between frames.
        type State = ();
        /// Paint a yellow triangle with a dark exclamation mark.
        fn draw(
            &self,
            _: &(),
            renderer: &iced::Renderer,
            _: &Theme,
            bounds: Rectangle,
            _: mouse::Cursor,
        ) -> Vec<iced::widget::canvas::Geometry> {
            let mut frame = iced::widget::canvas::Frame::new(renderer, bounds.size());
            let triangle = iced::widget::canvas::Path::new(|path| {
                path.move_to(Point::new(9.0, 1.0));
                path.line_to(Point::new(18.0, 18.0));
                path.line_to(Point::new(0.0, 18.0));
                path.close();
            });
            frame.fill(&triangle, Color::from_rgb8(255, 211, 48));
            frame.fill_rectangle(
                Point::new(8.0, 6.0),
                Size::new(2.0, 6.0),
                Color::from_rgb8(45, 35, 15),
            );
            frame.fill_rectangle(
                Point::new(8.0, 14.0),
                Size::new(2.0, 2.0),
                Color::from_rgb8(45, 35, 15),
            );
            vec![frame.into_geometry()]
        }
    }
    iced::widget::canvas(Triangle).width(18).height(18).into()
}
/// Wraps a Status caption with modality-aware activation and focus handling.
struct Button<'a> {
    /// Status action represented by the button.
    control: Control,
    /// Stable widget identity shared by geometry and focus operations.
    id: widget::Id,
    /// Caption or icon drawn inside the button's hit area.
    content: Element<'a, Message>,
    /// Requested control dimensions supplied by the template.
    size: Size<Length>,
    /// Whether the trigger should display a notification alert.
    alert: bool,
    /// Visibility and motion conditions controlling the alert pulse.
    environment: environment::State,
}
/// Tracks button interaction and alert timing independently of its caption.
#[derive(Default)]
struct ButtonState {
    /// Whether keyboard focus belongs to this button.
    focused: bool,
    /// Whether the focus outline should currently be drawn.
    focus_visible: bool,
    /// Last focus value sent to the Status owner.
    reported: bool,
    /// Most recent hover state used to invalidate nontrigger button paint.
    hovered: bool,
    /// Whether an accepted mouse press is awaiting release.
    pressed: bool,
    /// First observed alert frame time used as the pulse origin.
    epoch: Option<iced::time::Instant>,
    /// Normalized alert intensity, held at half strength for reduced motion.
    pulse: f32,
}
impl widget::operation::Focusable for ButtonState {
    /// Report focus even when the pointer has hidden the outline.
    fn is_focused(&self) -> bool {
        self.focused
    }
    /// Give the button keyboard focus and show its focus ring.
    fn focus(&mut self) {
        self.focused = true;
        self.focus_visible = true;
    }
    /// Clear keyboard focus and remove the visible outline.
    fn unfocus(&mut self) {
        self.focused = false;
        self.focus_visible = false;
    }
}
/// Status distinguishes mouse, touch and keyboard activation. It also
/// tracks focus custody and the alert clock independently of the caption.
pub(super) fn interaction<'a>(
    control: Control,
    alert: bool,
    environment: environment::State,
) -> impl FnOnce(Length, Length, Element<'a, Message>) -> Element<'a, Message> {
    move |width, height, content| {
        Element::new(Button {
            id: control.id().into(),
            control,
            content,
            size: Size::new(width, height),
            alert,
            environment,
        })
    }
}
impl Widget<Message, Theme, iced::Renderer> for Button<'_> {
    /// Return the control dimensions requested by the Status template.
    fn size(&self) -> Size<Length> {
        self.size
    }
    /// Associate button interaction state with the retained widget tree.
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<ButtonState>()
    }
    /// Initialize the button without a press, focus or running pulse.
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(ButtonState::default())
    }
    /// Reconcile caption changes while retaining interaction state.
    fn diff(&mut self, tree: &mut widget::Tree) {
        tree.diff_children(std::slice::from_mut(&mut self.content));
    }
    /// Reserve the full fixed header hit area independently of remaining tab and connection space.
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        available: &layout::Limits,
    ) -> layout::Node {
        // Header measurements reserve the complete hit area independently
        // of remaining tab and connection space.
        let limits = match (self.size.width, self.size.height) {
            (Length::Fixed(width), Length::Fixed(height)) => {
                let size = Size::new(width, height);
                layout::Limits::new(size, size)
            }
            (width, height) => available.width(width).height(height),
        };
        self.content
            .as_widget_mut()
            .layout(&mut tree.children[0], renderer, &limits)
    }
    /// Expose stable button geometry, focusability and child operations.
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        operation.container(Some(&self.id), layout.bounds());
        operation.focusable(
            Some(&self.id),
            layout.bounds(),
            tree.state.downcast_mut::<ButtonState>(),
        );
        operation.traverse(&mut |operation| {
            self.content.as_widget_mut().operate(
                &mut tree.children[0],
                layout,
                renderer,
                operation,
            );
        });
    }
    /// Report focus, activate on touch press or mouse release, handle keyboard input and pulse only
    /// visible alerts.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        _: &iced::Renderer,
        shell: &mut Shell<'_, Message>,
        viewport: &Rectangle,
    ) {
        let state = tree.state.downcast_mut::<ButtonState>();
        if state.focused != state.reported {
            state.reported = state.focused;
            shell.publish(Message::Focused(self.control, state.focused));
            shell.request_redraw();
        }
        let over = cursor.is_over(layout.bounds());
        if self.control == Control::Trigger && !self.alert && state.focused {
            let visible = match event {
                Event::Mouse(mouse::Event::CursorMoved { .. }) => over,
                Event::Mouse(mouse::Event::CursorLeft) => false,
                Event::Keyboard(_) => true,
                _ => state.focus_visible,
            };
            if state.focus_visible != visible {
                state.focus_visible = visible;
                shell.request_redraw();
            }
        }
        if self.control != Control::Trigger && state.hovered != over {
            state.hovered = over;
            shell.request_redraw();
        }
        match event {
            Event::Window(iced::window::Event::Unfocused) => state.pressed = false,
            // Touch activates on press. The shared trigger keeps its actual
            // mouse press when hover retires the outgoing surface's pointer.
            Event::Touch(iced::touch::Event::FingerLost { .. })
                if self.control != Control::Trigger =>
            {
                state.pressed = false;
            }
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)) => {
                state.pressed = over;
                if over {
                    if self.control != Control::Trigger {
                        shell.request_redraw();
                    }
                    shell.capture_event();
                }
            }
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)) if state.pressed => {
                state.pressed = false;
                if self.control != Control::Trigger {
                    shell.request_redraw();
                }
                if over {
                    shell.publish(Message::Activate(self.control, Opening::Mouse));
                }
                shell.capture_event();
            }
            Event::Touch(iced::touch::Event::FingerPressed { position, .. })
                if layout.bounds().contains(*position) =>
            {
                shell.publish(Message::Activate(self.control, Opening::Touch));
                shell.capture_event();
            }
            Event::Keyboard(iced::keyboard::Event::KeyPressed { key, modifiers, .. })
                if state.focused =>
            {
                use iced::keyboard::key::Named;
                match key.as_ref() {
                    iced::keyboard::Key::Named(Named::Enter | Named::Space) => {
                        shell.publish(Message::Activate(self.control, Opening::Keyboard));
                        shell.capture_event();
                    }
                    iced::keyboard::Key::Named(Named::Tab) => {
                        shell.publish(Message::Traverse(modifiers.shift()));
                        shell.capture_event();
                    }
                    iced::keyboard::Key::Named(Named::Escape) => {
                        shell.publish(Message::Close);
                        shell.capture_event();
                    }
                    _ => {}
                }
            }
            Event::Window(iced::window::Event::RedrawRequested(now))
                if self.alert
                    && self.environment.visible
                    && layout.bounds().intersection(viewport).is_some() =>
            {
                if self.environment.reduced_motion {
                    state.pulse = 0.5;
                } else {
                    let epoch = *state.epoch.get_or_insert(*now);
                    state.pulse = (1.0
                        - (now.duration_since(epoch).as_secs_f32() * std::f32::consts::PI).cos())
                        * 0.5;
                    shell.request_redraw();
                }
            }
            _ => {}
        }
    }
    /// Paint the resolved button and focus ring and report the observed appearance when enabled.
    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        _: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        let state = tree.state.downcast_ref::<ButtonState>();
        let status = if cursor.is_over(layout.bounds()) {
            if state.pressed {
                iced::widget::button::Status::Pressed
            } else {
                iced::widget::button::Status::Hovered
            }
        } else {
            iced::widget::button::Status::Active
        };
        let style = self.control.style(theme, status, state.pulse, self.alert);
        let ring = (state.focused
            && (state.focus_visible || self.control != Control::Trigger || self.alert))
            .then(|| {
                (
                    layout.bounds().expand(3.0),
                    iced::Border {
                        color: Color::from_rgb8(0, 120, 215),
                        width: 2.0,
                        radius: style.border.radius,
                    },
                )
            });
        if let Some((bounds, border)) = ring {
            renderer.fill_quad(
                renderer::Quad {
                    bounds,
                    border,
                    ..renderer::Quad::default()
                },
                Color::TRANSPARENT,
            );
        }
        renderer.fill_quad(
            renderer::Quad {
                bounds: layout.bounds(),
                border: style.border,
                shadow: style.shadow,
                snap: style.snap,
                ..renderer::Quad::default()
            },
            style.background.unwrap_or(Color::TRANSPARENT.into()),
        );
        self.content.as_widget().draw(
            &tree.children[0],
            renderer,
            theme,
            &renderer::Style {
                text_color: style.text_color,
            },
            layout,
            cursor,
            viewport,
        );
        crate::integration_control::status::control_draw(
            self.control,
            layout.bounds(),
            theme,
            self.alert,
            state.focused,
            self.environment,
            style,
            ring,
        );
    }
    /// Use a pointer cursor inside the button's measured bounds.
    fn mouse_interaction(
        &self,
        _: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        _: &Rectangle,
        _: &iced::Renderer,
    ) -> mouse::Interaction {
        if cursor.is_over(layout.bounds()) {
            mouse::Interaction::Pointer
        } else {
            mouse::Interaction::None
        }
    }
}
/// Coordinates the main shell with a separately retained notification popup.
struct Host<'a> {
    /// Underlying application shell and modal layers.
    content: Element<'a, AppMessage>,
    /// Mapped notification content or an empty placeholder while closed.
    panel: Element<'a, AppMessage>,
    /// Borrowed Status state supplying opening and hover decisions.
    component: &'a Component,
    /// Whether any notices are available for display.
    nonempty: bool,
    /// Surface currently responsible for shell input.
    surface: Surface,
    /// Optional control to focus when handing input back.
    fallback: Option<&'static str>,
}
/// Tracks physical pointer transitions across events delivered before application messages are
/// reduced. Preserve every edge in a single Iced event batch.
#[derive(Default)]
struct PointerRegion {
    /// Latest observed pointer membership in the shared hover region.
    inside: bool,
    /// Whether an exit has rearmed entry during the current event batch.
    rearmed: bool,
    /// Whether physical entry has opened Status ahead of application reconciliation.
    pending_open: bool,
    /// Measured local bounds of the shared notification trigger.
    trigger: Rectangle,
    /// Measured header rectangle for the system information control.
    info: Rectangle,
    /// Measured header rectangle for the preferences control.
    settings: Rectangle,
    /// Foreground surface recorded during the last focus handoff.
    surface: Surface,
    /// Last focus fallback used to detect a changed handoff.
    fallback: Option<&'static str>,
}
impl PointerRegion {
    /// Emit each mouse entry or exit once, clearing pending opening and rearming on exit.
    fn observe(&mut self, event: &Event, inside: bool) -> Option<Message> {
        let inside = match event {
            Event::Mouse(mouse::Event::CursorMoved { .. }) => inside,
            Event::Mouse(mouse::Event::CursorLeft) => false,
            _ => return None,
        };
        if inside == self.inside {
            return None;
        }
        self.inside = inside;
        if !inside {
            self.rearmed = true;
            self.pending_open = false;
        }
        Some(Message::Hover(inside))
    }
}
/// Install the Status host, constructing panel content only while open.
pub(super) fn host<'a>(
    content: Element<'a, AppMessage>,
    component: &'a Component,
    notices: &'a NoticeStore,
    surface: Surface,
    fallback: Option<&'static str>,
) -> Element<'a, AppMessage> {
    Element::new(Host {
        content,
        panel: if component.open {
            component.panel(notices).map(AppMessage::Status)
        } else {
            iced::widget::space::horizontal().width(0).height(0).into()
        },
        component,
        nonempty: !notices.is_empty(),
        surface,
        fallback,
    })
}
/// Place the panel on the roomier side of the trigger, limiting width to 720 and height to 600
/// logical pixels.
pub(super) fn panel_bounds(bounds: Size, trigger: Rectangle) -> Rectangle {
    let width = (bounds.width * 0.6)
        .min(720.0)
        .min((bounds.width - 24.0).max(1.0));
    let below = trigger.y + trigger.height + 8.0;
    let above = trigger.y - 8.0;
    let opens_up = above > bounds.height - below;
    let space = if opens_up {
        above
    } else {
        bounds.height - below
    };
    let height = (space - 12.0).clamp(1.0, 600.0);
    let y = if opens_up { above - height } else { below };
    let y = y.clamp(12.0, (bounds.height - height - 12.0).max(12.0));
    Rectangle {
        x: trigger
            .x
            .clamp(12.0, (bounds.width - width - 12.0).max(12.0)),
        y,
        width,
        height,
    }
}
/// Read touch coordinates directly and otherwise use the available mouse position.
fn pointer(event: &Event, cursor: mouse::Cursor) -> Option<Point> {
    match event {
        Event::Touch(
            iced::touch::Event::FingerPressed { position, .. }
            | iced::touch::Event::FingerMoved { position, .. }
            | iced::touch::Event::FingerLifted { position, .. },
        ) => Some(*position),
        _ => cursor.position(),
    }
}
/// Recognize mouse button and touch presses that may activate a surface.
fn activation(event: &Event) -> bool {
    matches!(
        event,
        Event::Mouse(mouse::Event::ButtonPressed(_))
            | Event::Touch(iced::touch::Event::FingerPressed { .. })
    )
}
/// Capture Tab and publish traversal with Shift selecting the reverse direction.
fn traverse_status(event: &Event, shell: &mut Shell<'_, AppMessage>) -> bool {
    if let Event::Keyboard(iced::keyboard::Event::KeyPressed {
        key: iced::keyboard::Key::Named(iced::keyboard::key::Named::Tab),
        modifiers,
        ..
    }) = event
    {
        shell.publish(AppMessage::Status(Message::Traverse(modifiers.shift())));
        shell.capture_event();
        return true;
    }
    false
}
impl Widget<AppMessage, Theme, iced::Renderer> for Host<'_> {
    /// Retain physical hover and header geometry as the host's widget state.
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<PointerRegion>()
    }
    /// Initialize observed pointer membership from the application hover state.
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(PointerRegion {
            inside: self.component.hover,
            ..Default::default()
        })
    }
    /// Fill both dimensions of the application shell.
    fn size(&self) -> Size<Length> {
        Size::new(Length::Fill, Length::Fill)
    }
    /// Reconcile shell and panel children, clearing pending hover flags when application state
    /// catches up.
    fn diff(&mut self, tree: &mut widget::Tree) {
        let region = tree.state.downcast_mut::<PointerRegion>();
        if self.component.hover == region.inside {
            region.pending_open = false;
            region.rearmed = false;
        }
        tree.diff_children(&mut [self.content.as_widget_mut(), self.panel.as_widget_mut()]);
    }
    /// Measure header controls in their rendered order and reconcile focus when the foreground
    /// changes.
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let node = self
            .content
            .as_widget_mut()
            .layout(&mut tree.children[0], renderer, limits);
        /// Finds all three header rectangles regardless of the site's control ordering.
        #[derive(Default)]
        struct Anchors {
            /// Optional measured rectangle of the Status button.
            trigger: Option<Rectangle>,
            /// Optional measured rectangle of the Info button.
            info: Option<Rectangle>,
            /// Optional measured rectangle of the Settings button.
            settings: Option<Rectangle>,
        }
        impl widget::Operation for Anchors {
            /// Stop descending after all three header anchors are measured.
            fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
                if self.settings.is_none() || self.info.is_none() || self.trigger.is_none() {
                    operate(self);
                }
            }
            /// Match a container's widget ID to the appropriate header anchor.
            fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
                if id == Some(&widget::Id::new(TRIGGER_ID)) {
                    self.trigger = Some(bounds);
                } else if id == Some(&widget::Id::new(INFO_ID)) {
                    self.info = Some(bounds);
                } else if id == Some(&widget::Id::new(SETTINGS_ID)) {
                    self.settings = Some(bounds);
                }
            }
        }
        let mut anchors = Anchors::default();
        let layout = Layout::new(&node);
        self.content
            .as_widget_mut()
            .operate(&mut tree.children[0], layout, renderer, &mut anchors);
        let state = tree.state.downcast_mut::<PointerRegion>();
        state.trigger = anchors.trigger.unwrap_or_default();
        state.info = anchors.info.unwrap_or_default();
        state.settings = anchors.settings.unwrap_or_default();
        if (state.surface, state.fallback) != (self.surface, self.fallback) {
            let leaving_status = state.surface == Surface::Status;
            state.surface = self.surface;
            state.fallback = self.fallback;
            if self.surface != Surface::Status {
                crate::view::modal::handoff(
                    &mut self.content,
                    &mut tree.children[0],
                    layout,
                    renderer,
                    self.fallback,
                    leaving_status,
                );
            }
        }
        node
    }
    /// Forward application widget operations through the underlying shell.
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        // CLEANUP-IGNORE: Iced requires this child forwarding and update signature. Host routes foreground input while DetailText owns selection.
        self.content
            .as_widget_mut()
            .operate(&mut tree.children[0], layout, renderer, operation);
    }
    /// Settle outgoing input before hover opening, guard pending events and update header focus
    /// only after accepted presses.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, AppMessage>,
        viewport: &Rectangle,
    ) {
        if !self.component.open {
            let trigger = tree.state.downcast_ref::<PointerRegion>().trigger
                + (layout.position() - Point::ORIGIN);
            let inside = cursor.is_over(trigger);
            let region = tree.state.downcast_mut::<PointerRegion>();
            if let Some(message) = region.observe(event, inside) {
                region.pending_open =
                    region.inside && self.component.opens_on_entry(self.nonempty, region.rearmed);
                if region.pending_open {
                    // The outgoing tree still owns any held press in this batch.
                    // Settle it before the next event can reach the trigger.
                    crate::view::modal::retire_pointer(
                        &mut self.content,
                        &mut tree.children[0],
                        layout,
                        renderer,
                        shell,
                        viewport,
                    );
                }
                shell.publish(AppMessage::Status(message));
            }
            // The runtime reduces hover after collecting this window event
            // batch. The physical edge already admitted Status. Keep only the
            // real trigger's press/release, lifecycle and modifier bookkeeping.
            if region.pending_open && self.nonempty {
                if traverse_status(event, shell) {
                    return;
                }
                match event {
                    Event::Keyboard(iced::keyboard::Event::KeyPressed {
                        key: iced::keyboard::Key::Named(iced::keyboard::key::Named::Escape),
                        ..
                    }) => {
                        shell.publish(AppMessage::Status(Message::Close));
                        region.pending_open = false;
                        shell.capture_event();
                        return;
                    }
                    Event::Window(_)
                    | Event::Waken
                    | Event::Keyboard(iced::keyboard::Event::ModifiersChanged(_)) => {}
                    Event::Mouse(
                        mouse::Event::ButtonPressed(_) | mouse::Event::ButtonReleased(_),
                    )
                    | Event::Touch(
                        iced::touch::Event::FingerPressed { .. }
                        | iced::touch::Event::FingerLifted { .. },
                    ) if pointer(event, cursor).is_some_and(|p| trigger.contains(p)) => {}
                    _ => {
                        shell.capture_event();
                        return;
                    }
                }
            }
        }
        crate::studio::keyed::report(shell, |shell| {
            self.content.as_widget_mut().update(
                &mut tree.children[0],
                event,
                layout,
                cursor,
                renderer,
                shell,
                viewport,
            );
        });
        if shell.is_event_captured()
            && matches!(
                event,
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
                    | Event::Touch(iced::touch::Event::FingerPressed { .. })
            )
            && let Some(point) = pointer(event, cursor)
        {
            let state = tree.state.downcast_ref::<PointerRegion>();
            let offset = layout.position() - Point::ORIGIN;
            let target = if (state.trigger + offset).contains(point) {
                Some(TRIGGER_ID)
            } else if self.surface == Surface::Page && (state.info + offset).contains(point) {
                Some(INFO_ID)
            } else if self.surface == Surface::Page && (state.settings + offset).contains(point) {
                Some(SETTINGS_ID)
            } else {
                None
            };
            if let Some(id) = target {
                self.content.as_widget_mut().operate(
                    &mut tree.children[0],
                    layout,
                    renderer,
                    &mut widget::operation::focusable::focus(id.into()),
                );
            } else {
                // A modal may consume the press before its underlying header
                // sees it. Only an accepted press elsewhere retires header focus.
                self.content.as_widget_mut().operate(
                    &mut tree.children[0],
                    layout,
                    renderer,
                    &mut crate::view::modal::release_header(true),
                );
            }
            shell.request_redraw();
        }
        if !shell.is_event_captured() {
            // CLEANUP-IGNORE: CPD joins this Tab action to required Iced draw/mouse methods; DetailText publishes a distinct focus observation.
            if !traverse_status(event, shell)
                && self.component.open
                && matches!(
                    event,
                    Event::Keyboard(_) | Event::InputMethod(_) | Event::Clipboard(_)
                )
            {
                shell.capture_event();
            }
        }
        // CLEANUP-IGNORE: CPD joins the update terminator to required draw/mouse trait forwarding; Host and DetailText own distinct messages and state.
    }
    // CLEANUP-IGNORE: Required Iced draw and mouse methods forward this host's child; DetailText has a distinct message and state owner.
    /// Render underlying shell content independently of the popup.
    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        self.content.as_widget().draw(
            &tree.children[0],
            renderer,
            theme,
            style,
            layout,
            cursor,
            viewport,
        );
    }
    // CLEANUP-IGNORE: Required Iced mouse dispatch forwards the host child, while other wrappers map their own layouts.
    /// Delegate pointer feedback to the shell's current interaction layer.
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        self.content.as_widget().mouse_interaction(
            &tree.children[0],
            layout,
            // CLEANUP-IGNORE: The fragment ends a child call and starts an unrelated overlay signature; panel construction differs by owner.
            cursor,
            viewport,
            renderer,
        )
    }
    /// Expose the open nonempty popup or protect its trigger from an underlying menu.
    fn overlay<'b>(
        &'b mut self,
        tree: &'b mut widget::Tree,
        layout: Layout<'b>,
        renderer: &iced::Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'b, AppMessage, Theme, iced::Renderer>> {
        let trigger = tree.state.downcast_ref::<PointerRegion>().trigger
            + (layout.position() - Point::ORIGIN)
            + translation;
        if self.component.open && self.nonempty {
            Some(overlay::Element::new(Box::new(Popup {
                content: &mut self.panel,
                tree: &mut tree.children[1],
                pointer_region: tree.state.downcast_mut::<PointerRegion>(),
                viewport: *viewport,
                trigger,
            })))
        } else {
            let child = self.content.as_widget_mut().overlay(
                &mut tree.children[0],
                layout,
                renderer,
                viewport,
                translation,
            )?;
            if !self.nonempty {
                return Some(child);
            }
            Some(overlay::Element::new(Box::new(BelowStatus {
                child,
                trigger,
            })))
        }
    }
}

/// Protects a visible Status trigger from premature dismissal of an underlying overlay. The overlay
/// sees an entire event batch first. Keep the covered menu available when Status closes.
struct BelowStatus<'a> {
    /// Existing menu kept mounted while the trigger accepts an incoming press.
    child: overlay::Element<'a, AppMessage, Theme, iced::Renderer>,
    /// Translated trigger bounds used to distinguish Status activation.
    trigger: Rectangle,
}

impl overlay::Overlay<AppMessage, Theme, iced::Renderer> for BelowStatus<'_> {
    /// Retain the wrapped overlay's own layout and dimensions.
    fn layout(&mut self, renderer: &iced::Renderer, bounds: Size) -> layout::Node {
        self.child.as_overlay_mut().layout(renderer, bounds)
    }

    /// Leave a press on an unobscured trigger for Status, forwarding other events to the underlying
    /// menu.
    fn update(
        &mut self,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, AppMessage>,
    ) {
        if activation(event)
            && let Some(point) = pointer(event, cursor)
            && self.trigger.contains(point)
            && self.mouse_interaction(layout, mouse::Cursor::Available(point), renderer)
                == mouse::Interaction::None
        {
            return;
        }
        self.child
            .as_overlay_mut()
            .update(event, layout, cursor, renderer, shell);
    }

    /// Draw the retained menu with its original overlay styling.
    fn draw(
        &self,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
    ) {
        self.child
            .as_overlay()
            .draw(renderer, theme, style, layout, cursor);
    }

    /// Use the underlying overlay's hit response to detect an obscured trigger.
    fn mouse_interaction(
        &self,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        self.child
            .as_overlay()
            .mouse_interaction(layout, cursor, renderer)
    }

    /// Keep underlying menu operations available while Status is closed.
    fn operate(
        &mut self,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        self.child
            .as_overlay_mut()
            .operate(layout, renderer, operation);
    }

    /// Expose any nested overlay supplied by the retained menu.
    fn overlay<'a>(
        &'a mut self,
        layout: Layout<'a>,
        renderer: &iced::Renderer,
    ) -> Option<overlay::Element<'a, AppMessage, Theme, iced::Renderer>> {
        self.child.as_overlay_mut().overlay(layout, renderer)
    }
}

/// Routes popup input while preserving the shared trigger and detail context menus.
struct Popup<'a, 'b> {
    /// Mutable panel content borrowed from the host.
    content: &'a mut Element<'b, AppMessage>,
    /// Retained panel tree used for layout and text selection.
    tree: &'a mut widget::Tree,
    /// Shared hover tracking for movement between the panel and trigger.
    pointer_region: &'a mut PointerRegion,
    /// Window rectangle used for panel rendering and descendant overlays.
    viewport: Rectangle,
    /// Window-relative anchor for placement and pointer admission.
    trigger: Rectangle,
}
impl overlay::Overlay<AppMessage, Theme, iced::Renderer> for Popup<'_, '_> {
    /// Allow the panel's detail context menu to appear above Status.
    fn overlay<'a>(
        &'a mut self,
        layout: Layout<'a>,
        renderer: &iced::Renderer,
    ) -> Option<overlay::Element<'a, AppMessage, Theme, iced::Renderer>> {
        self.content.as_widget_mut().overlay(
            self.tree,
            layout,
            renderer,
            &self.viewport,
            Vector::ZERO,
        )
    }
    /// Measure within available space and align a short upward panel next to its trigger.
    fn layout(&mut self, renderer: &iced::Renderer, bounds: Size) -> layout::Node {
        self.viewport = Rectangle::with_size(bounds);
        let rect = panel_bounds(bounds, self.trigger);
        let panel = self.content.as_widget_mut().layout(
            self.tree,
            renderer,
            &layout::Limits::new(Size::new(rect.width, 0.0), rect.size()),
        );
        // The available space is a limit. Keep a short upward popup next to
        // its trigger instead of anchoring it to the far edge of that space.
        let y = if rect.y < self.trigger.y {
            rect.y + rect.height - panel.size().height
        } else {
            rect.y
        };
        panel.move_to(Point::new(rect.x, y))
    }
    /// Paint notification content inside the recorded window viewport.
    fn draw(
        &self,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
    ) {
        self.content.as_widget().draw(
            self.tree,
            renderer,
            theme,
            style,
            layout,
            cursor,
            &self.viewport,
        );
    }
    /// Expose the panel's controls to widget operations using their popup layout.
    fn operate(
        &mut self,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        self.content
            .as_widget_mut()
            .operate(self.tree, layout, renderer, operation);
    }
    /// Track hover across the trigger gap and handle outside presses, Escape and Tab unless a
    /// nested menu takes precedence.
    fn update(
        &mut self,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, AppMessage>,
    ) {
        let trigger = self.trigger;
        let panel = layout.bounds();
        let y = (trigger.y + trigger.height).min(panel.y + panel.height);
        let gap = Rectangle {
            x: trigger.x.max(panel.x),
            y,
            width: ((trigger.x + trigger.width).min(panel.x + panel.width)
                - trigger.x.max(panel.x))
            .max(0.0),
            height: (panel.y.max(trigger.y) - y).max(0.0),
        };
        let point = pointer(event, cursor);
        let inside = point.is_some_and(|point| {
            trigger.contains(point) || panel.contains(point) || gap.contains(point)
        });
        let menu_open = self
            .content
            .as_widget_mut()
            .overlay(self.tree, layout, renderer, &self.viewport, Vector::ZERO)
            .is_some();
        if !menu_open && let Some(message) = self.pointer_region.observe(event, inside) {
            shell.publish(AppMessage::Status(message));
        }
        if !menu_open
            && activation(event)
            && !point.is_some_and(|point| panel.contains(point) || trigger.contains(point))
        {
            shell.publish(AppMessage::Status(Message::Outside));
            shell.capture_event();
            return;
        }
        if !menu_open
            && matches!(
                event,
                Event::Keyboard(iced::keyboard::Event::KeyPressed {
                    key: iced::keyboard::Key::Named(iced::keyboard::key::Named::Escape),
                    ..
                })
            )
        {
            shell.publish(AppMessage::Status(Message::Close));
            shell.capture_event();
            return;
        }
        if !menu_open && traverse_status(event, shell) {
            return;
        }
        self.content.as_widget_mut().update(
            self.tree,
            event,
            layout,
            cursor,
            renderer,
            shell,
            &self.viewport,
        );
        if (menu_open
            && matches!(
                event,
                Event::Keyboard(
                    iced::keyboard::Event::KeyPressed { .. }
                        | iced::keyboard::Event::KeyReleased { .. }
                )
            ))
            || (point.is_some_and(|point| panel.contains(point))
                && matches!(event, Event::Mouse(_) | Event::Touch(_)))
        {
            shell.capture_event();
        }
    }
    /// Resolve popup pointer feedback against the panel and stored viewport.
    fn mouse_interaction(
        &self,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        self.content.as_widget().mouse_interaction(
            self.tree,
            layout,
            cursor,
            &self.viewport,
            renderer,
        )
    }
}

/// Adds focus observation and a read-only context menu to notice details.
struct DetailText<'a> {
    /// Notice identity used for focus, selection and copy messages.
    id: NoticeId,
    /// Current notice version used to retire obsolete context menus.
    presentation: Presentation,
    /// Retained read-only editor responsible for selecting detail text.
    content: Element<'a, Message>,
    /// Theme class applied to the detail context menu.
    menu_class: <Theme as menu::Catalog>::Class<'a>,
}
/// Stores focus observations and the current context menu interaction.
#[derive(Default)]
struct DetailState {
    /// Last detail focus state reported to the component.
    focused: bool,
    /// Notice version associated with the retained menu.
    presentation: Option<Presentation>,
    /// Context menu anchor, absent while the menu is closed.
    position: Option<Point>,
    /// Iced menu state retained across overlay renders.
    menu: menu::State,
    /// Index of the highlighted context menu action, if any.
    hovered: Option<usize>,
}
/// Checks whether any descendant of the detail editor owns focus.
#[derive(Default)]
struct DetailFocus {
    /// Whether a visited detail control reported focus.
    focused: bool,
}
impl widget::Operation for DetailFocus {
    /// Inspect descendants of the retained text editor.
    fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
        operate(self);
    }
    /// Accumulate focus from each visited focusable widget.
    fn focusable(
        &mut self,
        _: Option<&widget::Id>,
        _: Rectangle,
        state: &mut dyn widget::operation::Focusable,
    ) {
        self.focused |= state.is_focused();
    }
}

/// The retained Iced editor owns word and line selection. Only read-only
/// bindings are admitted, including the native clipboard and context menu.
pub(super) fn editor<'a>(
    notice: &'a crate::view_model::notices::Notice,
    detail: Option<&'a Detail>,
) -> Element<'a, Message> {
    let detail: Element<'a, Message> = if let Some(detail) = detail {
        let id = notice.id;
        iced::widget::text_editor(&detail.content)
            .id(Control::Detail(id).id())
            .size(NOTICE_TEXT_SIZE)
            .padding(0)
            .wrapping(iced::advanced::text::Wrapping::WordOrGlyph)
            .on_action(move |action| Message::SelectDetail(id, action))
            .key_binding(|press| {
                use iced::widget::text_editor::Binding;
                let binding = Binding::from_key_press(press)?;
                matches!(
                    binding,
                    Binding::Copy
                        | Binding::Move(_)
                        | Binding::Select(_)
                        | Binding::SelectWord
                        | Binding::SelectLine
                        | Binding::SelectAll
                        | Binding::Unfocus
                )
                .then_some(binding)
            })
            .style(|theme: &Theme, _| iced::widget::text_editor::Style {
                background: iced::Color::TRANSPARENT.into(),
                border: iced::Border::default(),
                placeholder: theme.tokens().neutral_foreground1,
                value: theme.tokens().neutral_foreground1,
                selection: theme.tokens().brand_background2,
            })
            .into()
    } else {
        iced::widget::text(&notice.detail)
            .size(NOTICE_TEXT_SIZE)
            .wrapping(iced::advanced::text::Wrapping::WordOrGlyph)
            .into()
    };
    detail_text(notice.id, notice.presentation().clone(), detail)
}

/// Wrap notice text with version-aware focus tracking and context commands.
pub(super) fn detail_text(
    id: NoticeId,
    presentation: Presentation,
    content: Element<'_, Message>,
) -> Element<'_, Message> {
    Element::new(DetailText {
        id,
        presentation,
        content,
        menu_class: <Theme as menu::Catalog>::default(),
    })
}
impl Widget<Message, Theme, iced::Renderer> for DetailText<'_> {
    /// Use the embedded notice editor's size request.
    fn size(&self) -> Size<Length> {
        self.content.as_widget().size()
    }
    /// Identify the retained focus and menu state for notice text.
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<DetailState>()
    }
    /// Initialize the detail wrapper without a menu or focus observation.
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(DetailState::default())
    }
    /// Close a stale context menu when the notice presentation changes and reconcile its editor.
    fn diff(&mut self, tree: &mut widget::Tree) {
        let state = tree.state.downcast_mut::<DetailState>();
        if state.presentation.as_ref() != Some(&self.presentation) {
            state.presentation = Some(self.presentation.clone());
            state.position = None;
        }
        // CLEANUP-IGNORE: DetailText owns one child and Host owns two; following layout/operate signatures are required by Iced.
        tree.diff_children(std::slice::from_mut(&mut self.content));
    }
    // CLEANUP-IGNORE: Iced requires explicit child layout and operation forwarding for this focus-observing widget.
    /// Lay out the read-only editor within the notice row constraints.
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        self.content
            .as_widget_mut()
            .layout(&mut tree.children[0], renderer, limits)
        // CLEANUP-IGNORE: Iced's child operation forwarding overlaps the layout terminator and update signature; these widgets own different interaction behavior.
    }
    /// Expose optional font measurements before forwarding editor operations.
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        if crate::integration_control::reporting_enabled() {
            use iced::advanced::text::Renderer as _;
            operation.custom(
                None,
                layout.bounds(),
                &mut crate::integration_control::status::DetailMetrics {
                    font: renderer.default_font(),
                    scale: renderer.scale_factor(),
                    size: NOTICE_TEXT_SIZE.into(),
                },
            );
        }
        // CLEANUP-IGNORE: Required child operation forwarding borders the widget update signature. DetailText reports editor metrics and routes selection.
        self.content
            .as_widget_mut()
            .operate(&mut tree.children[0], layout, renderer, operation);
    }
    // CLEANUP-IGNORE: Iced fixes this update signature; DetailText's selection and focus behavior differs from StatusText.
    /// Handle right-click menus and report editor focus while leaving wheel scrolling to the outer
    /// list.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, Message>,
        viewport: &Rectangle,
    ) {
        let state = tree.state.downcast_mut::<DetailState>();
        if state.position.is_some() {
            if activation(event)
                || matches!(
                    event,
                    Event::Keyboard(iced::keyboard::Event::KeyPressed { .. })
                        | Event::Window(
                            iced::window::Event::Unfocused | iced::window::Event::Resized(_)
                        )
                        | Event::Mouse(mouse::Event::WheelScrolled { .. })
                )
            {
                state.position = None;
                shell.invalidate_layout();
                shell.request_redraw();
                shell.capture_event();
            }
            return;
        }
        if matches!(
            event,
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Right))
        ) && cursor.is_over(layout.bounds())
            && cursor.is_over(*viewport)
        {
            state.position = cursor.position();
            state.hovered = None;
            shell.publish(Message::Activate(Control::Detail(self.id), Opening::Mouse));
            shell.invalidate_layout();
            shell.request_redraw();
            shell.capture_event();
            return;
        }
        // The outer list owns scrolling. Read-only text still handles selection and copying.
        if !matches!(event, Event::Mouse(mouse::Event::WheelScrolled { .. })) {
            self.content.as_widget_mut().update(
                &mut tree.children[0],
                event,
                layout,
                cursor,
                renderer,
                shell,
                viewport,
            );
        }
        let mut focus = DetailFocus::default();
        self.content
            .as_widget_mut()
            .operate(&mut tree.children[0], layout, renderer, &mut focus);
        let state = tree.state.downcast_mut::<DetailState>();
        if state.focused != focus.focused {
            state.focused = focus.focused;
            shell.publish(Message::Focused(Control::Detail(self.id), focus.focused));
        }
    }
    /// Offer Copy and Select All at the translated context menu anchor.
    fn overlay<'a>(
        &'a mut self,
        tree: &'a mut widget::Tree,
        _layout: Layout<'a>,
        _renderer: &iced::Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'a, Message, Theme, iced::Renderer>> {
        let state = tree.state.downcast_mut::<DetailState>();
        let position = state.position?;
        let menu_position = &mut state.position;
        let id = self.id;
        Some(
            menu::Menu::new(
                &mut state.menu,
                MENU,
                &mut state.hovered,
                &|(_, label)| (*label).to_owned(),
                move |(action, _)| {
                    *menu_position = None;
                    match action {
                        MenuCommand::Copy => Message::CopyDetail(id),
                        MenuCommand::SelectAll => {
                            Message::SelectDetail(id, iced::widget::text_editor::Action::SelectAll)
                        }
                    }
                },
                None,
                &self.menu_class,
            )
            .width(NOTICE_MENU_WIDTH)
            .padding([NOTICE_MENU_PADDING_Y, NOTICE_MENU_PADDING_X])
            .text_size(NOTICE_TEXT_SIZE)
            .overlay(position + translation, *viewport, 0.0, Length::Shrink),
        )
    }
    // CLEANUP-IGNORE: Iced fixes the draw signature shared by Decoration and StatusText. DetailText forwards its editor unchanged.
    /// Draw the underlying selectable notice editor unchanged.
    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        self.content.as_widget().draw(
            &tree.children[0],
            renderer,
            theme,
            style,
            layout,
            cursor,
            viewport,
        );
    }
    /// Use the detail editor's pointer response within its viewport.
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        self.content.as_widget().mouse_interaction(
            &tree.children[0],
            layout,
            cursor,
            viewport,
            renderer,
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn error_detail_offers_a_rendered_context_menu() {
        let mut renderer = crate::test_support::widgets::renderer();
        assert_eq!(
            MENU,
            &[
                (MenuCommand::Copy, "Copy"),
                (MenuCommand::SelectAll, "Select All")
            ]
        );
        let content = iced::widget::text_editor::Content::with_text("Complete error detail");
        let id = NoticeId(17);
        let mut detail = detail_text(
            id,
            Presentation::default(),
            iced::widget::text_editor(&content)
                .on_action(move |action| Message::SelectDetail(id, action))
                .into(),
        )
        .map(AppMessage::Status);
        let bounds = Rectangle::with_size(Size::new(420.0, 220.0));
        let mut tree = widget::Tree::new(&detail);
        tree.diff(detail.as_widget_mut());
        let mut pointer_region = PointerRegion::default();
        let mut popup = overlay::Nested::new(overlay::Element::new(Box::new(Popup {
            content: &mut detail,
            tree: &mut tree,
            pointer_region: &mut pointer_region,
            viewport: bounds,
            trigger: Rectangle::new(Point::new(80.0, 0.0), Size::new(192.0, 34.0)),
        })));
        for action in 0..3 {
            let node = popup.layout(&renderer, bounds.size());
            let position = node.children()[0].bounds().position() + Vector::new(12.0, 12.0);
            let cursor = mouse::Cursor::Available(position);
            let mut messages = Vec::new();
            popup.update(
                &Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Right)),
                Layout::new(&node),
                cursor,
                &renderer,
                &mut crate::test_support::widgets::shell(&mut messages),
            );
            let node = popup.layout(&renderer, bounds.size());
            assert_eq!(
                node.children().len(),
                2,
                "Error details must expose a nested text menu"
            );
            let menu_bounds = node.children()[1].children()[0].bounds();
            assert_eq!(menu_bounds.width, 124.0);
            assert!((menu_bounds.height - 56.4).abs() < 0.01, "{menu_bounds:?}");
            renderer.reset(bounds);
            popup.draw(
                &mut renderer,
                &crate::fluent_theme::app_theme(false),
                &renderer::Style::default(),
                Layout::new(&node),
                cursor,
            );
            let viewport =
                iced::widget::shader::Viewport::with_physical_size(Size::new(420, 220), 1.0);
            let pixels = renderer.screenshot(&viewport, Color::WHITE);
            let painted = pixels
                .chunks_exact(4)
                .enumerate()
                .filter(|(i, pixel)| {
                    menu_bounds.contains(Point::new((i % 420) as f32, (i / 420) as f32))
                        && pixel[..3].iter().any(|channel| *channel < 160)
                })
                .count();
            assert!(painted > 30, "The menu must paint readable content");
            messages.clear();
            let selection = if action == 2 {
                Point::ORIGIN
            } else {
                menu_bounds.position()
                    + Vector::new(12.0, menu_bounds.height * (action as f32 + 0.5) / 2.0)
            };
            for event in [
                Event::Mouse(mouse::Event::CursorMoved {
                    position: selection,
                }),
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
            ] {
                popup.update(
                    &event,
                    Layout::new(&node),
                    mouse::Cursor::Available(selection),
                    &renderer,
                    &mut crate::test_support::widgets::shell(&mut messages),
                );
            }
            match action {
                0 => assert!(messages.iter().any(|m| matches!(m, AppMessage::Status(Message::CopyDetail(found)) if *found == id))),
                1 => assert!(messages.iter().any(|m| matches!(m, AppMessage::Status(Message::SelectDetail(found, iced::widget::text_editor::Action::SelectAll)) if *found == id))),
                _ => {}
            }
            assert!(!messages.iter().any(|m| matches!(
                m,
                AppMessage::Status(Message::Close | Message::Outside | Message::Hover(false))
            )));
            assert_eq!(popup.layout(&renderer, bounds.size()).children().len(), 1);
        }
    }

    #[test]
    fn healthy_trigger_pointer_exit_removes_outline_without_losing_keyboard_focus() {
        use iced::advanced::widget::operation::Focusable;
        let mut renderer = crate::test_support::widgets::renderer();
        let viewport = iced::widget::shader::Viewport::with_physical_size(Size::new(240, 64), 1.0);
        let bounds = Rectangle::with_size(Size::new(240.0, 64.0));
        let theme = crate::fluent_theme::app_theme(false);
        let component = Component::default();
        let notices = NoticeStore::default();
        let mut control = component.trigger(&notices, false);
        let mut tree = widget::Tree::new(&control);
        tree.diff(control.as_widget_mut());
        let node = control
            .as_widget_mut()
            .layout(
                &mut tree,
                &renderer,
                &layout::Limits::new(Size::ZERO, bounds.size()),
            )
            .move_to(Point::new(16.0, 16.0));
        let paint = |control: &Element<'_, Message>,
                     renderer: &mut iced::Renderer,
                     tree: &widget::Tree| {
            renderer.reset(bounds);
            control.as_widget().draw(
                tree,
                renderer,
                &theme,
                &renderer::Style::default(),
                Layout::new(&node),
                mouse::Cursor::Unavailable,
                &bounds,
            );
            renderer
                .screenshot(&viewport, Color::WHITE)
                .chunks_exact(4)
                .filter(|pixel| pixel[0] < 30 && pixel[1] > 80 && pixel[1] < 160 && pixel[2] > 170)
                .count()
        };
        tree.state.downcast_mut::<ButtonState>().focus();
        assert!(paint(&control, &mut renderer, &tree) > 10);
        let mut messages = Vec::new();
        control.as_widget_mut().update(
            &mut tree,
            &Event::Mouse(mouse::Event::CursorMoved {
                position: Point::ORIGIN,
            }),
            Layout::new(&node),
            mouse::Cursor::Available(Point::ORIGIN),
            &renderer,
            &mut crate::test_support::widgets::shell(&mut messages),
            &bounds,
        );
        assert!(tree.state.downcast_ref::<ButtonState>().is_focused());
        assert_eq!(
            paint(&control, &mut renderer, &tree),
            0,
            "healthy Status retained its blue outline after pointer exit"
        );
        tree.state.downcast_mut::<ButtonState>().focus();
        assert!(paint(&control, &mut renderer, &tree) > 10);
    }

    #[test]
    fn status_entry_publishes_the_outgoing_terminal_before_hover_in_the_same_batch() {
        use crate::test_support::widgets::{pointer_event, renderer};
        let renderer = renderer();
        let component = Component::default();
        let bounds = Rectangle::with_size(Size::new(200., 50.));
        let point = Point::new(35., 6.);
        let slider = iced::widget::slider(0..=100, 0, |_| AppMessage::Status(Message::Outside))
            .on_release(AppMessage::Status(Message::Close));
        let trigger = iced::widget::container(iced::widget::space())
            .width(200)
            .height(22)
            .id(TRIGGER_ID);
        let mut host = Element::new(Host {
            content: iced::widget::column![slider, trigger].into(),
            panel: iced::widget::space().into(),
            component: &component,
            nonempty: true,
            surface: Surface::Page,
            fallback: None,
        });
        let mut tree = widget::Tree::new(&host);
        tree.diff(host.as_widget_mut());
        let node = host.as_widget_mut().layout(
            &mut tree,
            &renderer,
            &layout::Limits::new(Size::ZERO, bounds.size()),
        );
        let position = tree.state.downcast_ref::<PointerRegion>().trigger.center();
        let mut send = |event: Event, point| {
            let mut messages = Vec::new();
            host.as_widget_mut().update(
                &mut tree,
                &event,
                Layout::new(&node),
                mouse::Cursor::Available(point),
                &renderer,
                &mut crate::test_support::widgets::shell(&mut messages),
                &bounds,
            );
            messages
        };
        assert!(matches!(
            send(pointer_event(true, false, point), point).as_slice(),
            [AppMessage::Status(Message::Outside)]
        ));
        assert!(matches!(
            send(
                Event::Mouse(mouse::Event::CursorMoved { position }),
                position
            )
            .as_slice(),
            [
                AppMessage::Status(Message::Close),
                AppMessage::Status(Message::Hover(true))
            ]
        ));
        assert!(send(pointer_event(false, false, position), position).is_empty());
    }

    #[test]
    fn batched_pointer_edges_rearm_a_manually_closed_panel_without_focus_changes() {
        let mut component = Component::default();
        component.hover(true, true);
        component.close();
        component.focus = Some(Control::Trigger);
        let mut region = PointerRegion {
            inside: true,
            ..Default::default()
        };
        let moved = Event::Mouse(mouse::Event::CursorMoved {
            position: Point::ORIGIN,
        });
        let messages: Vec<_> = [true, false, false, true, true]
            .into_iter()
            .filter_map(|inside| region.observe(&moved, inside))
            .collect();
        assert!(
            !component.open,
            "input collection does not mutate application state"
        );
        assert_eq!(
            messages.len(),
            2,
            "unchanged pointer positions remain quiet"
        );
        for message in messages {
            let Message::Hover(inside) = message else {
                panic!("pointer regions emit only hover transitions");
            };
            component.hover(inside, true);
        }
        assert!(component.open);
        assert!(!component.latch);
        assert_eq!(component.focus, Some(Control::Trigger));
    }

    #[test]
    fn cursor_exit_rearms_hover_even_when_no_notices_are_present() {
        let mut component = Component::default();
        component.hover(true, true);
        component.close();
        let mut region = PointerRegion {
            inside: true,
            ..Default::default()
        };
        let Some(Message::Hover(inside)) =
            region.observe(&Event::Mouse(mouse::Event::CursorLeft), true)
        else {
            panic!("cursor exit must settle the physical pointer region");
        };
        component.hover(inside, false);
        assert!(!component.open);
        assert!(!component.latch);
        assert!(
            region
                .observe(&Event::Mouse(mouse::Event::CursorLeft), true)
                .is_none()
        );
        let moved = Event::Mouse(mouse::Event::CursorMoved {
            position: Point::ORIGIN,
        });
        let Some(Message::Hover(inside)) = region.observe(&moved, true) else {
            panic!("reentry is a new pointer edge");
        };
        component.hover(inside, true);
        assert!(component.open);
    }
}
