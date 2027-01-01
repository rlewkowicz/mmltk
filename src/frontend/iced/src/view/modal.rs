//! Input custody for the permanent shell and the surfaces stacked over it.
use super::{file_dialog, settings, status};
use crate::fluent_theme::{Element, Theme};
use crate::message::Message;
use crate::view_model::ApplicationModel;
use iced::advanced::widget::operation::{self, Focusable};
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, widget};
use iced::{Event, Length, Rectangle, Size, Vector};

/// Identifies the shell surface currently entitled to handle input.
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Surface {
    /// The active workspace can receive ordinary interaction.
    #[default]
    Page,
    /// The native file picker occupies the modal layer.
    FileDialog,
    /// Preferences or system information covers the workspace.
    Settings,
    /// Confirmation of a settings reset takes precedence over preferences.
    Reset,
    /// The status popup temporarily owns the foreground.
    Status,
}

impl Surface {
    /// Choose reset, settings, file picker or page in descending modal priority.
    pub(crate) fn modal(model: &ApplicationModel, settings: &settings::Component) -> Self {
        if settings.reset_confirmation() {
            Self::Reset
        } else if settings.is_open() {
            Self::Settings
        } else if model.dialog_context().is_some() {
            Self::FileDialog
        } else {
            Self::Page
        }
    }

    /// Choose a recovery focus target, using Status when the picker cannot be stopped.
    pub(super) fn fallback(self, model: &ApplicationModel) -> Option<&'static str> {
        match self {
            Self::Page | Self::Status => None,
            Self::FileDialog if model.dialog_stop_available() => Some(file_dialog::STOP_STABLE_ID),
            Self::FileDialog => Some(status::TRIGGER_ID),
            Self::Settings => Some(settings::CLOSE_ID),
            Self::Reset => Some(settings::CANCEL_RESET_ID),
        }
    }
}

/// Handles a named key with lazy access to the focused child ID.
type KeyPress<'a, M> = Box<
    dyn Fn(iced::keyboard::key::Named, &mut dyn FnMut() -> Option<widget::Id>) -> Option<M> + 'a,
>;

/// Controls how an inactive subtree remains visible and observes updates.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Cover {
    /// Preserve passive observations and ongoing display updates.
    Inert,
    /// Display the covered content but defer sensor notifications until
    /// the group's compiled action guards can accept the first measurement.
    Suspend,
    /// Keep the live widget tree and geometry without exposing its controls.
    Hidden,
}

/// Wrap content with foreground input gating and passive display updates by default.
pub(crate) fn layer<'a, M: 'a>(active: bool, content: impl Into<Element<'a, M>>) -> Layer<'a, M> {
    Layer {
        active,
        content: content.into(),
        on_key_press: None,
        escape: None,
        trigger: None,
        cover: Cover::Inert,
    }
}

/// Keeps child geometry and state alive while controlling access to input.
pub(crate) struct Layer<'a, M> {
    /// Whether this layer accepts interactive events and exposes child overlays.
    active: bool,
    /// Single retained element whose interaction is gated.
    content: Element<'a, M>,
    /// Optional application shortcut checked before the child receives a named key.
    on_key_press: Option<KeyPress<'a, M>>,
    /// Dismissal message factory for an unhandled Escape in a focused group.
    escape: Option<Box<dyn Fn() -> M + 'a>>,
    /// Control eligible for focus restoration when dismissal availability changes.
    trigger: Option<widget::Id>,
    /// Visibility and update policy while another surface is active.
    cover: Cover,
}

impl<'a, M> Layer<'a, M> {
    /// Choose the inactive subtree's drawing and observation behavior.
    pub(crate) fn cover(mut self, cover: Cover) -> Self {
        self.cover = cover;
        self
    }

    /// Application modal shortcuts take precedence. An authored group only
    /// dismisses on a focused Escape left unhandled by its descendants.
    pub(crate) fn escape_group(mut self, message: Option<M>, trigger: Option<String>) -> Self
    where
        M: Clone + 'a,
    {
        if let Some(message) = message {
            self.escape = Some(Box::new(move || message.clone()));
        }
        self.trigger = trigger.map(widget::Id::from);
        self
    }

