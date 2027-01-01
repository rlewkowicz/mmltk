//! Retained, one-line operational copy. Text owns selection and its context menu.
use crate::fluent_theme::{Element, Theme};
use iced::advanced::Renderer as _;
use iced::advanced::text::{Paragraph as _, Renderer as _};
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, text, widget};
use iced::widget::Text;
use iced::{Event, Fill, Font, Length, Pixels, Rectangle, Size, Vector};

/// Create a selectable single-line status message with adaptive sizing.
pub fn status_text<'a>(content: impl text::IntoFragment<'a>) -> StatusText<'a> {
    let content = content.into_fragment();
    StatusText {
        text: Text::new(content.clone()).single_line(),
        content,
        normal: None,
        alignment: text::Alignment::Default,
        compact: false,
    }
}

/// Fits operational text into one line while preserving selection and a context menu.
pub struct StatusText<'a> {
    /// Underlying text widget responsible for selection and interaction.
    text: Text<'a, Theme, iced::Renderer>,
    /// Original text retained for measurement and the unabridged tooltip.
    content: text::Fragment<'a>,
    /// Preferred text size in logical pixels, defaulting to the renderer setting.
    normal: Option<Pixels>,
    /// Horizontal placement of the fitted text within the line.
    alignment: text::Alignment,
    /// Whether to occupy only the measured paragraph width.
    compact: bool,
}

impl<'a> StatusText<'a> {
    /// Set the preferred size before any fitting reduction.
    pub fn size(mut self, size: impl Into<Pixels>) -> Self {
        self.normal = Some(size.into());
        self
    }
    /// Occupy only the fitted paragraph width in a compact control row.
    pub fn compact(mut self) -> Self {
        self.compact = true;
        self
    }
    /// Choose horizontal text alignment inside the status line.
    pub fn align_x(mut self, alignment: impl Into<text::Alignment>) -> Self {
        self.alignment = alignment.into();
        self
    }
    /// Supply a theme-dependent style for the underlying text.
    pub fn style(mut self, style: impl Fn(&Theme) -> widget::text::Style + 'a) -> Self {
        self.text = self.text.style(style);
        self
    }
}

/// Resolve a finite preferred size of at least one logical pixel, using twelve for nonfinite input.
fn normal_size(requested: Option<Pixels>, renderer: &iced::Renderer) -> f32 {
    let requested = requested.unwrap_or_else(|| renderer.default_size()).0;
    if requested.is_finite() {
        requested.max(1.0)
    } else {
        12.0
    }
}

/// Prepare an unbounded single-line measurement without wrapping or ellipsis.
fn measurement(content: &str, size: f32, font: Font, scale: Option<f32>) -> text::Text<&str> {
    text::Text {
        content,
        bounds: Size::INFINITE,
        size: Pixels(size),
        line_height: text::LineHeight::default(),
        font,
        align_x: text::Alignment::Default,
        align_y: iced::alignment::Vertical::Top,
        shaping: text::Shaping::default(),
        wrapping: text::Wrapping::None,
        ellipsis: text::Ellipsis::None,
        hint_factor: scale,
    }
}

/// Reports committed status text geometry to enabled integration observers.
#[derive(Clone, Debug, PartialEq)]
pub(crate) struct Measurement {
    /// Font size in logical pixels used by the rendered paragraph.
    pub size: f32,
    /// Preferred font size in logical pixels before fitting.
    pub normal: f32,
    /// Height reserved for the line in logical pixels.
    pub line: f32,
    /// Minimum measured paragraph height in logical pixels.
    pub paragraph_height: f32,
}

/// Paragraph implementation supplied by the active Iced renderer.
type Paragraph = <iced::Renderer as text::Renderer>::Paragraph;
/// Caches single-line measurements separately from the visible selectable text.
#[derive(Default)]
struct State {
    /// Original content used to invalidate cached measurements.
    content: String,
    /// Text with line breaks flattened for width measurement.
    flat: String,
    /// Last committed width, preferred size, font and scale factor.
    key: Option<(f32, f32, Font, Option<f32>)>,
    /// Separate fitting results for bounded and unbounded width probes.
    layouts: [Option<((f32, f32, Font, Option<f32>), f32)>; 2],
    /// Fitted size in logical pixels chosen for final placement.
    resolved: f32,
    /// Reusable paragraph for probing widths without changing displayed selection.
    measure: text::paragraph::Plain<Paragraph>,
}

