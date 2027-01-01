use crate::control_focus::ControlFocus;
use crate::core::border::{self, Border};
use crate::core::keyboard;
use crate::core::keyboard::key::{self, Key};
use crate::core::layout;
use crate::core::mouse;
use crate::core::renderer;
use crate::core::touch;
use crate::core::widget::tree::{self, Tree};
use crate::core::widget::{Activation, Id, Operation, operation::Focusable};
use crate::core::window;
use crate::core::{
    self, Background, Color, Element, Event, Layout, Length, Pixels, Point, Rectangle, Shell, Size,
    Theme, Widget,
};

use std::ops::RangeInclusive;

/// Choose which keyboard events reach the slider.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Keyboard {
    Disabled,
    Hover,
    Focus,
}

pub struct Slider<'a, T, Message, Theme = crate::Theme>
where
    Theme: Catalog,
{
    range: RangeInclusive<T>,
    step: f64,
    shift_step: Option<f64>,
    value: T,
    default: Option<T>,
    on_change: Box<dyn Fn(T) -> Message + 'a>,
    on_release: Option<Message>,
    width: Length,
    height: f32,
    id: Option<Id>,
    keyboard: Keyboard,
    disabled: bool,
    inset: f32,
    snap: bool,
    class: Theme::Class<'a>,
    status: Option<Status>,
}