    /// Install a shortcut handler that captures a named key when it returns a message.
    pub(crate) fn on_key_press(
        mut self,
        handle: impl Fn(iced::keyboard::key::Named, &mut dyn FnMut() -> Option<widget::Id>) -> Option<M>
        + 'a,
    ) -> Self {
        self.on_key_press = Some(Box::new(handle));
        self
    }
}

impl<'a, M: 'a> From<Layer<'a, M>> for Element<'a, M> {
    /// Mount the input gate as an ordinary Iced element.
    fn from(layer: Layer<'a, M>) -> Self {
        Element::new(layer)
    }
}

/// Retains committed activation and focus transitions across layout passes.
#[derive(Default)]
struct State {
    /// Foreground state recorded at the last committed layout.
    active: bool,
    /// Whether outgoing pointer input must be retired at the next update.
    cancel: bool,
    /// Whether the last committed group offered Escape dismissal.
    dismissible: bool,
    /// Focused opener to restore if admission removed its focus.
    return_focus: Option<widget::Id>,
}

/// Look up the focused descendant's widget ID when one is exposed.
pub(crate) fn focused<M>(
    content: &mut Element<'_, M>,
    tree: &mut widget::Tree,
    layout: Layout<'_>,
    renderer: &iced::Renderer,
) -> Option<widget::Id> {
    let mut find = operation::focusable::find_focused();
    content
        .as_widget_mut()
        .operate(tree, layout, renderer, &mut operation::black_box(&mut find));
    match widget::Operation::finish(&find) {
        operation::Outcome::Some(id) => Some(id),
        _ => None,
    }
}

/// Both a physical Status entry and a newly composed modal end the outgoing
/// gesture. Only its owner can publish a terminal action. Capture applies
/// to the synthetic event and must not consume the next physical input.
pub(super) fn retire_pointer<M>(
    content: &mut Element<'_, M>,
    tree: &mut widget::Tree,
    layout: Layout<'_>,
    renderer: &iced::Renderer,
    shell: &mut Shell<'_, M>,
    viewport: &Rectangle,
) {
    for message in super::shared::transition::cancel_widget_input(
        content, tree, layout, renderer, shell, viewport,
    ) {
        shell.publish(message);
    }
}

/// Pass inspection and scrolling through covered content while excluding focus and text editing.
/// Covered controls also stay out of traversal counts.
struct Covered<'a>(
    /// Borrowed operation receiving the permitted observations.
    &'a mut dyn widget::Operation,
);
impl widget::Operation for Covered<'_> {
    /// Keep nested traversal subject to the same focus restrictions.
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
        self.0.traverse(&mut |op| visit(&mut Covered(op)));
    }
    /// Forward field metadata and bounds for inspection.
    fn field(&mut self, id: Option<&widget::Id>, bounds: Rectangle, field: operation::Field<'_>) {
        self.0.field(id, bounds, field);
    }
    /// Expose covered container identity and geometry.
    fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
        self.0.container(id, bounds);
    }
    /// Forward displayed text without exposing text input editing.
    fn text(&mut self, id: Option<&widget::Id>, bounds: Rectangle, text: &str) {
        self.0.text(id, bounds, text);
    }
    /// Forward scroll geometry, offset and scroll state to the visiting operation.
    fn scrollable(
        &mut self,
        id: Option<&widget::Id>,
        bounds: Rectangle,
        content: Rectangle,
        offset: Vector,
        state: &mut dyn operation::Scrollable,
    ) {
        self.0.scrollable(id, bounds, content, offset, state);
    }
    /// Permit custom observations on covered widgets.
    fn custom(
        &mut self,
        id: Option<&widget::Id>,
        bounds: Rectangle,
        value: &mut dyn std::any::Any,
    ) {
        self.0.custom(id, bounds, value);
    }
}