/// Binary search half-pixel sizes, shrinking at most two pixels and respecting deliberately small
/// user settings before ellipsis.
fn fit(normal: f32, mut fits: impl FnMut(f32) -> bool) -> f32 {
    // Respect a deliberately small user setting. Larger print may tighten
    // by at most two pixels before ellipsizing, even in a very narrow cell.
    let minimum = (normal - 2.0)
        .max(crate::fluent_theme::SECONDARY_TEXT_SIZE)
        .min(normal);
    if normal == minimum || fits(normal) {
        return normal;
    }
    let mut low = 0_u32;
    let mut high = ((normal - minimum) * 2.0).ceil() as u32;
    while low < high {
        let middle = low + (high - low + 1) / 2;
        let size = (normal - middle as f32 * 0.5).max(minimum);
        if fits(size) {
            high = middle - 1;
        } else {
            low = middle;
        }
    }
    (normal - (low + 1) as f32 * 0.5).max(minimum)
}

impl<Message> Widget<Message, Theme, iced::Renderer> for StatusText<'_> {
    /// Request a single line that fills available width unless compact.
    fn size(&self) -> Size<Length> {
        Size::new(
            if self.compact { Length::Shrink } else { Fill },
            Length::Shrink,
        )
    }
    /// Identify the retained measurement cache in the widget tree.
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<State>()
    }
    /// Allocate an initially empty paragraph measurement cache.
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(State::default())
    }
    /// Reconcile the retained selectable text child.
    fn diff(&mut self, tree: &mut widget::Tree) {
        tree.diff_children(
            &mut [&mut self.text as &mut dyn Widget<Message, Theme, iced::Renderer>],
        );
    }
    /// Fit to width at fixed line height, reserving changes to the visible paragraph for final
    /// placement.
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let normal = normal_size(self.normal, renderer);
        let width = limits.max().width.max(0.0);
        let height = text::LineHeight::default().to_absolute(Pixels(normal));
        let sizing = if width.is_finite() && !self.compact {
            Fill
        } else {
            Length::Shrink
        };
        let probing = crate::studio::intrinsic_measurement();
        // A fixed line height and a definite width need no text shaping.
        if probing && (width == limits.min().width || sizing == Fill && !limits.compression().width)
        {
            return layout::atomic(limits, sizing, height);
        }
        let state = tree.state.downcast_mut::<State>();
        let font = renderer.default_font();
        let scale = renderer.scale_factor();
        let key = (width, normal, font, scale);
        let cache_slot = usize::from(!width.is_finite());
        let changed = state.content != self.content.as_ref();
        if changed {
            self.content.as_ref().clone_into(&mut state.content);
            widget::text::flatten_line_breaks(&self.content, &mut state.flat);
            state.layouts = [None, None];
        }
        let resolved = if let Some((_, resolved)) =
            state.layouts[cache_slot].filter(|(cached, _)| *cached == key)
        {
            resolved
        } else {
            let resolved = fit(normal, |size| {
                state
                    .measure
                    .update(measurement(&state.flat, size, font, scale));
                state.measure.min_width() <= width
            });
            state.layouts[cache_slot] = Some((key, resolved));
            resolved
        };
        let format = widget::text::Format {
            size: Some(Pixels(resolved)),
            align_x: self.alignment,
            width: sizing,
            height: Length::Fixed(height.0),
            line_height: text::LineHeight::Absolute(height),
            wrapping: text::Wrapping::None,
            ellipsis: text::Ellipsis::End,
            ..Default::default()
        };
        if probing {
            // A flex or grid probe can visit multiple widths before placement.
            // Only final placement may resize the selected, visible paragraph.
            return layout::sized(limits, sizing, height, |limits| {
                state.measure.update(text::Text {
                    bounds: limits.max(),
                    line_height: format.line_height,
                    align_x: format.align_x,
                    ellipsis: format.ellipsis,
                    ..measurement(&state.flat, resolved, font, scale)
                });
                state.measure.min_bounds()
            });
        }
        state.key = Some(key);
        state.resolved = resolved;
        self.text.set_format(format);
        <Text<'_, Theme, iced::Renderer> as Widget<Message, Theme, iced::Renderer>>::layout(
            &mut self.text,
            &mut tree.children[0],
            renderer,
            limits,
        )
    }
    /// Forward input to the text child for selection and context actions.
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
        self.text.update(
            &mut tree.children[0],
            event,
            layout,
            cursor,
            renderer,
            shell,
            viewport,
        );
    }
    /// Paint the fitted child using its committed paragraph geometry.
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
        <Text<'_, Theme, iced::Renderer> as Widget<Message, Theme, iced::Renderer>>::draw(
            &self.text,
            &tree.children[0],
            renderer,
            theme,
            style,
            layout,
            cursor,
            viewport,
        );
    }
    /// Report optional integration measurements before forwarding operations to the text.
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &iced::Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        if crate::integration_control::reporting_enabled() {
            let state = tree.state.downcast_ref::<State>();
            let paragraph = tree.children[0]
                .state
                .downcast_ref::<widget::text::State<Paragraph>>()
                .raw();
            let mut measurement = Measurement {
                size: paragraph.size().0,
                normal: state.key.map_or(12.0, |key| key.1),
                line: layout.bounds().height,
                paragraph_height: paragraph.min_height(),
            };
            operation.custom(None, layout.bounds(), &mut measurement);
        }
        <Text<'_, Theme, iced::Renderer> as Widget<Message, Theme, iced::Renderer>>::operate(
            &mut self.text,
            &mut tree.children[0],
            layout,
            renderer,
            operation,
        );
    }
    /// Delegate pointer feedback to the underlying selectable text.
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        <Text<'_, Theme, iced::Renderer> as Widget<Message, Theme, iced::Renderer>>::mouse_interaction(&self.text, &tree.children[0], layout, cursor, viewport, renderer)
    }
    /// Expose the text child's context overlay with the current translation.
    fn overlay<'b>(
        &'b mut self,
        tree: &'b mut widget::Tree,
        layout: Layout<'b>,
        renderer: &iced::Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'b, Message, Theme, iced::Renderer>> {
        self.text.overlay(
            &mut tree.children[0],
            layout,
            renderer,
            viewport,
            translation,
        )
    }
}