impl<'a, T, Message, Theme> Slider<'a, T, Message, Theme>
where
    T: Copy + PartialOrd,
    Message: Clone,
    Theme: Catalog,
{
        pub const DEFAULT_HEIGHT: f32 = 16.0;

                                    pub fn new<F>(range: RangeInclusive<T>, value: T, on_change: F) -> Self
    where
        F: 'a + Fn(T) -> Message,
    {
        let value = if value >= *range.start() {
            value
        } else {
            *range.start()
        };

        let value = if value <= *range.end() {
            value
        } else {
            *range.end()
        };

        Slider {
            value,
            default: None,
            range,
            step: 1.0,
            shift_step: None,
            on_change: Box::new(on_change),
            on_release: None,
            width: Length::Fill,
            height: Self::DEFAULT_HEIGHT,
            id: None,
            keyboard: Keyboard::Hover,
            disabled: false,
            inset: 0.0,
            snap: false,
            class: Theme::default(),
            status: None,
        }
    }

    pub fn id(mut self, id: impl Into<Id>) -> Self {
        self.id = Some(id.into());
        self
    }

    pub fn keyboard(mut self, keyboard: Keyboard) -> Self {
        self.keyboard = keyboard;
        self
    }

    pub fn disabled(mut self, disabled: bool) -> Self {
        self.disabled = disabled;
        self
    }

    /// Inset the endpoints of pointer travel to match the center of the handle.
    pub fn track_inset(mut self, inset: impl Into<Pixels>) -> Self {
        self.inset = inset.into().0;
        self
    }

                pub fn default(mut self, default: impl Into<T>) -> Self {
        self.default = Some(default.into());
        self
    }

                            pub fn on_release(mut self, on_release: Message) -> Self {
        self.on_release = Some(on_release);
        self
    }

        pub fn width(mut self, width: impl Into<Length>) -> Self {
        self.width = width.into();
        self
    }

        pub fn height(mut self, height: impl Into<Pixels>) -> Self {
        self.height = height.into().0;
        self
    }

        pub fn step(mut self, step: impl num_traits::AsPrimitive<f64>) -> Self {
        let step = step.as_();
        if step.is_finite() && step > 0.0 {
            self.step = step;
        }
        self
    }

                pub fn shift_step(mut self, shift_step: impl num_traits::AsPrimitive<f64>) -> Self {
        self.shift_step = Some(shift_step.as_());
        self
    }

        #[must_use]
    pub fn style(mut self, style: impl Fn(&Theme, Status) -> Style + 'a) -> Self
    where
        Theme::Class<'a>: From<StyleFn<'a, Theme>>,
    {
        self.class = (Box::new(style) as StyleFn<'a, Theme>).into();
        self
    }

        #[cfg(feature = "advanced")]
    #[must_use]
    pub fn class(mut self, class: impl Into<Theme::Class<'a>>) -> Self {
        self.class = class.into();
        self
    }
}

#[derive(Clone, Copy)]
struct Steps {
    min: f64,
    max: f64,
    step: f64,
    snap: bool,
}

impl Steps {
    fn value<T: num_traits::FromPrimitive + num_traits::AsPrimitive<f64>>(self, raw: f64) -> Option<T> {
        if self.min >= self.max || raw <= self.min {
            return T::from_f64(self.min);
        }
        if !self.snap && raw >= self.max {
            return T::from_f64(self.max);
        }
        let count = ((raw.min(self.max) - self.min) / self.step).round();
        let value = self.min + count * self.step;
        // Convert to the actual scalar first. Rounding a decimal step to f32
        // can put the last exact endpoint just above max in f64.
        let result = T::from_f64(value);
        if self.snap && result.is_none_or(|v| v.as_() > self.max) {
            return T::from_f64((value - self.step).max(self.min));
        }
        T::from_f64(value.min(self.max))
    }

    fn offset<T: num_traits::FromPrimitive + num_traits::AsPrimitive<f64>>(
        self, current: f64, delta: f64,
    ) -> Option<T> {
        if self.snap {
            return self.value(current + delta);
        }
        let stepped = (current / self.step).round() * self.step + delta;
        T::from_f64(stepped.max(self.min).min(self.max))
    }
}

impl<T, Message, Theme> Slider<'_, T, Message, Theme>
where
    T: Copy + num_traits::AsPrimitive<f64> + num_traits::FromPrimitive,
    Theme: Catalog,
{
    fn focusable(&self) -> bool {
        !self.disabled && self.keyboard == Keyboard::Focus
    }

    fn steps(&self, shift: bool) -> Steps {
        Steps {
            min: (*self.range.start()).as_(),
            max: (*self.range.end()).as_(),
            step: if shift { self.shift_step.unwrap_or(self.step) } else { self.step },
            snap: self.snap,
        }
    }

    /// Align the initial value and both endpoints to steps from the minimum.
    /// Call this after setting the step.
    pub fn snap_to_step(mut self) -> Self {
        self.snap = true;
        self.value = self.steps(false).value(self.value.as_()).unwrap_or(*self.range.start());
        self
    }
}

impl<T, Message, Theme, Renderer> Widget<Message, Theme, Renderer> for Slider<'_, T, Message, Theme>
where
    T: Copy + num_traits::AsPrimitive<f64> + num_traits::FromPrimitive,
    Message: Clone,
    Theme: Catalog,
    Renderer: core::Renderer,
{
    fn tag(&self) -> tree::Tag {
        tree::Tag::of::<State>()
    }

    fn state(&self) -> tree::State {
        tree::State::new(State::default())
    }

    fn diff(&mut self, tree: &mut Tree) {
        let state = tree.state.downcast_mut::<State>();
        if state.focus.reconcile(&self.id, self.focusable()) || self.disabled {
            state.is_dragging = false;
        }
    }

    fn operate(&mut self, tree: &mut Tree, layout: Layout<'_>, _: &Renderer, operation: &mut dyn Operation) {
        if self.id.is_some() {
            operation.container(self.id.as_ref(), layout.bounds());
        }
        if self.focusable() {
            let state = tree.state.downcast_mut::<State>();
            operation.focusable(self.id.as_ref(), layout.bounds(), &mut state.focus);
        }
    }

    fn size(&self) -> Size<Length> {
        Size {
            width: self.width,
            height: Length::Shrink,
        }
    }

    fn layout(
        &mut self,
        _tree: &mut Tree,
        _renderer: &Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        layout::atomic(limits, self.width, self.height)
    }

    fn update(
        &mut self,
        tree: &mut Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        _renderer: &Renderer,
        shell: &mut Shell<'_, Message>,
        _viewport: &Rectangle,
    ) {
        let state = tree.state.downcast_mut::<State>();

        if self.disabled {
            return;
        }

        let bounds = layout.bounds();
        let over = cursor.is_over(bounds);
        let focusable = self.focusable();
        let steps = self.steps(state.keyboard_modifiers.shift());
        let current = self.value.as_();
        let inset = self.inset;
        let locate = |position: Point| {
            let travel = bounds.width - inset * 2.0;
            if travel <= 0.0 {
                return steps.min;
            }
            let fraction = f64::from(position.x - bounds.x - inset) / f64::from(travel);
            steps.min + fraction * (steps.max - steps.min)
        };
        let mut change = |next: Option<T>, shell: &mut Shell<'_, Message>| {
            if let Some(value) = next
                && (current - value.as_()).abs() > f64::EPSILON
            {
                shell.publish((self.on_change)(value));
                self.value = value;
                return true;
            }
            false
        };

        match event {
            Event::Activation(Activation::Direct { focus }) if focusable && !shell.is_event_captured() => {
                if *focus {
                    state.focus.pointer(true);
                }
                shell.capture_event();
                shell.request_redraw();
            }
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
            | Event::Touch(touch::Event::FingerPressed { .. }) => {
                if focusable {
                    state.focus.pointer(over);
                }
                if let Some(position) = cursor.position_over(bounds) {
                    if state.keyboard_modifiers.command() {
                        let _ = change(self.default, shell);
                        state.is_dragging = false;
                    } else {
                        let _ = change(steps.value(locate(position)), shell);
                        state.is_dragging = true;
                    }
                    shell.capture_event();
                }
            }
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left))
            | Event::Touch(touch::Event::FingerLifted { .. } | touch::Event::FingerLost { .. })
                if state.is_dragging =>
            {
                if let Some(on_release) = self.on_release.clone() {
                    shell.publish(on_release);
                }
                state.is_dragging = false;
            }
            Event::Mouse(mouse::Event::CursorMoved { .. })
            | Event::Touch(touch::Event::FingerMoved { .. }) if state.is_dragging => {
                if let Some(position) = cursor.land().position() {
                    let _ = change(steps.value(locate(position)), shell);
                }
                shell.capture_event();
            }
            Event::Mouse(mouse::Event::WheelScrolled { delta })
                if state.keyboard_modifiers.control() && over =>
            {
                let (mouse::ScrollDelta::Lines { y, .. } | mouse::ScrollDelta::Pixels { y, .. }) = delta;
                let step = if *y < 0.0 { -steps.step } else { steps.step };
                let _ = change(steps.offset(current, step), shell);
                shell.capture_event();
            }
            Event::Keyboard(keyboard::Event::KeyPressed {
                key: Key::Named(key), modifiers, ..
            }) if !shell.is_event_captured() => {
                let focused = focusable && state.focus.is_focused();
                let hovered = over && self.keyboard == Keyboard::Hover;
                let page = ((steps.max - steps.min) / 10.0).max(steps.step);
                let next = match key {
                    key::Named::ArrowUp if focused || hovered => steps.offset(current, steps.step),
                    key::Named::ArrowDown if focused || hovered => steps.offset(current, -steps.step),
                    key::Named::ArrowRight if focused => steps.offset(current, steps.step),
                    key::Named::ArrowLeft if focused => steps.offset(current, -steps.step),
                    key::Named::PageUp if focused => steps.offset(current, page),
                    key::Named::PageDown if focused => steps.offset(current, -page),
                    key::Named::Home if focused => steps.value(steps.min),
                    key::Named::End if focused => steps.value(steps.max),
                    _ => return,
                };
                if focused {
                    if modifiers.control() || modifiers.alt() || modifiers.logo() {
                        return;
                    }
                    state.focus.focus();
                    shell.request_redraw();
                }
                if change(next, shell) && focused
                    && let Some(message) = self.on_release.clone()
                {
                    shell.publish(message);
                }
                shell.capture_event();
            }
            Event::Keyboard(keyboard::Event::ModifiersChanged(modifiers)) => {
                state.keyboard_modifiers = *modifiers;
            }
            Event::Window(window::Event::Unfocused) => state.focus.unfocus(),
            _ => {}
        }

        let current_status = if state.is_dragging {
            Status::Dragged
        } else if cursor.is_over(layout.bounds()) {
            Status::Hovered
        } else {
            Status::Active
        };

        if let Event::Window(window::Event::RedrawRequested(_now)) = event {
            self.status = Some(current_status);
        } else if self.status.is_some_and(|status| status != current_status) {
            shell.request_redraw();
        }
    }

    fn draw(
        &self,
        tree: &Tree,
        renderer: &mut Renderer,
        theme: &Theme,
        _style: &renderer::Style,
        layout: Layout<'_>,
        _cursor: mouse::Cursor,
        _viewport: &Rectangle,
    ) {
        let bounds = layout.bounds();

        let style = theme.style(&self.class, self.status.unwrap_or(Status::Active));

        let (handle_width, handle_height, handle_border_radius) = match style.handle.shape {
            HandleShape::Circle { radius } => (radius * 2.0, radius * 2.0, radius.into()),
            HandleShape::Rectangle {
                width,
                border_radius,
            } => (f32::from(width), bounds.height, border_radius),
        };

        let value = self.value.as_() as f32;
        let (range_start, range_end) = {
            let (start, end) = self.range.clone().into_inner();

            (start.as_() as f32, end.as_() as f32)
        };

        let offset = if range_start >= range_end {
            0.0
        } else {
            (bounds.width - handle_width) * (value - range_start) / (range_end - range_start)
        };

        let rail_y = bounds.y + bounds.height / 2.0;

        renderer.fill_quad(
            renderer::Quad {
                bounds: Rectangle {
                    x: bounds.x,
                    y: rail_y - style.rail.width / 2.0,
                    width: offset + handle_width / 2.0,
                    height: style.rail.width,
                },
                border: style.rail.borders.0,
                ..renderer::Quad::default()
            },
            style.rail.backgrounds.0,
        );

        renderer.fill_quad(
            renderer::Quad {
                bounds: Rectangle {
                    x: bounds.x + offset + handle_width / 2.0,
                    y: rail_y - style.rail.width / 2.0,
                    width: bounds.width - offset - handle_width / 2.0,
                    height: style.rail.width,
                },
                border: style.rail.borders.1,
                ..renderer::Quad::default()
            },
            style.rail.backgrounds.1,
        );

        renderer.fill_quad(
            renderer::Quad {
                bounds: Rectangle {
                    x: bounds.x + offset,
                    y: rail_y - handle_height / 2.0,
                    width: handle_width,
                    height: handle_height,
                },
                border: Border {
                    radius: handle_border_radius,
                    width: style.handle.border_width,
                    color: style.handle.border_color,
                },
                shadow: style.handle.shadow,
                ..renderer::Quad::default()
            },
            style.handle.background,
        );
        if self.focusable() {
            tree.state.downcast_ref::<State>().focus.draw(
                renderer, bounds, _style.text_color, style.rail.borders.0.radius,
            );
        }
    }

    fn mouse_interaction(
        &self,
        tree: &Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        _viewport: &Rectangle,
        _renderer: &Renderer,
    ) -> mouse::Interaction {
        let state = tree.state.downcast_ref::<State>();

        if self.disabled {
            mouse::Interaction::default()
        } else if state.is_dragging {
            if cfg!(target_os = "windows") {
                mouse::Interaction::Pointer
            } else {
                mouse::Interaction::Grabbing
            }
        } else if cursor.is_over(layout.bounds()) {
            if cfg!(target_os = "windows") {
                mouse::Interaction::Pointer
            } else {
                mouse::Interaction::Grab
            }
        } else {
            mouse::Interaction::default()
        }
    }
}