impl<M> Widget<M, Theme, iced::Renderer> for Layer<'_, M> {
    /// Adopt the wrapped content's requested size.
    fn size(&self) -> Size<Length> {
        self.content.as_widget().size()
    }
    /// Identify retained activation state across widget reconstruction.
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<State>()
    }
    /// Seed focus handling from initial activation and dismissal availability.
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(State {
            active: self.active,
            dismissible: self.escape.is_some(),
            ..State::default()
        })
    }
    /// Reconcile the one retained child against the current content.
    fn diff(&mut self, tree: &mut widget::Tree) {
        tree.diff_children(std::slice::from_mut(&mut self.content));
    }
    /// Lay out the child and reconcile focus and cancellation only during committed layout.
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let child = &mut tree.children[0];
        let node = self.content.as_widget_mut().layout(child, renderer, limits);
        // Only the committed layout has a complete, operable child tree.
        // Intrinsic probes cannot restore, cancel or consume pending focus.
        if crate::studio::intrinsic_measurement() {
            return node;
        }
        let state = tree.state.downcast_mut::<State>();
        let dismissible = self.escape.is_some();
        let previous = std::mem::replace(&mut state.dismissible, dismissible);
        if previous != dismissible
            && let Some(target) = &self.trigger
        {
            // Recomposition can also remove the trigger entirely. Only move
            // focus to a still eligible target. On reopening, do not revive a
            // second, competing focus retained inside the hidden subtree.
            let mut eligible = operation::focusable::is_focused(target.clone());
            let layout = Layout::new(&node);
            self.content.as_widget_mut().operate(
                child,
                layout,
                renderer,
                &mut operation::black_box(&mut eligible),
            );
            if let operation::Outcome::Some(focused) = widget::Operation::finish(&eligible)
                && (!dismissible || focused)
            {
                self.content.as_widget_mut().operate(
                    child,
                    layout,
                    renderer,
                    &mut operation::focusable::focus(target.clone()),
                );
            }
        }
        if self.active != state.active {
            state.active = self.active;
            let layout = Layout::new(&node);
            if self.active {
                if let Some(id) = state.return_focus.take() {
                    // Only an opener disabled by admission needs re-focusing.
                    self.content.as_widget_mut().operate(
                        child,
                        layout,
                        renderer,
                        &mut operation::focusable::focus(id),
                    );
                }
            } else {
                // An ordinary retained field keeps its actual focus, cursor and
                // selection. Covered operations expose only immutable observations.
                if state.return_focus.is_some()
                    && current_focus(&mut self.content, child, layout, renderer).other
                {
                    state.return_focus = None;
                }
                state.cancel = true;
            }
        } else if self.active {
            state.return_focus = None;
        }
        node
    }
    /// Expose full operations when active, filtered observations when covered and none when hidden.
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        let child = self.content.as_widget_mut();
        if self.active {
            child.operate(&mut tree.children[0], layout, renderer, operation);
        } else if self.cover != Cover::Hidden {
            child.operate(
                &mut tree.children[0],
                layout,
                renderer,
                &mut Covered(operation),
            );
        }
    }
    // CLEANUP-IGNORE: Required Iced update signature; foreground admission differs from immutable text observation.
    /// Retire outgoing input, limit background updates and prioritize application shortcuts before
    /// child handling.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, M>,
        viewport: &Rectangle,
    ) {
        let child = &mut tree.children[0];
        if std::mem::take(&mut tree.state.downcast_mut::<State>().cancel) {
            retire_pointer(&mut self.content, child, layout, renderer, shell, viewport);
        }
        if !self.active {
            if self.cover == Cover::Hidden
                || (self.cover == Cover::Suspend
                    && matches!(
                        event,
                        Event::Window(iced::window::Event::RedrawRequested(_))
                    ))
            {
                return;
            }
            if matches!(
                event,
                Event::Window(_)
                    | Event::Waken
                    | Event::Keyboard(iced::keyboard::Event::ModifiersChanged(_))
            ) {
                let mut messages = Vec::new();
                let mut local = shell.local(&mut messages);
                self.content.as_widget_mut().update(
                    child,
                    event,
                    layout,
                    mouse::Cursor::Unavailable,
                    renderer,
                    &mut local,
                    viewport,
                );
                *local.input_method_mut() = iced_runtime::core::InputMethod::Disabled;
                shell.merge(local, |message| message);
            }
            return;
        }
        if let Some(handle) = &self.on_key_press
            && let Event::Keyboard(iced::keyboard::Event::KeyPressed {
                key: iced::keyboard::Key::Named(key),
                ..
            }) = event
            && let Some(message) = handle(*key, &mut || {
                focused(&mut self.content, child, layout, renderer)
            })
        {
            shell.publish(message);
            shell.capture_event();
            return;
        }
        let captured = shell.is_event_captured();
        self.content
            .as_widget_mut()
            .update(child, event, layout, cursor, renderer, shell, viewport);
        if !shell.is_event_captured()
            && let Some(dismiss) = &self.escape
            && matches!(
                event,
                Event::Keyboard(iced::keyboard::Event::KeyPressed {
                    key: iced::keyboard::Key::Named(iced::keyboard::key::Named::Escape),
                    ..
                })
            )
            && focused(&mut self.content, child, layout, renderer).is_some()
        {
            shell.publish(dismiss());
            shell.capture_event();
            return;
        }
        if !captured
            && shell.is_event_captured()
            && matches!(
                event,
                Event::Keyboard(iced::keyboard::Event::KeyPressed {
                    key: iced::keyboard::Key::Named(
                        iced::keyboard::key::Named::Enter | iced::keyboard::key::Named::Space
                    ),
                    ..
                }) | Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left))
                    | Event::Activation(widget::Activation::Release { .. })
                    | Event::Touch(
                        iced::touch::Event::FingerLifted { .. }
                            | iced::touch::Event::FingerPressed { .. }
                    )
            )
        {
            tree.state.downcast_mut::<State>().return_focus =
                focused(&mut self.content, child, layout, renderer);
            // CLEANUP-IGNORE: CPD crosses the update terminator into required Iced draw forwarding; foreground cursor admission remains local.
        }
        // CLEANUP-IGNORE: Required Iced draw forwarding begins after this update terminator; foreground cursor admission is distinct.
    }
    // CLEANUP-IGNORE: Required Iced draw signature; the child and foreground cursor policy belong to this wrapper.
    /// Omit hidden background content and suppress hover state on covered surfaces.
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
        if !self.active && self.cover == Cover::Hidden {
            return;
        }
        self.content.as_widget().draw(
            &tree.children[0],
            renderer,
            theme,
            style,
            layout,
            if self.active {
                cursor
            } else {
                mouse::Cursor::Unavailable
            },
            // CLEANUP-IGNORE: CPD crosses the draw tail into the required mouse signature; foreground mouse admission is distinct.
            viewport,
        );
    }
    /// Query child pointer feedback only when the layer is active.
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        if self.active {
            self.content.as_widget().mouse_interaction(
                &tree.children[0],
                layout,
                cursor,
                viewport,
                renderer,
            )
        } else {
            mouse::Interaction::None
        }
    }
    /// Expose descendant overlays only for the foreground layer.
    fn overlay<'a>(
        &'a mut self,
        tree: &'a mut widget::Tree,
        layout: Layout<'a>,
        renderer: &iced::Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'a, M, Theme, iced::Renderer>> {
        if !self.active {
            return None;
        }
        self.content.as_widget_mut().overlay(
            &mut tree.children[0],
            layout,
            renderer,
            viewport,
            translation,
        )
    }
}