impl<'a> StatusText<'a> {
    /// Attach a passive tooltip containing the full original text with wrapping.
    pub(crate) fn with_hint<Message: 'a>(self) -> iced::widget::Tooltip<'a, Message, Theme> {
        let original = Text::new(self.content.clone()).wrapping(text::Wrapping::WordOrGlyph);
        let original = match self.normal {
            Some(size) => original.size(size),
            None => original,
        };
        super::tooltip::passive(Element::new(self), original)
    }
}

impl<'a, Message: 'a> From<StatusText<'a>> for Element<'a, Message> {
    /// Convert a status line into an element with its full-text hint.
    fn from(value: StatusText<'a>) -> Self {
        value.with_hint().into()
    }
}

#[cfg(test)]
mod tests {
    use super::{Element, Event, Layout, Rectangle, Shell, fit, layout, mouse, widget};

    fn hover_after_default_delay(
        element: &mut Element<'_, ()>,
        tree: &mut widget::Tree,
        node: &layout::Node,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, ()>,
        viewport: Rectangle,
        position: iced::Point,
    ) {
        let start = iced::time::Instant::now();
        let delay = crate::generated::default_uitooltipdelayms().unwrap();
        for timestamp in [
            start,
            start + iced::time::Duration::from_millis(delay as u64),
        ] {
            element.as_widget_mut().update(
                tree,
                &Event::Window(iced::window::Event::RedrawRequested(timestamp)),
                Layout::new(node),
                mouse::Cursor::Available(position),
                renderer,
                shell,
                &viewport,
            );
        }
    }

    fn paragraph_text(paragraph: &super::Paragraph) -> String {
        paragraph
            .buffer()
            .lines
            .iter()
            .map(|line| line.text())
            .collect::<Vec<_>>()
            .join("\n")
    }
    #[test]
    fn largest_half_pixel_fit_preserves_normal_and_floor() {
        for (width, expected) in [
            (100.0, 14.0),
            (54.0, 13.5),
            (32.0, 12.0),
            (0.0, 12.0),
            (f32::INFINITY, 14.0),
        ] {
            assert_eq!(fit(14.0, |size| size * 4.0 <= width), expected);
        }
        assert_eq!(fit(20.0, |_| false), 18.0);
        assert_eq!(fit(10.0, |_| false), 10.0);
    }
    #[test]
    fn flattened_unicode_line_breaks_preserve_every_source_byte_boundary() {
        let source = "café\r\n東京\u{0085}one\u{2028}two\u{2029}three";
        let mut display = String::new();
        iced::advanced::widget::text::flatten_line_breaks(source, &mut display);
        assert_eq!(source.len(), display.len());
        assert_eq!(
            source
                .char_indices()
                .map(|(index, _)| index)
                .collect::<Vec<_>>(),
            display
                .char_indices()
                .map(|(index, _)| index)
                .collect::<Vec<_>>()
        );
        assert_eq!(display, "café  東京\u{00a0}one\u{202f}two\u{202f}three");
    }

