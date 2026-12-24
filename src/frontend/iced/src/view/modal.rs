//! Input custody for the permanent shell and the surfaces stacked over it.
use super::{file_dialog, settings, status};
use crate::fluent_theme::{Element, Theme};
use crate::message::Message;
use crate::view_model::ApplicationModel;
use iced::advanced::widget::operation::{self, Focusable};
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, widget};
use iced::{Event, Length, Rectangle, Size, Vector};

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Surface {
    #[default]
    Page,
    FileDialog,
    Settings,
    Reset,
    Status,
}

impl Surface {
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

type KeyPress<'a, M> = Box<
    dyn Fn(iced::keyboard::key::Named, &mut dyn FnMut() -> Option<widget::Id>) -> Option<M> + 'a,
>;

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

pub(crate) struct Layer<'a, M> {
    active: bool,
    content: Element<'a, M>,
    on_key_press: Option<KeyPress<'a, M>>,
    escape: Option<Box<dyn Fn() -> M + 'a>>,
    trigger: Option<widget::Id>,
    cover: Cover,
}

impl<'a, M> Layer<'a, M> {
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
    fn from(layer: Layer<'a, M>) -> Self {
        Element::new(layer)
    }
}

#[derive(Default)]
struct State {
    active: bool,
    cancel: bool,
    dismissible: bool,
    return_focus: Option<widget::Id>,
}

fn focused<M>(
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
    let mut terminal = Vec::new();
    super::shared::transition::cancel_widget_input(
        content,
        tree,
        layout,
        renderer,
        &mut shell.local(&mut terminal),
        viewport,
    );
    for message in terminal {
        shell.publish(message);
    }
}

// Covered trees retain geometry, text, scroll and custom inspection operations.
// A traversal cannot count or focus a covered control, or edit its text input.
struct Covered<'a>(&'a mut dyn widget::Operation);
impl widget::Operation for Covered<'_> {
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
        self.0.traverse(&mut |op| visit(&mut Covered(op)));
    }
    fn field(&mut self, id: Option<&widget::Id>, bounds: Rectangle, field: operation::Field<'_>) {
        self.0.field(id, bounds, field);
    }
    fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
        self.0.container(id, bounds);
    }
    fn text(&mut self, id: Option<&widget::Id>, bounds: Rectangle, text: &str) {
        self.0.text(id, bounds, text);
    }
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
    fn size(&self) -> Size<Length> {
        self.content.as_widget().size()
    }
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<State>()
    }
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(State {
            active: self.active,
            dismissible: self.escape.is_some(),
            ..State::default()
        })
    }
    fn diff(&mut self, tree: &mut widget::Tree) {
        tree.diff_children(std::slice::from_mut(&mut self.content));
    }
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

pub(super) fn release_header(include_settings: bool) -> impl widget::Operation {
    struct Release {
        include_settings: bool,
        complete: bool,
    }
    impl widget::Operation for Release {
        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
            if !self.complete {
                visit(self);
            }
        }
        fn container(&mut self, id: Option<&widget::Id>, _: Rectangle) {
            let last = if self.include_settings {
                status::SETTINGS_ID
            } else {
                status::TRIGGER_ID
            };
            self.complete |= id == Some(&widget::Id::new(last));
        }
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

#[derive(Default)]
struct Current {
    trigger: bool,
    other: bool,
}
impl widget::Operation for Current {
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
        visit(self);
    }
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

pub(crate) fn cycle_focus(reverse: bool) -> impl widget::Operation {
    use operation::focusable::Count;
    struct Select {
        index: usize,
        next: usize,
    }
    impl widget::Operation for Select {
        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
            visit(self);
        }
        fn focusable(&mut self, _: Option<&widget::Id>, _: Rectangle, state: &mut dyn Focusable) {
            if self.next == self.index {
                state.focus();
            } else {
                state.unfocus();
            }
            self.next += 1;
        }
    }
    fn previous(count: Count) -> Select {
        let index = count
            .focused
            .unwrap_or(0)
            .checked_sub(1)
            .unwrap_or(count.total.saturating_sub(1));
        Select { index, next: 0 }
    }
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