/// Clear focus from Status and optionally its neighboring header controls without disturbing the
/// editor.
pub(super) fn release_header(include_settings: bool) -> impl widget::Operation {
    /// Limits focus release to the requested portion of the application header.
    struct Release {
        /// Whether to clear Info and Settings in addition to Status.
        include_settings: bool,
        /// Whether traversal reached the last relevant header container.
        complete: bool,
    }
    impl widget::Operation for Release {
        /// Stop descending once the requested header range has been visited.
        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
            if !self.complete {
                visit(self);
            }
        }
        /// Mark the boundary at Status or Settings according to the requested scope.
        fn container(&mut self, id: Option<&widget::Id>, _: Rectangle) {
            let last = if self.include_settings {
                status::SETTINGS_ID
            } else {
                status::TRIGGER_ID
            };
            self.complete |= id == Some(&widget::Id::new(last));
        }
        /// Unfocus only the designated header controls.
        fn focusable(&mut self, id: Option<&widget::Id>, _: Rectangle, state: &mut dyn Focusable) {
            if id == Some(&widget::Id::new(status::TRIGGER_ID))
                || (self.include_settings
                    && [status::INFO_ID, status::SETTINGS_ID]
                        .into_iter()
                        .any(|control| id == Some(&widget::Id::new(control))))
            {
                state.unfocus();
            }
        }
    }
    Release {
        include_settings,
        complete: false,
    }
}

