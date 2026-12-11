use crate::container;
use crate::core::layout::{self, Layout};
use crate::core::mouse;
use crate::core::overlay;
use crate::core::renderer;
use crate::core::text;
use crate::core::time::{Duration, Instant};
use crate::core::widget::{self, Widget};
use crate::core::window;
use crate::core::{Element, Event, Length, Padding, Pixels, Point, Rectangle, Shell, Size, Vector};

pub struct Tooltip<'a, Message, Theme = crate::Theme, Renderer = crate::Renderer>
where
    Theme: container::Catalog,
    Renderer: text::Renderer,
{
    content: Element<'a, Message, Theme, Renderer>,
    tooltip: Element<'a, Message, Theme, Renderer>,
    position: Position,
    gap: f32,
    padding: f32,
    snap_within_viewport: bool,
    delay: Option<Duration>,
    show_on_focus: bool,
    pinned: bool,
    target_id: Option<widget::Id>,
    class: Theme::Class<'a>,
}

impl<'a, Message, Theme, Renderer> Tooltip<'a, Message, Theme, Renderer>
where
    Theme: container::Catalog,
    Renderer: text::Renderer,
{
        const DEFAULT_PADDING: f32 = 5.0;

                pub fn new(
        content: impl Into<Element<'a, Message, Theme, Renderer>>,
        tooltip: impl Into<Element<'a, Message, Theme, Renderer>>,
        position: Position,
    ) -> Self {
        Tooltip {
            content: content.into(),
            tooltip: tooltip.into(),
            position,
            gap: 0.0,
            padding: Self::DEFAULT_PADDING,
            snap_within_viewport: true,
            delay: Some(Duration::ZERO),
            show_on_focus: false,
            pinned: false,
            target_id: None,
            class: Theme::default(),
        }
    }

        pub fn gap(mut self, gap: impl Into<Pixels>) -> Self {
        self.gap = gap.into().0;
        self
    }

        pub fn padding(mut self, padding: impl Into<Pixels>) -> Self {
        self.padding = padding.into().0;
        self
    }

    /// A disabled tooltip preserves the target widget and its focus and overlays.
    pub fn delay(mut self, delay: impl Into<Option<Duration>>) -> Self {
        self.delay = delay.into();
        self
    }

        pub fn snap_within_viewport(mut self, snap: bool) -> Self {
        self.snap_within_viewport = snap;
        self
    }

    /// Start a new visit when this position presents a replacement target.
    pub fn for_target(mut self, id: impl Into<widget::Id>) -> Self {
        self.target_id = Some(id.into());
        self
    }

    /// An explicitly picked target keeps its enabled label open until unpinned.
    pub fn pinned(mut self, pinned: bool) -> Self {
        self.pinned = pinned;
        self
    }

    /// Show the same passive overlay while the content has visible keyboard focus.
    pub fn show_on_focus(mut self) -> Self {
        self.show_on_focus = true;
        self
    }

        #[must_use]
    pub fn style(mut self, style: impl Fn(&Theme) -> container::Style + 'a) -> Self
    where
        Theme::Class<'a>: From<container::StyleFn<'a, Theme>>,
    {
        self.class = (Box::new(style) as container::StyleFn<'a, Theme>).into();
        self
    }

        #[cfg(feature = "advanced")]
    #[must_use]
    pub fn class(mut self, class: impl Into<Theme::Class<'a>>) -> Self {
        self.class = class.into();
        self
    }
}

impl<Message, Theme, Renderer> Widget<Message, Theme, Renderer>
    for Tooltip<'_, Message, Theme, Renderer>
where
    Theme: container::Catalog,
    Renderer: text::Renderer,
{
    fn diff(&mut self, tree: &mut widget::Tree) {
        let state = tree.state.downcast_mut::<State>();
        if state.delay != self.delay || state.pinned != self.pinned || state.target_id != self.target_id {
            state.target_id.clone_from(&self.target_id);
            state.delay = self.delay;
            state.pinned = self.pinned;
            state.pointer = Visit::Idle;
            state.keyboard = Visit::Idle;
        }
        tree.diff_children(&mut [self.content.as_widget_mut(), self.tooltip.as_widget_mut()]);
    }

    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(State::new(self.delay, self.pinned, self.target_id.clone()))
    }

    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<State>()
    }

    fn size(&self) -> Size<Length> {
        self.content.as_widget().size()
    }

    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        self.content
            .as_widget_mut()
            .layout(&mut tree.children[0], renderer, limits)
    }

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
        self.content.as_widget_mut().update(
            &mut tree.children[0],
            event,
            layout,
            cursor,
            renderer,
            shell,
            viewport,
        );

        let state = tree.state.downcast_mut::<State>();
        match event {
            Event::Window(window::Event::Unfocused) => state.window_focused = false,
            Event::Window(window::Event::Focused) => state.window_focused = true,
            _ => {}
        }
        let Some(delay) = self.delay.filter(|_| !self.pinned) else {
            return;
        };
        let now = match event {
            Event::Window(window::Event::RedrawRequested(now)) => *now,
            Event::Keyboard(_) | Event::Mouse(_) | Event::Touch(_)
            | Event::Window(window::Event::Unfocused | window::Event::Focused) => Instant::now(),
            _ => return,
        };
        let visible = layout.bounds().intersection(viewport).filter(|_| state.window_focused);
        let pointer = visible
            .and_then(|bounds| cursor.position_over(bounds))
            .filter(|_| !matches!(event, Event::Mouse(mouse::Event::CursorLeft)));
        let focus = if self.show_on_focus && visible.is_some() {
            let mut query = VisibleFocus(false);
            self.content.as_widget_mut().operate(
                &mut tree.children[0], layout, renderer, &mut query,
            );
            query.0.then(|| layout.bounds().center())
        } else {
            None
        };
        let previous = state.position();
        state.pointer.update(pointer, now, delay, shell);
        state.keyboard.update(focus, now, delay, shell);
        let position = state.position();
        if previous.is_some() != position.is_some() {
            shell.invalidate_layout_with(crate::core::shell::Diff::Overlay);
            if !matches!(event, Event::Window(window::Event::RedrawRequested(_))) {
                shell.request_redraw();
            }
        } else if self.position == Position::FollowCursor && previous != position {
            shell.request_redraw();
        }
    }

    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &Renderer,
    ) -> mouse::Interaction {
        self.content.as_widget().mouse_interaction(
            &tree.children[0],
            layout,
            cursor,
            viewport,
            renderer,
        )
    }

    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut Renderer,
        theme: &Theme,
        inherited_style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        self.content.as_widget().draw(
            &tree.children[0],
            renderer,
            theme,
            inherited_style,
            layout,
            cursor,
            viewport,
        );
    }

    fn overlay<'b>(
        &'b mut self,
        tree: &'b mut widget::Tree,
        layout: Layout<'b>,
        renderer: &Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'b, Message, Theme, Renderer>> {
        let state = tree.state.downcast_ref::<State>();

        let mut children = tree.children.iter_mut();

        let content = self.content.as_widget_mut().overlay(
            children.next().unwrap(),
            layout,
            renderer,
            viewport,
            translation,
        );

        let position = if self.pinned && self.delay.is_some() {
            Some(layout.bounds().center())
        } else {
            state.position()
        };
        let tooltip = if let Some(cursor_position) = position
            && content.is_none()
            && (layout.bounds() + translation).intersects(viewport)
        {
            Some(overlay::Element::new(Box::new(Overlay {
                position: layout.position() + translation,
                tooltip: &mut self.tooltip,
                tree: children.next().unwrap(),
                cursor_position,
                content_bounds: layout.bounds(),
                snap_within_viewport: self.snap_within_viewport,
                positioning: self.position,
                gap: self.gap,
                padding: self.padding,
                class: &self.class,
            })))
        } else {
            None
        };

        if content.is_some() || tooltip.is_some() {
            Some(
                overlay::Group::with_children(content.into_iter().chain(tooltip).collect())
                    .overlay(),
            )
        } else {
            None
        }
    }

    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        operation.container(None, layout.bounds());
        operation.traverse(&mut |operation| {
            self.content.as_widget_mut().operate(
                &mut tree.children[0],
                layout,
                renderer,
                operation,
            );
        });
    }
}