impl<'a, T, Message, Theme, Renderer> From<Slider<'a, T, Message, Theme>>
    for Element<'a, Message, Theme, Renderer>
where
    T: Copy + num_traits::AsPrimitive<f64> + num_traits::FromPrimitive + 'a,
    Message: Clone + 'a,
    Theme: Catalog + 'a,
    Renderer: core::Renderer + 'a,
{
    fn from(slider: Slider<'a, T, Message, Theme>) -> Element<'a, Message, Theme, Renderer> {
        Element::new(slider)
    }
}

#[derive(Debug, Default)]
struct State {
    focus: ControlFocus,
    is_dragging: bool,
    keyboard_modifiers: keyboard::Modifiers,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Status {
        Active,
        Hovered,
        Dragged,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Style {
        pub rail: Rail,
        pub handle: Handle,
}

impl Style {
            pub fn with_circular_handle(mut self, radius: impl Into<Pixels>) -> Self {
        self.handle.shape = HandleShape::Circle {
            radius: radius.into().0,
        };
        self
    }
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Rail {
        pub backgrounds: (Background, Background),
        pub width: f32,
        pub borders: (Border, Border),
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Handle {
        pub shape: HandleShape,
        pub background: Background,
        pub border_width: f32,
        pub border_color: Color,
        pub shadow: core::Shadow,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum HandleShape {
        Circle {
                radius: f32,
    },
        Rectangle {
                width: u16,
                border_radius: border::Radius,
    },
}

pub trait Catalog: Sized {
        type Class<'a>;

        fn default<'a>() -> Self::Class<'a>;

        fn style(&self, class: &Self::Class<'_>, status: Status) -> Style;
}

pub type StyleFn<'a, Theme> = Box<dyn Fn(&Theme, Status) -> Style + 'a>;

impl Catalog for Theme {
    type Class<'a> = StyleFn<'a, Self>;

    fn default<'a>() -> Self::Class<'a> {
        Box::new(default)
    }

    fn style(&self, class: &Self::Class<'_>, status: Status) -> Style {
        class(self, status)
    }
}

pub fn default(theme: &Theme, status: Status) -> Style {
    let palette = theme.palette();

    let color = match status {
        Status::Active => palette.primary.base.color,
        Status::Hovered => palette.primary.strong.color,
        Status::Dragged => palette.primary.weak.color,
    };

    Style {
        rail: Rail {
            backgrounds: (color.into(), palette.background.strong.color.into()),
            width: 4.0,
            borders: (border::rounded(2.0), border::rounded(2.0)),
        },
        handle: Handle {
            shape: HandleShape::Circle { radius: 7.0 },
            background: color.into(),
            border_color: Color::TRANSPARENT,
            border_width: 0.0,
            shadow: core::Shadow::default(),
        },
    }
}