    #[test]
    fn renderer_layout_and_copy_retain_full_unicode_source_and_normal_height() {
        use super::*;
        let mut renderer = crate::test_support::widgets::renderer();
        let original =
            "Compiling image pixels · café 東京\ncomplete source / very long output filename.png";
        let mut element: Element<'_, ()> = status_text(original).size(12).into();
        let mut tree = widget::Tree::new(&element);
        tree.diff(&mut element);
        for scale in [1.0, 1.5, 2.0] {
            renderer.hint(scale);
            for width in [0.0, 45.0, 150.0, 900.0] {
                let limits = layout::Limits::new(Size::ZERO, Size::new(width, 100.0));
                let node = element
                    .as_widget_mut()
                    .layout(&mut tree, &renderer, &limits);
                assert!((node.size().height - 15.6).abs() < 0.01);
                let state = tree.children[0].state.downcast_ref::<State>();
                assert_eq!(state.key.unwrap().3, Some(scale));
                assert_eq!(state.resolved, 12.0);
                assert_eq!(state.flat, original.replace('\n', " "));
                let paragraph = tree.children[0].children[0]
                    .state
                    .downcast_ref::<widget::text::State<Paragraph>>()
                    .raw();
                assert_eq!(paragraph.wrapping(), text::Wrapping::None);
                assert_eq!(paragraph.ellipsis(), text::Ellipsis::End);
                assert!(paragraph.min_height() <= 15.7);
            }
        }
        let mut node = element.as_widget_mut().layout(
            &mut tree,
            &renderer,
            &layout::Limits::new(Size::ZERO, Size::new(45.0, 100.0)),
        );
        {
            let paragraph = tree.children[0].children[0]
                .state
                .downcast_ref::<widget::text::State<Paragraph>>()
                .raw();
            assert_eq!(paragraph.size(), Pixels(12.0));
            let reference = Paragraph::with_text(text::Text {
                content: "…",
                bounds: Size::INFINITE,
                size: paragraph.size(),
                line_height: paragraph.line_height(),
                font: paragraph.font(),
                align_x: text::Alignment::Default,
                align_y: iced::alignment::Vertical::Top,
                shaping: paragraph.shaping(),
                wrapping: text::Wrapping::None,
                ellipsis: text::Ellipsis::None,
                hint_factor: paragraph.hint_factor(),
            });
            let glyphs: Vec<_> = paragraph
                .buffer()
                .layout_runs()
                .flat_map(|run| run.glyphs.iter())
                .collect();
            let expected = reference.buffer().layout_runs().next().unwrap().glyphs[0].clone();
            let last = glyphs
                .last()
                .expect("narrow status paints an ellipsis glyph");
            assert_eq!(
                (last.font_id, last.glyph_id),
                (expected.font_id, expected.glyph_id)
            );
            assert!(glyphs.len() < original.chars().count());
            assert_eq!(paragraph.buffer().layout_runs().count(), 1);
            assert!(paragraph.min_width() <= 45.1);
        }
        let mut messages = Vec::new();
        let mut shell = crate::test_support::widgets::shell(&mut messages);
        let position = iced::Point::new(2.0, 7.0);
        let viewport = Rectangle::with_size(Size::new(1000.0, 1000.0));
        hover_after_default_delay(
            &mut element,
            &mut tree,
            &node,
            &renderer,
            &mut shell,
            viewport,
            position,
        );
        {
            let mut tooltip = element
                .as_widget_mut()
                .overlay(
                    &mut tree,
                    Layout::new(&node),
                    &renderer,
                    &viewport,
                    Vector::ZERO,
                )
                .expect("hover exposes the original message");
            let hover_layout = tooltip.as_overlay_mut().layout(&renderer, viewport.size());
            assert!(hover_layout.children()[0].size().width > node.size().width);
            assert!(hover_layout.children()[0].bounds().is_within(&viewport));
        }
        let hover = tree.children[1]
            .state
            .downcast_ref::<widget::text::State<Paragraph>>()
            .raw();
        assert_eq!(paragraph_text(hover), original);
        assert!(hover.min_height() > node.size().height);
        element.as_widget_mut().update(
            &mut tree,
            &Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
            Layout::new(&node),
            mouse::Cursor::Available(position),
            &renderer,
            &mut shell,
            &viewport,
        );
        for (character, code) in [
            ("a", iced::keyboard::key::Code::KeyA),
            ("c", iced::keyboard::key::Code::KeyC),
        ] {
            let key = iced::keyboard::Key::Character(character.into());
            let event = Event::Keyboard(iced::keyboard::Event::KeyPressed {
                key: key.clone(),
                modified_key: key,
                physical_key: iced::keyboard::key::Physical::Code(code),
                location: iced::keyboard::Location::Standard,
                modifiers: iced::keyboard::Modifiers::CTRL,
                text: None,
                repeat: false,
            });
            element.as_widget_mut().update(
                &mut tree,
                &event,
                Layout::new(&node),
                mouse::Cursor::Available(position),
                &renderer,
                &mut shell,
                &viewport,
            );
        }
        assert!(
            matches!(shell.clipboard_mut().write.as_ref(), Some(request) if request.content == iced::clipboard::Content::Text(original.into()))
        );
        // Exercise the actual context-menu Select All and Copy actions, not a
        // keyboard substitute or a separate implementation of selection.
        shell.clipboard_mut().write = None;
        element.as_widget_mut().update(
            &mut tree,
            &Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
            Layout::new(&node),
            mouse::Cursor::Available(position),
            &renderer,
            &mut shell,
            &viewport,
        );
        for row in [1.0, 0.0] {
            element.as_widget_mut().update(
                &mut tree,
                &Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Right)),
                Layout::new(&node),
                mouse::Cursor::Available(position),
                &renderer,
                &mut shell,
                &viewport,
            );
            // Reconstruct the view and resize while the actual Text menu is open.
            // Its selection and menu must survive both layout and ordinary diff.
            element = status_text(original).size(12).into();
            tree.diff(&mut element);
            let limits = layout::Limits::new(Size::ZERO, Size::new(30.0 + row * 20.0, 100.0));
            node = element
                .as_widget_mut()
                .layout(&mut tree, &renderer, &limits);
            let retained = tree.children[0].children[0]
                .state
                .downcast_ref::<widget::text::State<Paragraph>>()
                .raw()
                .clone();
            for _ in 0..3 {
                node = element
                    .as_widget_mut()
                    .layout(&mut tree, &renderer, &limits);
                let current = tree.children[0].children[0]
                    .state
                    .downcast_ref::<widget::text::State<Paragraph>>()
                    .raw();
                assert!(std::ptr::eq(retained.buffer(), current.buffer()));
            }
            let mut overlay = element
                .as_widget_mut()
                .overlay(
                    &mut tree,
                    Layout::new(&node),
                    &renderer,
                    &viewport,
                    Vector::ZERO,
                )
                .expect("Text context menu is open");
            let menu_layout = overlay.as_overlay_mut().layout(&renderer, viewport.size());
            let menu = menu_layout.children()[0].bounds();
            assert_eq!(menu.size(), Size::new(124.0, 56.0));
            let target = iced::Point::new(menu.x + 10.0, menu.y + 14.0 + row * 28.0);
            overlay.as_overlay_mut().update(
                &Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
                Layout::new(&menu_layout),
                mouse::Cursor::Available(target),
                &renderer,
                &mut shell,
            );
        }
        assert!(
            matches!(shell.clipboard_mut().write.as_ref(), Some(request) if request.content == iced::clipboard::Content::Text(original.into()))
        );
        let replacement: Element<'_, ()> = status_text("Done").size(12).into();
        element = replacement;
        tree.diff(&mut element);
        let node = element.as_widget_mut().layout(
            &mut tree,
            &renderer,
            &layout::Limits::new(Size::ZERO, Size::new(45.0, 100.0)),
        );
        assert!((node.size().height - 15.6).abs() < 0.01);
        assert_eq!(
            tree.children[0].state.downcast_ref::<State>().resolved,
            12.0
        );
    }

    #[test]
    fn compact_caption_refits_and_retains_its_visible_paragraph_across_rebuilds() {
        use super::*;
        let renderer = |font| {
            crate::test_support::widgets::renderer_with(iced::advanced::renderer::Settings {
                default_font: font,
                ..Default::default()
            })
        };
        let mut normal_renderer = renderer(Font::DEFAULT);
        let mut mono_renderer = renderer(Font::MONOSPACE);
        let original = "café\r\n東京\u{0085}ready\u{2028}done";
        let mut element: Element<'_, ()> = status_text(original).compact().into();
        let mut tree = widget::Tree::new(&element);
        let visible = |tree: &widget::Tree| {
            tree.children[0].children[0]
                .state
                .downcast_ref::<widget::text::State<Paragraph>>()
                .raw()
                .clone()
        };
        for (content, size, width, scale, mono) in [
            (original, 14.0, 400.0, 1.0, false),
            (original, 14.0, 45.0, 1.0, false),
            (original, 16.0, 45.0, 1.0, false),
            (original, 16.0, 45.0, 2.0, false),
            (original, 16.0, 45.0, 2.0, true),
            ("Done", 14.0, 400.0, 2.0, true),
            ("", 12.0, 0.0, 1.0, false),
        ] {
            let renderer = if mono {
                &mut mono_renderer
            } else {
                &mut normal_renderer
            };
            renderer.hint(scale);
            let build = || -> Element<'_, ()> { status_text(content).size(size).compact().into() };
            element = build();
            tree.diff(&mut element);
            let limits = layout::Limits::new(Size::ZERO, Size::new(width, 100.0));
            let node = element.as_widget_mut().layout(&mut tree, renderer, &limits);
            let state = tree.children[0].state.downcast_ref::<State>();
            assert_eq!(
                state.key,
                Some((width, size, renderer.default_font(), Some(scale)))
            );
            assert_eq!(state.content, content);
            let paragraph = visible(&tree);
            assert_eq!(paragraph_text(&paragraph), state.flat);
            assert_eq!(paragraph.font(), renderer.default_font());
            assert_eq!(paragraph.size().0, state.resolved);
            assert!((node.size().height - size * 1.3).abs() < 0.01);
            assert!(node.size().width <= width);
            for rebuild in [false, true] {
                if rebuild {
                    element = build();
                    tree.diff(&mut element);
                }
                let same = element.as_widget_mut().layout(&mut tree, renderer, &limits);
                assert_eq!(same.size(), node.size());
                assert!(std::ptr::eq(paragraph.buffer(), visible(&tree).buffer()));
            }
        }
    }

    #[test]
    fn long_unbroken_multibyte_path_is_fully_laid_out_inside_hover() {
        use super::*;
        let renderer = crate::test_support::widgets::renderer();
        // A valid Linux filename can contain this many UTF-8 bytes while its
        // unbroken label is substantially wider than the modest viewport.
        let original = format!("output/validate/run-0001/samples/{}.png", "éö".repeat(60));
        let mut element: Element<'_, ()> = status_text(original.clone()).size(12).into();
        let mut tree = widget::Tree::new(&element);
        tree.diff(&mut element);
        let viewport = Rectangle::with_size(Size::new(240.0, 180.0));
        let node = element.as_widget_mut().layout(
            &mut tree,
            &renderer,
            &layout::Limits::new(Size::ZERO, Size::new(90.0, viewport.height)),
        );
        let mut messages = Vec::new();
        let mut shell = crate::test_support::widgets::shell(&mut messages);
        let position = iced::Point::new(2.0, 7.0);
        hover_after_default_delay(
            &mut element,
            &mut tree,
            &node,
            &renderer,
            &mut shell,
            viewport,
            position,
        );
        let hover_bounds = {
            let mut tooltip = element
                .as_widget_mut()
                .overlay(
                    &mut tree,
                    Layout::new(&node),
                    &renderer,
                    &viewport,
                    Vector::ZERO,
                )
                .expect("long output path is exposed on hover");
            let layout = tooltip.as_overlay_mut().layout(&renderer, viewport.size());
            let bounds = layout.children()[0].bounds();
            assert!(bounds.is_within(&viewport));
            bounds
        };
        let hover = tree.children[1]
            .state
            .downcast_ref::<widget::text::State<Paragraph>>()
            .raw();
        assert_eq!(hover.wrapping(), text::Wrapping::WordOrGlyph);
        assert_eq!(paragraph_text(hover), original);
        assert!(hover.buffer().layout_runs().count() > 1);
        assert!(hover.min_width() <= hover.bounds().width + 0.1);
        assert!(hover.min_height() <= hover.bounds().height + 0.1);
        assert!(hover.min_width() + 10.0 <= hover_bounds.width + 0.1);
        assert!(hover.min_height() + 10.0 <= hover_bounds.height + 0.1);
        assert!((node.size().height - 15.6).abs() < 0.01);
    }
}
