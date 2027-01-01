use crate::control_focus::ControlFocus;
use crate::core::widget::{Id, Operation, operation::Focusable};
use crate::core::alignment;
use crate::core::keyboard;
use crate::core::layout;
use crate::core::mouse;
use crate::core::overlay;
use crate::core::renderer;
use crate::core::text::paragraph;
use crate::core::text::{self, Text};
use crate::core::time::{Duration, Instant};
use crate::core::touch;
use crate::core::widget::tree::{self, Tree};
use crate::core::window;
use crate::core::{
    Background, Border, Color, Element, Event, Layout, Length, Padding, Pixels, Point, Rectangle,
    Shell, Size, Theme, Vector, Widget,
};
use crate::overlay::menu::{self, Menu};

use std::borrow::Borrow;
use std::f32;

pub struct PickList<'a, T, L, V, Message, Theme = crate::Theme, Renderer = crate::Renderer>
where
    T: PartialEq + Clone,
    L: Borrow<[T]> + 'a,
    V: Borrow<T> + 'a,
    Theme: Catalog,
    Renderer: text::Renderer,
{
    options: L,
    id: Option<Id>,
    wheel_selection: bool,
    keyboard_selection: bool,
    option_id: Option<Box<dyn Fn(&T) -> Id + 'a>>,
    to_string: Box<dyn Fn(&T) -> String + 'a>,
    on_select: Option<Box<dyn Fn(T) -> Message + 'a>>,
    on_open: Option<Message>,
    on_close: Option<Message>,
    placeholder: Option<String>,
    selected: Option<V>,
    width: Length,
    padding: Padding,
    text_size: Option<Pixels>,
    line_height: text::LineHeight,
    shaping: text::Shaping,
    ellipsis: text::Ellipsis,
    font: Option<Renderer::Font>,
    handle: Handle<Renderer::Font>,
    handle_width: f32,
    class: <Theme as Catalog>::Class<'a>,
    menu_class: <Theme as menu::Catalog>::Class<'a>,
    last_status: Option<Status>,
    menu_height: Length,
    menu_width: Option<f32>,
}