impl<'a, Message, Theme, Renderer> From<Tooltip<'a, Message, Theme, Renderer>>
    for Element<'a, Message, Theme, Renderer>
where
    Message: 'a,
    Theme: container::Catalog + 'a,
    Renderer: text::Renderer + 'a,
{
    fn from(
        tooltip: Tooltip<'a, Message, Theme, Renderer>,
    ) -> Element<'a, Message, Theme, Renderer> {
        Element::new(tooltip)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Position {
        #[default]
    Top,
        Bottom,
        Left,
        Right,
        FollowCursor,
}

struct State {
    delay: Option<Duration>,
    pinned: bool,
    target_id: Option<widget::Id>,
    window_focused: bool,
    pointer: Visit,
    keyboard: Visit,
}

impl State {
    fn new(delay: Option<Duration>, pinned: bool, target_id: Option<widget::Id>) -> Self {
        Self {
            delay,
            pinned,
            target_id,
            window_focused: true,
            pointer: Visit::Idle,
            keyboard: Visit::Idle,
        }
    }

    fn position(&self) -> Option<Point> {
        self.pointer.position().or_else(|| self.keyboard.position())
    }
}

#[derive(Debug, Clone, Copy, Default)]
enum Visit {
    #[default]
    Idle,
    Pending(Instant),
    Open(Point),
}

impl Visit {
    fn position(self) -> Option<Point> {
        match self {
            Self::Open(position) => Some(position),
            _ => None,
        }
    }

    fn update<Message>(
        &mut self,
        position: Option<Point>,
        now: Instant,
        delay: Duration,
        shell: &mut Shell<'_, Message>,
    ) {
        let Some(position) = position else {
            *self = Self::Idle;
            return;
        };
        let deadline = match *self {
            Self::Idle => now + delay,
            Self::Pending(deadline) => deadline,
            Self::Open(_) => {
                *self = Self::Open(position);
                return;
            }
        };
        if deadline <= now {
            *self = Self::Open(position);
        } else {
            *self = Self::Pending(deadline);
            shell.request_redraw_at(deadline);
        }
    }
}

/// End passive visits when a parent stops admitting pointer input to this
/// subtree. Keyboard hints remain eligible while the subtree is visible.
pub fn pointer_left<Message>(
    tree: &mut widget::Tree,
    visible: bool,
    shell: &mut Shell<'_, Message>,
) {
    if tree.tag == widget::tree::Tag::of::<State>() {
        let state = tree.state.downcast_mut::<State>();
        let was_open = state.position().is_some();
        state.pointer = Visit::Idle;
        if !visible {
            state.keyboard = Visit::Idle;
        }
        if was_open && state.position().is_none() {
            shell.invalidate_layout_with(crate::core::shell::Diff::Overlay);
            shell.request_redraw();
        }
    }
    for child in &mut tree.children {
        pointer_left(child, visible, shell);
    }
}

struct VisibleFocus(bool);

impl widget::Operation for VisibleFocus {
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
        if !self.0 {
            visit(self);
        }
    }

    fn focusable(&mut self, _: Option<&widget::Id>, _: Rectangle, state: &mut dyn widget::operation::Focusable) {
        self.0 |= state.is_focus_visible();
    }
}