/// Distinguishes shared Status focus from focus held elsewhere in the surface.
#[derive(Default)]
struct Current {
    /// Whether the Status trigger currently has focus.
    trigger: bool,
    /// Whether another accessible control holds focus.
    other: bool,
}
impl widget::Operation for Current {
    /// Visit nested controls to discover competing focus.
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
        visit(self);
    }
    /// Record whether a focused control is the trigger or another widget.
    fn focusable(&mut self, id: Option<&widget::Id>, _: Rectangle, state: &mut dyn Focusable) {
        if state.is_focused() {
            if id == Some(&widget::Id::new(status::TRIGGER_ID)) {
                self.trigger = true;
            } else {
                self.other = true;
            }
        }
    }
}
/// Inspect focused controls without moving focus or changing caret position.
fn current_focus<M>(
    content: &mut Element<'_, M>,
    tree: &mut widget::Tree,
    layout: Layout<'_>,
    renderer: &iced::Renderer,
) -> Current {
    let mut current = Current::default();
    content
        .as_widget_mut()
        .operate(tree, layout, renderer, &mut current);
    current
}

/// Reconcile the one shared header trigger with focus restored by the incoming
/// surface. The ordinary Iced focus operation also clears competing focus.
pub(super) fn handoff(
    content: &mut Element<'_, Message>,
    tree: &mut widget::Tree,
    layout: Layout<'_>,
    renderer: &iced::Renderer,
    fallback: Option<&'static str>,
    returning_from_status: bool,
) {
    let current = current_focus(content, tree, layout, renderer);
    if current.other {
        if current.trigger {
            // A popup Tab may have focused the shared trigger. Release only
            // that focus; re-focusing the editor would move its caret.
            content
                .as_widget_mut()
                .operate(tree, layout, renderer, &mut release_header(false));
        }
    } else if !(returning_from_status && current.trigger)
        && let Some(id) = fallback
    {
        content.as_widget_mut().operate(
            tree,
            layout,
            renderer,
            &mut operation::focusable::focus(widget::Id::new(id)),
        );
    }
}

/// Every modal keeps Status in the same Tab cycle, including a dialog whose
/// Stop button is awaiting admission. Anonymous focusables participate by index.
pub(crate) fn traverse(reverse: bool) -> iced::Task<Message> {
    iced_runtime::task::effect(iced_runtime::Action::widget(cycle_focus(reverse)))
}

/// Construct a wrapping forward or backward focus operation using accessible widget order.
pub(crate) fn cycle_focus(reverse: bool) -> impl widget::Operation {
    use operation::focusable::Count;
    /// Applies a chosen focus index across named and anonymous controls.
    struct Select {
        /// Zero-based focusable position that should receive focus.
        index: usize,
        /// Position assigned to the next visited focusable control.
        next: usize,
    }
    impl widget::Operation for Select {
        /// Traverse eligible descendants in the same order used for counting.
        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
            visit(self);
        }
        /// Focus the selected position and release every competing control.
        fn focusable(&mut self, _: Option<&widget::Id>, _: Rectangle, state: &mut dyn Focusable) {
            if self.next == self.index {
                state.focus();
            } else {
                state.unfocus();
            }
            self.next += 1;
        }
    }
    /// Choose the preceding control, wrapping to the last when first or unfocused.
    fn previous(count: Count) -> Select {
        let index = count
            .focused
            .unwrap_or(0)
            .checked_sub(1)
            .unwrap_or(count.total.saturating_sub(1));
        Select { index, next: 0 }
    }
    /// Choose the following control, wrapping to the first when last or unfocused.
    fn next(count: Count) -> Select {
        let index = count
            .focused
            .filter(|&index| index + 1 < count.total)
            .map_or(0, |index| index + 1);
        Select { index, next: 0 }
    }
    operation::then(
        operation::focusable::count(),
        if reverse { previous } else { next },
    )
}