impl<'a, T, L, V, Message, Theme, Renderer> PickList<'a, T, L, V, Message, Theme, Renderer>
where
    T: PartialEq + Clone,
    L: Borrow<[T]> + 'a,
    V: Borrow<T> + 'a,
    Message: Clone,
    Theme: Catalog,
    Renderer: text::Renderer,
{
            pub fn new(selected: Option<V>, options: L, to_string: impl Fn(&T) -> String + 'a) -> Self {
        Self {
            id: None,
            wheel_selection: true,
            keyboard_selection: false,
            option_id: None,
            to_string: Box::new(to_string),
            on_select: None,
            on_open: None,
            on_close: None,
            options,
            placeholder: None,
            selected,
            width: Length::Shrink,
            padding: crate::button::DEFAULT_PADDING,
            text_size: None,
            line_height: text::LineHeight::default(),
            shaping: text::Shaping::default(),
            ellipsis: text::Ellipsis::End,
            font: None,
            handle: Handle::default(),
            handle_width: 0.0,
            class: <Theme as Catalog>::default(),
            menu_class: <Theme as Catalog>::default_menu(),
            last_status: None,
            menu_height: Length::Shrink,
            menu_width: None,
        }
    }

    fn measure_menu(&self, state: &mut State<Renderer::Paragraph>, renderer: &Renderer) -> f32 {
        let font = self.font.unwrap_or_else(|| renderer.default_font());
        let text_size = self.text_size.unwrap_or_else(|| renderer.default_size());
        let options = self.options.borrow();

        let option_text = Text {
            content: "",
            bounds: Size::new(
                f32::INFINITY,
                self.line_height.to_absolute(text_size).into(),
            ),
            size: text_size,
            line_height: self.line_height,
            font,
            align_x: text::Alignment::Default,
            align_y: alignment::Vertical::Center,
            shaping: self.shaping,
            wrapping: text::Wrapping::None,
            ellipsis: self.ellipsis,
            hint_factor: renderer.scale_factor(),
        };

        if let Some(placeholder) = &self.placeholder {
            let _ = state.placeholder.update(Text {
                content: placeholder,
                ..option_text
            });
        }

        state.options.resize_with(options.len(), Default::default);
        let mut width = 0.0_f32;
        for (option, paragraph) in options.iter().zip(&mut state.options) {
            let label = (self.to_string)(option);
            let _ = paragraph.update(Text {
                content: &label,
                ..option_text
            });
            width = width.max(paragraph.min_width());
        }
        width
    }

    pub fn id(mut self, id: impl Into<Id>) -> Self {
        self.id = Some(id.into());
        self
    }

    /// Disable cycling for lists containing actions that require an explicit selection.
    pub fn wheel_selection(mut self, enabled: bool) -> Self {
        self.wheel_selection = enabled;
        self
    }

    /// Accept focus and support navigation and prefix search while closed.
    pub fn keyboard_selection(mut self, enabled: bool) -> Self {
        self.keyboard_selection = enabled;
        self
    }

    fn focusable(&self) -> bool {
        self.keyboard_selection || self.id.is_some()
    }

    pub fn option_id(mut self, identify: impl Fn(&T) -> Id + 'a) -> Self {
        self.option_id = Some(Box::new(identify));
        self
    }

    fn selected_index(&self) -> Option<usize> {
        let selected: &T = self.selected.as_ref()?.borrow();
        self.options.borrow().iter().position(|option| option == selected)
    }

    fn option_key(&self, index: Option<usize>) -> Option<Id> {
        let identify = self.option_id.as_ref()?;
        Some(identify(self.options.borrow().get(index?)?))
    }

    fn highlight(&self, state: &mut State<Renderer::Paragraph>, index: Option<usize>) {
        state.hovered_option = index;
        state.menu.highlighted_id = self.option_key(index);
        if self.focusable() {
            state.menu.reveal(index);
        }
    }

    fn navigate(
        &self,
        state: &mut State<Renderer::Paragraph>,
        key: &keyboard::Key,
        shell: &mut Shell<'_, Message>,
    ) -> bool {
        use keyboard::{Key, key::Named};
        let options = self.options.borrow();
        let Some(last) = options.len().checked_sub(1) else { return false };
        let current = if state.is_open {
            state.hovered_option.filter(|&i| i <= last)
        } else {
            self.selected_index()
        };
        let index = match key {
            Key::Named(Named::ArrowRight | Named::ArrowDown) => current.map_or(0, |i| (i + 1).min(last)),
            Key::Named(Named::ArrowLeft | Named::ArrowUp) => current.unwrap_or(0).saturating_sub(1),
            Key::Named(Named::Home) => 0,
            Key::Named(Named::End) => last,
            // Move by one twenty-row menu, retaining one row of context.
            Key::Named(Named::PageDown) => (current.unwrap_or(0) + 19).min(last),
            Key::Named(Named::PageUp) => current.unwrap_or(0).saturating_sub(19),
            Key::Character(_) | Key::Named(Named::Space) => {
                let now = Instant::now();
                let (at, prefix) = state.search.get_or_insert_with(|| (now, String::new()));
                if now.duration_since(*at) > Duration::from_secs(1) {
                    prefix.clear();
                }
                if prefix.is_empty() && matches!(key, Key::Named(Named::Space)) {
                    return false;
                }
                *at = now;
                let typed = match key {
                    Key::Character(value) => value.as_str(),
                    _ => " ",
                };
                prefix.extend(typed.chars().flat_map(char::to_lowercase));
                let Some(first) = prefix.chars().next() else { return false };
                let cycle = prefix.chars().all(|ch| first == ch);
                let len = if cycle { first.len_utf8() } else { prefix.len() };
                let start = current.map_or(0, |i| i + usize::from(cycle));
                let found = (start..options.len()).chain(0..start).find(|&i| {
                    let label = (self.to_string)(&options[i]);
                    let mut chars = label.trim_start().chars().flat_map(char::to_lowercase);
                    prefix[..len].chars().all(|c| chars.next() == Some(c))
                });
                let Some(index) = found else {
                    // Keep only prefixes which can actually select an option.
                    prefix.clear();
                    return true;
                };
                index
            }
            _ => return false,
        };
        if !matches!(key, Key::Character(_) | Key::Named(Named::Space)) {
            state.search = None;
        }
        if state.is_open {
            self.highlight(state, Some(index));
        } else if current != Some(index) && let Some(action) = &self.on_select {
            shell.publish(action(options[index].clone()));
        }
        true
    }

        pub fn placeholder(mut self, placeholder: impl Into<String>) -> Self {
        self.placeholder = Some(placeholder.into());
        self
    }

        pub fn width(mut self, width: impl Into<Length>) -> Self {
        self.width = width.into();
        self
    }

        pub fn menu_height(mut self, menu_height: impl Into<Length>) -> Self {
        self.menu_height = menu_height.into();
        self
    }

        pub fn padding<P: Into<Padding>>(mut self, padding: P) -> Self {
        self.padding = padding.into();
        self
    }

        pub fn text_size(mut self, size: impl Into<Pixels>) -> Self {
        self.text_size = Some(size.into());
        self
    }

        pub fn line_height(mut self, line_height: impl Into<text::LineHeight>) -> Self {
        self.line_height = line_height.into();
        self
    }

        pub fn shaping(mut self, shaping: text::Shaping) -> Self {
        self.shaping = shaping;
        self
    }

        pub fn ellipsis(mut self, ellipsis: text::Ellipsis) -> Self {
        self.ellipsis = ellipsis;
        self
    }

        pub fn font(mut self, font: impl Into<Renderer::Font>) -> Self {
        self.font = Some(font.into());
        self
    }

        pub fn handle(mut self, handle: Handle<Renderer::Font>) -> Self {
        self.handle = handle;
        self
    }

    /// Reserve a fixed slot for the handle when drawing the closed picker.
    pub fn handle_width(mut self, width: impl Into<Pixels>) -> Self {
        self.handle_width = width.into().0.max(0.0);
        self
    }

    /// Measure the same option labels and placeholder that this picker displays.
    pub fn max_label_width(&self, measure: impl Fn(&str) -> f32) -> f32 {
        let placeholder = self.placeholder.as_deref().map_or(0.0, &measure);
        self.options.borrow().iter().fold(placeholder, |width, option| {
            width.max(measure(&(self.to_string)(option)))
        })
    }

        pub fn on_select(mut self, on_select: impl Fn(T) -> Message + 'a) -> Self {
        self.on_select = Some(Box::new(on_select));
        self
    }

        pub fn on_open(mut self, on_open: Message) -> Self {
        self.on_open = Some(on_open);
        self
    }

        pub fn on_close(mut self, on_close: Message) -> Self {
        self.on_close = Some(on_close);
        self
    }

        #[must_use]
    pub fn style(mut self, style: impl Fn(&Theme, Status) -> Style + 'a) -> Self
    where
        <Theme as Catalog>::Class<'a>: From<StyleFn<'a, Theme>>,
    {
        self.class = (Box::new(style) as StyleFn<'a, Theme>).into();
        self
    }

        #[must_use]
    pub fn menu_style(mut self, style: impl Fn(&Theme) -> menu::Style + 'a) -> Self
    where
        <Theme as menu::Catalog>::Class<'a>: From<menu::StyleFn<'a, Theme>>,
    {
        self.menu_class = (Box::new(style) as menu::StyleFn<'a, Theme>).into();
        self
    }

        #[cfg(feature = "advanced")]
    #[must_use]
    pub fn class(mut self, class: impl Into<<Theme as Catalog>::Class<'a>>) -> Self {
        self.class = class.into();
        self
    }

        #[cfg(feature = "advanced")]
    #[must_use]
    pub fn menu_class(mut self, class: impl Into<<Theme as menu::Catalog>::Class<'a>>) -> Self {
        self.menu_class = class.into();
        self
    }
}

impl<'a, T, L, V, Message, Theme, Renderer> Widget<Message, Theme, Renderer>
    for PickList<'a, T, L, V, Message, Theme, Renderer>
where
    T: Clone + PartialEq + 'a,
    L: Borrow<[T]>,
    V: Borrow<T>,
    Message: Clone + 'a,
    Theme: Catalog + 'a,
    Renderer: text::Renderer + 'a,
{
    fn tag(&self) -> tree::Tag {
        tree::Tag::of::<State<Renderer::Paragraph>>()
    }

    fn state(&self) -> tree::State {
        tree::State::new(State::<Renderer::Paragraph>::new())
    }

    fn diff(&mut self, tree: &mut Tree) {
        let state = tree.state.downcast_mut::<State<Renderer::Paragraph>>();
        if state.focus.reconcile(&self.id, self.focusable() && self.on_select.is_some())
            || self.on_select.is_none()
            || (state.is_open && state.menu.highlighted_id != self.option_key(state.hovered_option))
        {
            state.is_open = false;
            state.search = None;
            self.highlight(state, None);
        }
    }

    fn operate(&mut self, tree: &mut Tree, layout: Layout<'_>, _: &Renderer, operation: &mut dyn Operation) {
        operation.container(self.id.as_ref(), layout.bounds());
        if self.focusable() && self.on_select.is_some() {
            let state = tree.state.downcast_mut::<State<Renderer::Paragraph>>();
            operation.focusable(self.id.as_ref(), layout.bounds(), &mut state.focus);
            if !state.focus.is_focused() {
                state.is_open = false;
                state.search = None;
            }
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
        tree: &mut Tree,
        renderer: &Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let state = tree.state.downcast_mut::<State<Renderer::Paragraph>>();
        let text_size = self.text_size.unwrap_or_else(|| renderer.default_size());
        self.menu_width = None;
        let max_width = if self.width == Length::Shrink {
            let width = self.measure_menu(state, renderer);
            self.menu_width = Some(width);
            width.max(self.placeholder.as_ref().map_or(0.0, |_| state.placeholder.min_width()))
        } else {
            0.0
        };

        let size = {
            let intrinsic = Size::new(
                max_width + if self.handle_width > 0.0 { self.handle_width } else { text_size.0 + self.padding.left },
                f32::from(self.line_height.to_absolute(text_size)),
            );

            limits
                .width(self.width)
                .shrink(self.padding)
                .resolve(self.width, Length::Shrink, intrinsic)
                .expand(self.padding)
        };

        layout::Node::new(size)
    }

    fn update(
        &mut self,
        tree: &mut Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        _renderer: &Renderer,
        shell: &mut Shell<'_, Message>,
        viewport: &Rectangle,
    ) {
        let state = tree.state.downcast_mut::<State<Renderer::Paragraph>>();

        if self.focusable() {
            let enabled = self.on_select.is_some();
            match event {
                Event::Activation(crate::core::widget::Activation::Direct { focus: true })
                    if enabled && !shell.is_event_captured() =>
                {
                    state.focus.pointer(true);
                    shell.request_redraw();
                    shell.capture_event();
                    return;
                }
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
                | Event::Touch(touch::Event::FingerPressed { .. }) => {
                    state.search = None;
                    state.focus.pointer(enabled && cursor.is_over(layout.bounds()) && cursor.is_over(*viewport));
                }
                Event::Window(window::Event::Unfocused) => {
                    state.focus.unfocus();
                    state.search = None;
                    state.is_open = false;
                }
                Event::Keyboard(keyboard::Event::KeyPressed { key, modifiers, .. })
                    if self.keyboard_selection && enabled && state.focus.is_focused()
                        && !shell.is_event_captured() && !modifiers.control()
                        && !modifiers.alt() && !modifiers.logo()
                        && self.navigate(state, key, shell) => {
                    state.focus.focus();
                    if state.is_open {
                        shell.invalidate_layout_with(crate::core::shell::Diff::Overlay);
                    }
                    shell.request_redraw();
                    shell.capture_event();
                    return;
                }
                Event::Keyboard(keyboard::Event::KeyPressed { key: keyboard::Key::Named(key), modifiers, repeat, .. })
                    if enabled && state.focus.is_focused() && modifiers.is_empty() && !shell.is_event_captured() => {
                    use keyboard::key::Named;
                    state.search = None;
                    let options = self.options.borrow();
                    match key {
                        Named::Enter | Named::Space if !repeat => {
                            if state.is_open {
                                if let Some(option) = state.hovered_option.and_then(|index| options.get(index)) {
                                    shell.publish(self.on_select.as_ref().unwrap()(option.clone()));
                                }
                                state.is_open = false;
                            } else {
                                state.is_open = true;
                                let initial = self.selected_index().or_else(|| (!options.is_empty()).then_some(0));
                                self.highlight(state, initial);
                                if let Some(message) = &self.on_open { shell.publish(message.clone()); }
                            }
                        }
                        Named::ArrowDown | Named::ArrowUp if state.is_open && !options.is_empty() => {
                            let last = options.len() - 1;
                            let current = state.hovered_option.unwrap_or(0).min(last);
                            let next = if *key == Named::ArrowDown {
                                (current + 1).min(last)
                            } else {
                                current.saturating_sub(1)
                            };
                            self.highlight(state, Some(next));
                        }
                        Named::Escape if state.is_open => {
                            state.is_open = false;
                            if let Some(message) = &self.on_close { shell.publish(message.clone()); }
                        }
                        Named::Tab => { state.is_open = false; return; }
                        _ => return,
                    }
                    shell.invalidate_layout_with(crate::core::shell::Diff::Overlay);
                    shell.request_redraw();
                    shell.capture_event();
                    return;
                }
                _ => {}
            }
        }

        match event {
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
            | Event::Touch(touch::Event::FingerPressed { .. }) => {
                if state.is_open {
                    state.is_open = false;

                    if let Some(on_close) = &self.on_close {
                        shell.publish(on_close.clone());
                    }

                    shell.capture_event();
                } else if self.on_select.is_some() && cursor.is_over(layout.bounds()) && cursor.is_over(*viewport) {
                    state.is_open = true;
                    self.highlight(state, self.selected_index());
                    if let Some(on_open) = &self.on_open {
                        shell.publish(on_open.clone());
                    }

                    shell.capture_event();
                }
            }
            Event::Mouse(mouse::Event::WheelScrolled {
                delta: mouse::ScrollDelta::Lines { y, .. },
            }) => {
                let Some(on_select) = &self.on_select else {
                    return;
                };

                if self.wheel_selection && state.keyboard_modifiers.command()
                    && cursor.is_over(layout.bounds())
                    && !state.is_open
                {
                    fn find_next<'a, T: PartialEq>(
                        selected: &'a T,
                        mut options: impl Iterator<Item = &'a T>,
                    ) -> Option<&'a T> {
                        let _ = options.find(|&option| option == selected);

                        options.next()
                    }

                    let options = self.options.borrow();
                    let selected = self.selected.as_ref().map(Borrow::borrow);

                    let next_option = if *y < 0.0 {
                        if let Some(selected) = selected {
                            find_next(selected, options.iter())
                        } else {
                            options.first()
                        }
                    } else if *y > 0.0 {
                        if let Some(selected) = selected {
                            find_next(selected, options.iter().rev())
                        } else {
                            options.last()
                        }
                    } else {
                        None
                    };

                    if let Some(next_option) = next_option {
                        shell.publish(on_select(next_option.clone()));
                    }

                    shell.capture_event();
                }
            }
            Event::Keyboard(keyboard::Event::ModifiersChanged(modifiers)) => {
                state.keyboard_modifiers = *modifiers;
            }
            _ => {}
        };

        let status = {
            let is_hovered = cursor.is_over(layout.bounds());

            if self.on_select.is_none() {
                Status::Disabled
            } else if state.is_open {
                Status::Opened { is_hovered }
            } else if is_hovered {
                Status::Hovered
            } else {
                Status::Active
            }
        };

        if let Event::Window(window::Event::RedrawRequested(_now)) = event {
            self.last_status = Some(status);
        } else if self
            .last_status
            .is_some_and(|last_status| last_status != status)
        {
            shell.request_redraw();
        }
    }

    fn mouse_interaction(
        &self,
        _tree: &Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        _viewport: &Rectangle,
        _renderer: &Renderer,
    ) -> mouse::Interaction {
        let bounds = layout.bounds();
        let is_mouse_over = cursor.is_over(bounds);

        if is_mouse_over {
            if self.on_select.is_some() {
                mouse::Interaction::Pointer
            } else {
                mouse::Interaction::Idle
            }
        } else {
            mouse::Interaction::default()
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
        viewport: &Rectangle,
    ) {
        let font = self.font.unwrap_or_else(|| renderer.default_font());
        let selected = self.selected.as_ref().map(Borrow::borrow);
        let state = tree.state.downcast_ref::<State<Renderer::Paragraph>>();

        let bounds = layout.bounds();

        let style = Catalog::style(
            theme,
            &self.class,
            self.last_status.unwrap_or(Status::Active),
        );

        renderer.fill_quad(
            renderer::Quad {
                bounds,
                border: style.border,
                ..renderer::Quad::default()
            },
            style.background,
        );

        state.focus.draw(renderer, bounds, style.text_color, style.border.radius);

        let handle = match &self.handle {
            Handle::Arrow { size } => Some((
                Renderer::ICON_FONT,
                Renderer::ARROW_DOWN_ICON,
                *size,
                text::LineHeight::default(),
                text::Shaping::Basic,
            )),
            Handle::Static(Icon {
                font,
                code_point,
                size,
                line_height,
                shaping,
            }) => Some((*font, *code_point, *size, *line_height, *shaping)),
            Handle::Dynamic { open, closed } => {
                if state.is_open {
                    Some((
                        open.font,
                        open.code_point,
                        open.size,
                        open.line_height,
                        open.shaping,
                    ))
                } else {
                    Some((
                        closed.font,
                        closed.code_point,
                        closed.size,
                        closed.line_height,
                        closed.shaping,
                    ))
                }
            }
            Handle::None => None,
        };

        let content = bounds.shrink(self.padding);
        let handle_width = self.handle_width.min(content.width);
        let center = if self.handle_width > 0.0 { content.center_y() } else { bounds.center_y() };
        if let Some((font, code_point, size, line_height, shaping)) = handle {
            let size = size.unwrap_or_else(|| renderer.default_size());

            renderer.fill_text(
                Text {
                    content: code_point.to_string(),
                    size,
                    line_height,
                    font,
                    bounds: Size::new(bounds.width, f32::from(line_height.to_absolute(size))),
                    align_x: if self.handle_width > 0.0 { text::Alignment::Center } else { text::Alignment::Right },
                    align_y: alignment::Vertical::Center,
                    shaping,
                    wrapping: text::Wrapping::None,
                    ellipsis: text::Ellipsis::None,
                    hint_factor: None,
                },
                Point::new(
                    content.x + content.width - handle_width * 0.5,
                    center,
                ),
                style.handle_color,
                *viewport,
            );
        }

        let label = selected.map(&self.to_string);

        if let Some(label) = label.or_else(|| self.placeholder.clone()) {
            let text_size = self.text_size.unwrap_or_else(|| renderer.default_size());
            let label_bounds = Rectangle { width: (content.width - handle_width).max(0.0), ..content };
            let clip = if self.handle_width > 0.0 {
                let Some(clip) = viewport.intersection(&label_bounds) else { return };
                clip
            } else {
                *viewport
            };

            renderer.fill_text(
                Text {
                    content: label,
                    size: text_size,
                    line_height: self.line_height,
                    font,
                    bounds: Size::new(
                        label_bounds.width,
                        f32::from(self.line_height.to_absolute(text_size)),
                    ),
                    align_x: text::Alignment::Default,
                    align_y: alignment::Vertical::Center,
                    shaping: self.shaping,
                    wrapping: text::Wrapping::None,
                    ellipsis: self.ellipsis,
                    hint_factor: renderer.scale_factor(),
                },
                Point::new(content.x, center),
                if selected.is_some() {
                    style.text_color
                } else {
                    style.placeholder_color
                },
                clip,
            );
        }
    }

    fn overlay<'b>(
        &'b mut self,
        tree: &'b mut Tree,
        layout: Layout<'_>,
        renderer: &Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'b, Message, Theme, Renderer>> {
        let Some(on_select) = &self.on_select else {
            return None;
        };

        let state = tree.state.downcast_mut::<State<Renderer::Paragraph>>();
        let font = self.font.unwrap_or_else(|| renderer.default_font());

        if state.is_open {
            let bounds = layout.bounds();

            let width = self.menu_width.unwrap_or_else(|| self.measure_menu(state, renderer));
            self.menu_width = Some(width);
            let mut menu = Menu::new(
                &mut state.menu,
                self.options.borrow(),
                &mut state.hovered_option,
                &self.to_string,
                |option| {
                    state.is_open = false;

                    (on_select)(option)
                },
                None,
                &self.menu_class,
            )
            .width(bounds.width.max(width + self.padding.x()))
            .line_height(self.line_height)
            .option_id(self.option_id.as_deref())
            .padding(self.padding)
            .font(font)
            .ellipsis(self.ellipsis)
            .shaping(self.shaping);

            if let Some(text_size) = self.text_size {
                menu = menu.text_size(text_size);
            }

            Some(menu.overlay(
                layout.position() + translation,
                *viewport,
                bounds.height,
                self.menu_height,
            ))
        } else {
            None
        }
    }
}

impl<'a, T, L, V, Message, Theme, Renderer> From<PickList<'a, T, L, V, Message, Theme, Renderer>>
    for Element<'a, Message, Theme, Renderer>
where
    T: Clone + PartialEq + 'a,
    L: Borrow<[T]> + 'a,
    V: Borrow<T> + 'a,
    Message: Clone + 'a,
    Theme: Catalog + 'a,
    Renderer: text::Renderer + 'a,
{
    fn from(pick_list: PickList<'a, T, L, V, Message, Theme, Renderer>) -> Self {
        Self::new(pick_list)
    }
}

#[derive(Debug)]
struct State<P: text::Paragraph> {
    menu: menu::State,
    search: Option<(Instant, String)>,
    focus: ControlFocus,
    keyboard_modifiers: keyboard::Modifiers,
    is_open: bool,
    hovered_option: Option<usize>,
    options: Vec<paragraph::Plain<P>>,
    placeholder: paragraph::Plain<P>,
}

impl<P: text::Paragraph> State<P> {
        fn new() -> Self {
        Self {
            menu: menu::State::default(),
            search: None,
            focus: ControlFocus::default(),
            keyboard_modifiers: keyboard::Modifiers::default(),
            is_open: bool::default(),
            hovered_option: Option::default(),
            options: Vec::new(),
            placeholder: paragraph::Plain::default(),
        }
    }
}

impl<P: text::Paragraph> Default for State<P> {
    fn default() -> Self {
        Self::new()
    }
}

#[derive(Debug, Clone, PartialEq)]
pub enum Handle<Font> {
                Arrow {
                size: Option<Pixels>,
    },
        Static(Icon<Font>),
        Dynamic {
                closed: Icon<Font>,
                open: Icon<Font>,
    },
        None,
}

impl<Font> Default for Handle<Font> {
    fn default() -> Self {
        Self::Arrow { size: None }
    }
}

#[derive(Debug, Clone, PartialEq)]
pub struct Icon<Font> {
        pub font: Font,
        pub code_point: char,
        pub size: Option<Pixels>,
        pub line_height: text::LineHeight,
        pub shaping: text::Shaping,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Status {
        Active,
        Hovered,
        Opened {
                is_hovered: bool,
    },
        Disabled,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Style {
        pub text_color: Color,
        pub placeholder_color: Color,
        pub handle_color: Color,
        pub background: Background,
        pub border: Border,
}

pub trait Catalog: menu::Catalog {
        type Class<'a>;

        fn default<'a>() -> <Self as Catalog>::Class<'a>;

        fn default_menu<'a>() -> <Self as menu::Catalog>::Class<'a> {
        <Self as menu::Catalog>::default()
    }

        fn style(&self, class: &<Self as Catalog>::Class<'_>, status: Status) -> Style;
}

pub type StyleFn<'a, Theme> = Box<dyn Fn(&Theme, Status) -> Style + 'a>;

impl Catalog for Theme {
    type Class<'a> = StyleFn<'a, Self>;

    fn default<'a>() -> StyleFn<'a, Self> {
        Box::new(default)
    }

    fn style(&self, class: &StyleFn<'_, Self>, status: Status) -> Style {
        class(self, status)
    }
}

pub fn default(theme: &Theme, status: Status) -> Style {
    let palette = theme.palette();

    let active = Style {
        text_color: palette.background.weak.text,
        background: palette.background.weak.color.into(),
        placeholder_color: palette.secondary.base.color,
        handle_color: palette.background.weak.text,
        border: Border {
            radius: 2.0.into(),
            width: 1.0,
            color: palette.background.strong.color,
        },
    };

    match status {
        Status::Active => active,
        Status::Hovered | Status::Opened { .. } => Style {
            border: Border {
                color: palette.primary.strong.color,
                ..active.border
            },
            ..active
        },
        Status::Disabled => Style {
            text_color: palette.background.strongest.color,
            background: palette.background.weaker.color.into(),
            placeholder_color: palette.background.strongest.color,
            handle_color: palette.background.strongest.color,
            border: Border {
                color: palette.background.weak.color,
                ..active.border
            },
        },
    }
}