struct Overlay<'a, 'b, Message, Theme, Renderer>
where
    Theme: container::Catalog,
    Renderer: text::Renderer,
{
    position: Point,
    tooltip: &'b mut Element<'a, Message, Theme, Renderer>,
    tree: &'b mut widget::Tree,
    cursor_position: Point,
    content_bounds: Rectangle,
    snap_within_viewport: bool,
    positioning: Position,
    gap: f32,
    padding: f32,
    class: &'b Theme::Class<'a>,
}

// Expose the painted label to text operations. A passive overlay has no
// focus, fields, or other interaction state to contribute to traversal.
struct LabelText<'a>(&'a mut dyn widget::Operation);

impl widget::Operation for LabelText<'_> {
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
        visit(self);
    }

    fn text(&mut self, id: Option<&widget::Id>, bounds: Rectangle, text: &str) {
        self.0.text(id, bounds, text);
    }
}

impl<Message, Theme, Renderer> overlay::Overlay<Message, Theme, Renderer>
    for Overlay<'_, '_, Message, Theme, Renderer>
where
    Theme: container::Catalog,
    Renderer: text::Renderer,
{
    fn layout(&mut self, renderer: &Renderer, bounds: Size) -> layout::Node {
        let viewport = Rectangle::with_size(bounds);

        let tooltip_layout = self.tooltip.as_widget_mut().layout(
            self.tree,
            renderer,
            &layout::Limits::new(
                Size::ZERO,
                if self.snap_within_viewport {
                    viewport.size()
                } else {
                    Size::INFINITE
                },
            )
            .shrink(Padding::new(self.padding)),
        );

        let text_bounds = tooltip_layout.bounds();
        let x_center = self.position.x + (self.content_bounds.width - text_bounds.width) / 2.0;
        let y_center = self.position.y + (self.content_bounds.height - text_bounds.height) / 2.0;

        let mut tooltip_bounds = {
            let offset = match self.positioning {
                Position::Top => Vector::new(
                    x_center,
                    self.position.y - text_bounds.height - self.gap - self.padding,
                ),
                Position::Bottom => Vector::new(
                    x_center,
                    self.position.y + self.content_bounds.height + self.gap + self.padding,
                ),
                Position::Left => Vector::new(
                    self.position.x - text_bounds.width - self.gap - self.padding,
                    y_center,
                ),
                Position::Right => Vector::new(
                    self.position.x + self.content_bounds.width + self.gap + self.padding,
                    y_center,
                ),
                Position::FollowCursor => {
                    let translation = self.position - self.content_bounds.position();

                    Vector::new(
                        self.cursor_position.x,
                        self.cursor_position.y - text_bounds.height,
                    ) + translation
                }
            };

            Rectangle {
                x: offset.x - self.padding,
                y: offset.y - self.padding,
                width: text_bounds.width + self.padding * 2.0,
                height: text_bounds.height + self.padding * 2.0,
            }
        };

        if self.snap_within_viewport {
            let below = self.position.y + self.content_bounds.height + self.gap;
            if self.positioning == Position::Top && tooltip_bounds.y < viewport.y
                && below + tooltip_bounds.height <= viewport.y + viewport.height
            {
                tooltip_bounds.y = below;
            }
            if tooltip_bounds.x < viewport.x {
                tooltip_bounds.x = viewport.x;
            } else if viewport.x + viewport.width < tooltip_bounds.x + tooltip_bounds.width {
                tooltip_bounds.x = viewport.x + viewport.width - tooltip_bounds.width;
            }

            if tooltip_bounds.y < viewport.y {
                tooltip_bounds.y = viewport.y;
            } else if viewport.y + viewport.height < tooltip_bounds.y + tooltip_bounds.height {
                tooltip_bounds.y = viewport.y + viewport.height - tooltip_bounds.height;
            }
        }

        layout::Node::with_children(
            tooltip_bounds.size(),
            vec![tooltip_layout.translate(Vector::new(self.padding, self.padding))],
        )
        .translate(Vector::new(tooltip_bounds.x, tooltip_bounds.y))
    }

    fn operate(
        &mut self,
        layout: Layout<'_>,
        renderer: &Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        operation.container(None, layout.bounds());
        operation.traverse(&mut |operation| {
            self.tooltip.as_widget_mut().operate(
                self.tree,
                layout.children().next().unwrap(),
                renderer,
                &mut LabelText(operation),
            );
        });
    }

    fn draw(
        &self,
        renderer: &mut Renderer,
        theme: &Theme,
        inherited_style: &renderer::Style,
        layout: Layout<'_>,
        cursor_position: mouse::Cursor,
    ) {
        let style = theme.style(self.class);

        container::draw_background(renderer, &style, layout.bounds());

        let defaults = renderer::Style {
            text_color: style.text_color.unwrap_or(inherited_style.text_color),
        };

        self.tooltip.as_widget().draw(
            self.tree,
            renderer,
            theme,
            &defaults,
            layout.children().next().unwrap(),
            cursor_position,
            &Rectangle::with_size(Size::INFINITE),
        );
    }
}
