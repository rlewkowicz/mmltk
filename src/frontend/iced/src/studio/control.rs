//! Ordinary form controls. Native paint and CSS border geometry are distinct:
//! a two-pixel inset reserves space for a one-pixel platform outline.
use super::inline;
use super::style::{Decoration, Paint, Palette, Style, Tag};
use super::typography::{self, Metrics};
use crate::fluent_theme::{Element, Theme};
use iced::advanced::widget::{self, Tree, tree};
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, text};
use iced::widget::{checkbox, container, pick_list, radio, slider, text_input};
use iced::{
    Border, Color, Event, Font, Length, Padding, Pixels, Point, Rectangle, Renderer, Size, Vector,
};

/// Default accent for active native-style control indicators.
const ACCENT: Color = Color::from_rgb8(53, 132, 228);
/// Light neutral fill used by resting and disabled buttons.
const GREY_10: Color = Color::from_rgb8(233, 233, 237);
/// Neutral tone for light button hover and dark pressed outlines.
const GREY_20: Color = Color::from_rgb8(208, 208, 215);
/// Base stroke tone for ordinary control outlines.
const GREY_40: Color = Color::from_rgb8(143, 143, 157);
/// Darker outline used on hovered light controls.
const GREY_50: Color = Color::from_rgb8(103, 103, 116);
/// Strong outline used when pressing a light control.
const GREY_60: Color = Color::from_rgb8(72, 72, 81);
/// Resting dark fill for buttons and active input fields.
const BUTTON_DARK: Color = Color::from_rgb8(43, 42, 51);
/// Dark surface fill for controls that cannot accept input.
const DISABLED_DARK: Color = Color::from_rgb8(34, 33, 40);
/// Default logical pixel size of a checkbox or radio marker.
pub(super) const INDICATOR: f32 = 14.0;
/// Logical width reserved for the selection arrow.
pub(super) const ARROW: f32 = 18.0;
/// Default logical pixel size of the slider thumb.
pub(super) const THUMB: f32 = 20.0;

/// Match packaged Firefox foreground colors to the current theme and enabled state.
pub(super) fn ink(theme: &Theme, disabled: bool) -> Color {
    match (theme.is_dark(), disabled) {
        (false, false) => Color::BLACK,
        (false, true) => Color::from_rgb8(109, 109, 109),
        (true, false) => Color::from_rgb8(251, 251, 254),
        (true, true) => Color::from_rgb8(117, 116, 122),
    }
}

/// Resolve a one-pixel outline from theme, interaction state and corner radius.
fn outline(dark: bool, disabled: bool, hovered: bool, pressed: bool, radius: f32) -> Border {
    let color = match (dark, disabled, hovered, pressed) {
        (false, true, _, _) => GREY_40.scale_alpha(127.0 / 255.0),
        (false, false, _, true) => GREY_60,
        (false, false, true, _) => GREY_50,
        (true, false, _, true) => GREY_20,
        (true, false, true, _) => Color::from_rgb8(177, 177, 177),
        _ => GREY_40,
    };
    Border {
        color,
        width: 1.0,
        radius: radius.into(),
    }
}

/// Return the native-style button background and outline including pressed and hover feedback.
pub(super) fn button(
    theme: &Theme,
    disabled: bool,
    hovered: bool,
    pressed: bool,
) -> (Color, Border) {
    let dark = theme.is_dark();
    let background = match (dark, disabled, hovered, pressed) {
        (false, true, _, _) => GREY_10.scale_alpha(0.5),
        (true, true, _, _) => DISABLED_DARK,
        (false, _, _, true) => Color::from_rgb8(177, 177, 185),
        (true, _, _, true) => Color::from_rgb8(91, 91, 102),
        (false, _, true, _) => GREY_20,
        (true, _, true, _) => Color::from_rgb8(82, 82, 94),
        (false, _, _, _) => GREY_10,
        (true, _, _, _) => BUTTON_DARK,
    };
    (background, outline(dark, disabled, hovered, pressed, 4.0))
}

/// Compute input fill and outline for the current theme, availability and hover state.
fn field(theme: &Theme, disabled: bool, hovered: bool) -> (Color, Border) {
    let background = match (theme.is_dark(), disabled) {
        (false, false) => Color::WHITE,
        (false, true) => Color::from_rgba8(255, 255, 255, 0.5),
        (true, false) => BUTTON_DARK,
        (true, true) => DISABLED_DARK,
    };
    (
        background,
        outline(theme.is_dark(), disabled, hovered, false, 2.0),
    )
}

/// Preserve native outline spacing when an inherited border uses the standard two-pixel inset.
pub(super) fn decoration(style: Style, paint: Palette) -> Decoration {
    let mut decoration = style.decoration;
    if !style.studio_control
        && paint.border_color == Paint::Inherit
        && decoration.border_width == 2.0
    {
        decoration.border_width = -1.0;
    }
    decoration
}

/// Combine control defaults with authored styling and Studio appearance tokens.
fn appearance(
    style: Style,
    theme: &Theme,
    disabled: bool,
    hovered: bool,
    (background, border): (Color, Border),
) -> container::Style {
    if style.studio_control {
        let tokens = theme.tokens();
        return container::Style {
            background: Some(
                if disabled {
                    tokens.neutral_background_disabled
                } else {
                    tokens.neutral_background3
                }
                .into(),
            ),
            text_color: Some(if disabled {
                tokens.neutral_foreground_disabled
            } else {
                tokens.neutral_foreground1
            }),
            border: Border {
                width: 1.0,
                color: if disabled {
                    tokens.neutral_stroke_disabled
                } else if hovered {
                    tokens.neutral_stroke1_hover
                } else {
                    tokens.neutral_stroke_accessible
                },
                radius: crate::fluent_theme::control_radius().into(),
            },
            ..Default::default()
        };
    }
    let paint = style.paint.at_frame(style.animation.is_some());
    let mut panel = container::Style {
        background: Some(paint.background.color(theme).unwrap_or(background).into()),
        text_color: Some(ink(theme, disabled)),
        border,
        ..Default::default()
    };
    decoration(style, paint).apply(paint, theme, &mut panel);
    panel
}

/// Resolve text input styling for the supplied theme and editing state.
pub(super) fn text_style(
    style: Style,
    disabled: bool,
) -> impl Fn(&Theme, text_input::Status) -> text_input::Style {
    move |theme, status| {
        let hovered = status == text_input::Status::Hovered;
        let mut panel = appearance(
            style,
            theme,
            disabled,
            hovered,
            field(theme, disabled, hovered),
        );
        if matches!(status, text_input::Status::Focused { .. }) && !disabled {
            panel.border.color = if style.studio_control {
                theme.tokens().brand_stroke1
            } else {
                ACCENT
            };
            panel.border.width = 2.0;
        }
        let value = panel.text_color.unwrap();
        text_input::Style {
            background: panel.background.unwrap(),
            border: panel.border,
            value,
            placeholder: Color {
                a: value.a * 0.54,
                ..value
            },
            icon: value,
            selection: Color { a: 0.30, ..ACCENT },
        }
    }
}

/// Style a selection field using its resolved control and interaction colors.
pub(super) fn select_style(
    style: Style,
    disabled: bool,
) -> impl Fn(&Theme, pick_list::Status) -> pick_list::Style {
    move |theme, status| {
        let hovered = matches!(
            status,
            pick_list::Status::Hovered | pick_list::Status::Opened { is_hovered: true }
        );
        let panel = appearance(
            style,
            theme,
            disabled,
            hovered,
            button(theme, disabled, hovered, false),
        );
        let text_color = panel.text_color.unwrap();
        pick_list::Style {
            background: panel.background.unwrap(),
            border: panel.border,
            text_color,
            // The closed picker shows the label of the empty option.
            placeholder_color: text_color,
            handle_color: text_color,
        }
    }
}

/// Resolve the numeric stepper's container appearance.
pub(super) fn spin_style(
    disabled: bool,
) -> impl Fn(&Theme, iced_aw::style::Status) -> iced_aw::style::number_input::Style {
    use iced_aw::style::Status;
    move |theme, status| {
        let disabled = disabled || status == Status::Disabled;
        let (background, _) = button(
            theme,
            disabled,
            status == Status::Hovered,
            status == Status::Pressed,
        );
        iced_aw::style::number_input::Style {
            button_background: Some(background.into()),
            icon_color: ink(theme, disabled),
        }
    }
}

// ThemeColors uses a common luminance ratio for buttons and range progress.
/// Darken the active accent for interaction feedback.
fn darker_accent(luminance_scale: f32) -> Color {
    let luminance = ACCENT.relative_luminance();
    let factor = (luminance * (luminance_scale / 13.693) + 0.05) / (luminance + 0.05);
    let [r, g, b, _] = ACCENT
        .into_linear()
        .map(|c| ((c + 0.05) * factor - 0.05).max(0.0));
    Color::from_linear_rgba(r, g, b, 1.0)
}

/// Resolve track and thumb styling for a range control.
pub(super) fn range_style(
    disabled: bool,
    opacity: f32,
) -> impl Fn(&Theme, slider::Status) -> slider::Style {
    move |_, status| {
        let hovered = status != slider::Status::Active;
        let mut track = outline(false, disabled, hovered, false, 3.0);
        let (progress, stroke, rest, thumb) = if disabled {
            (
                track.color,
                track.color,
                GREY_10.scale_alpha(127.0 / 255.0),
                GREY_40,
            )
        } else if hovered {
            let thumb = if status == slider::Status::Dragged {
                ACCENT
            } else {
                GREY_60
            };
            (darker_accent(9.338), darker_accent(5.901), GREY_20, thumb)
        } else {
            (ACCENT, darker_accent(9.338), GREY_10, GREY_50)
        };
        let fade = |c: Color| c.scale_alpha(opacity);
        track.color = fade(track.color);
        slider::Style {
            rail: slider::Rail {
                backgrounds: (fade(progress).into(), fade(rest).into()),
                borders: (track.color(fade(stroke)), track),
                width: 6.0,
            },
            handle: slider::Handle {
                shape: slider::HandleShape::Circle {
                    radius: THUMB * 0.5,
                },
                background: fade(thumb).into(),
                border_color: fade(Color::WHITE),
                border_width: 2.0,
                shadow: if disabled {
                    iced::Shadow::default()
                } else {
                    iced::Shadow {
                        color: Color::BLACK.scale_alpha(0.3 * opacity),
                        offset: Vector::new(0.0, 2.0),
                        blur_radius: 2.0,
                    }
                },
            },
        }
    }
}

/// Compute the indicator's paint for the current selection and interaction state.
fn indicator(
    theme: &Theme,
    checked: bool,
    disabled: bool,
    hovered: bool,
) -> (Color, Border, Color) {
    let (background, mut border) = field(theme, disabled, hovered);
    if !checked {
        return (background, border, Color::TRANSPARENT);
    }
    border.width = 0.0;
    let mut mark = Color::WHITE;
    let background = if disabled {
        mark.a = if theme.is_dark() { 0.4 } else { 0.8 };
        border.color
    } else if hovered {
        darker_accent(9.338)
    } else {
        ACCENT
    };
    (background, border, mark)
}

/// Map checkbox state to indicator background, outline and mark styling.
pub(super) fn checkbox_style(theme: &Theme, status: checkbox::Status) -> checkbox::Style {
    let (checked, disabled, hovered) = match status {
        checkbox::Status::Active { is_checked } => (is_checked, false, false),
        checkbox::Status::Hovered { is_checked } => (is_checked, false, true),
        checkbox::Status::Disabled { is_checked } => (is_checked, true, false),
    };
    let (background, border, icon_color) = indicator(theme, checked, disabled, hovered);
    checkbox::Style {
        background: background.into(),
        border,
        icon_color,
        text_color: Some(ink(theme, false)),
    }
}

/// Map radio selection and interaction state to indicator styling.
pub(super) fn radio_style(disabled: bool) -> impl Fn(&Theme, radio::Status) -> radio::Style {
    move |theme, status| {
        let (checked, hovered) = match status {
            radio::Status::Active { is_selected } => (is_selected, false),
            radio::Status::Hovered { is_selected } => (is_selected, true),
        };
        let (background, border, dot_color) = indicator(theme, checked, disabled, hovered);
        radio::Style {
            background: background.into(),
            dot_color,
            border_color: border.color,
            border_width: border.width,
            text_color: Some(ink(theme, false)),
        }
    }
}

/// Computed field size and type metrics shared by native-style editors.
pub(super) struct Field {
    /// Resolved control font used for intrinsic measurement.
    pub(super) font: Font,
    /// Outer field width after accounting for the sizing policy.
    pub(super) width: Length,
    /// Space reserved around field contents.
    pub(super) padding: Padding,
    /// Line height and baseline for the selected typeface.
    pub(super) metrics: Metrics,
}

impl Field {
    /// Resolve sizing and call the natural width function only for intrinsic widths.
    pub(super) fn new(mut style: Style, natural: impl FnOnce(Font, f32) -> f32) -> Self {
        let font = style.font().unwrap_or(typography::CONTROL);
        let padding = style.insets();
        if matches!(style.width, Length::Fit | Length::Shrink) {
            let edges = if style.border_box { padding.x() } else { 0.0 };
            style.width = Length::Fixed(natural(font, style.font_size) + edges);
        }
        let metrics = typography::metrics(font, style.font_size, style.line_height);
        Self {
            font,
            width: style.outer_width(),
            padding,
            metrics,
        }
    }

    /// Size an input using the natural width of twenty characters.
    pub(super) fn input(style: Style) -> Self {
        Self::new(style, |font, size| typography::input_width(font, size, 20))
    }
}

/// Align field text and shorthand indicators to the surrounding inline baseline.
pub(super) fn baseline(style: Style, height: f32) -> f32 {
    let padding = style.insets();
    let font = style.font().unwrap_or(typography::CONTROL);
    let metrics = typography::metrics(font, style.font_size, style.line_height);
    if matches!(style.tag, Tag::Checkbox | Tag::Radio) && !style.studio_control {
        return padding.top
            + metrics
                .baseline
                .max(3.0 + style.box_size.unwrap_or(INDICATOR) - 1.0);
    }
    padding.top + metrics.baseline + (height - padding.y() - metrics.line_height) * 0.5
}

// Shorthand checkboxes and radios have an inline label, an atomic control and
// normal text. The actual widget owns its focus, input and enabled policy.
/// Retained text state for the inline label accompanying an input marker.
type CaptionState = widget::text::State<<Renderer as text::Renderer>::Paragraph>;

/// Inline label composition whose marker keeps its own focus, input and enabled behavior.
struct Caption<'a, M> {
    /// Interactive checkbox or radio widget embedded in the text flow.
    marker: Element<'a, M>,
    /// Visible label supplied by the component.
    label: String,
    /// Shaped run combining the marker and label.
    paragraph: inline::Paragraph,
    /// Resolved display properties of the labeled control.
    style: Style,
    /// Text metrics used to align the marker with surrounding glyphs.
    metrics: Metrics,
    /// Spacing around the atomic control, including the gap before the label.
    margin: Padding,
}

/// Lay out a checkbox or radio marker inline with its wrapping caption.
pub(super) fn caption<'a, M: Clone + 'a>(
    style: Style,
    label: String,
    marker: Element<'a, M>,
) -> Element<'a, M> {
    let font = style.font().unwrap_or(typography::SERIF);
    let metrics = typography::metrics(font, style.font_size, style.line_height);
    let radio = style.tag == Tag::Radio;
    let margin = Padding {
        top: 3.0,
        right: style.column_gap.unwrap_or(style.gap),
        bottom: if radio { 0.0 } else { 3.0 },
        left: if radio { 5.0 } else { 4.0 },
    };
    let size = style.box_size.unwrap_or(INDICATOR);
    let paragraph = inline::Paragraph::new(&[
        inline::Item {
            index: 0,
            nowrap: style.nowrap,
            content: inline::Content::Atomic {
                width: size + margin.x(),
                height: size + margin.y(),
                baseline: margin.top + (size - 1.0).max(0.0),
            },
        },
        inline::Item {
            index: 1,
            nowrap: style.nowrap,
            content: inline::Content::Text {
                text: &label,
                font,
                size: style.font_size,
                metrics,
            },
        },
    ]);
    Element::new(Caption {
        marker,
        label,
        paragraph,
        style,
        metrics,
        margin,
    })
}

impl<M: Clone> Widget<M, Theme, Renderer> for Caption<'_, M> {
    /// Identify the retained paragraph state for this caption.
    fn tag(&self) -> tree::Tag {
        tree::Tag::of::<Caption<'static, ()>>()
    }

    /// Create the initial text layout state for the label.
    fn state(&self) -> tree::State {
        tree::State::new(CaptionState::default())
    }

    /// Reconcile retained child state with the current marker.
    fn diff(&mut self, tree: &mut Tree) {
        tree.diff_children(std::slice::from_mut(&mut self.marker));
    }

    /// Report the caption's requested dimensions to the parent.
    fn size(&self) -> Size<Length> {
        Size::new(self.style.outer_width(), self.style.outer_height())
    }

    /// Measure inline text and position the marker using the computed line geometry.
    fn layout(
        &mut self,
        tree: &mut Tree,
        renderer: &Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let size = self.size();
        let limits = limits.width(size.width).height(size.height);
        let inset = self.style.insets();
        let inner = limits.shrink(inset);
        let fit = self
            .paragraph
            .max_width
            .min(inner.max().width)
            .max(self.paragraph.min_width);
        let available = inner.resolve(size.width, size.height, Size::new(fit, 0.0));
        let content = self
            .paragraph
            .layout(available.width, self.metrics, self.style.alignment());
        let used = inner.resolve(
            size.width,
            size.height,
            Size::new(content.width, content.height),
        );
        let extent = used.expand(inset);
        if super::intrinsic_measurement() {
            return layout::Node::new(extent);
        }
        let fragments = &content.fragments;
        let _ = widget::text::layout(
            tree.state.downcast_mut::<CaptionState>(),
            renderer,
            &layout::Limits::NONE,
            &self.label,
            widget::text::Format {
                size: Some(Pixels(self.style.font_size)),
                font: self.style.font(),
                line_height: text::LineHeight::Absolute(Pixels(self.metrics.line_height)),
                shaping: text::Shaping::Advanced,
                wrapping: text::Wrapping::None,
                ..Default::default()
            },
        );
        inline::place(
            tree,
            renderer,
            &self.paragraph,
            &fragments[1..],
            Point::new(-inset.left, -inset.top),
            self.style,
        );

        let mut nodes = Vec::with_capacity(fragments.len());
        let marker = &fragments[0];
        let side = self.style.box_size.unwrap_or(INDICATOR);
        let box_limits = layout::Limits::new(Size::ZERO, Size::new(side, side));
        nodes.push(
            self.marker
                .as_widget_mut()
                .layout(&mut tree.children[0], renderer, &box_limits)
                .move_to(Point::new(
                    inset.left + marker.x + self.margin.left,
                    inset.top + marker.y + self.margin.top,
                )),
        );
        for part in &fragments[1..] {
            nodes.push(
                layout::Node::new(Size::new(part.width, part.height))
                    .move_to(Point::new(inset.left + part.x, inset.top + part.y)),
            );
        }
        layout::Node::with_children(extent, nodes)
    }

    /// Draw the control and shaped caption within the visible area.
    fn draw(
        &self,
        tree: &Tree,
        renderer: &mut Renderer,
        theme: &Theme,
        defaults: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        self.marker.as_widget().draw(
            &tree.children[0],
            renderer,
            theme,
            defaults,
            layout.child(0),
            cursor,
            viewport,
        );
        let color = self
            .style
            .paint
            .color
            .color(theme)
            .unwrap_or_else(|| ink(theme, false))
            .scale_alpha(self.style.paint.opacity);
        widget::text::draw_state(
            tree.state.downcast_ref::<CaptionState>(),
            renderer,
            defaults,
            layout.bounds(),
            widget::text::Style { color: Some(color) },
            viewport,
        );
    }

    /// Expose the marker and caption to Iced widget operations.
    fn operate(
        &mut self,
        tree: &mut Tree,
        layout: Layout<'_>,
        renderer: &Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        operation.container(None, layout.bounds());
        operation.traverse(&mut |operation| {
            self.marker.as_widget_mut().operate(
                &mut tree.children[0],
                layout.child(0),
                renderer,
                operation,
            );
            if let Some(bounds) = layout
                .children()
                .skip(1)
                .map(|line| line.bounds())
                .reduce(|a, b| a.union(&b))
            {
                let state = tree.state.downcast_ref::<CaptionState>();
                operation.text(None, bounds, state.rendered_text().unwrap_or(&self.label));
            }
        });
    }

    /// Forward input to the marker using its measured position in the caption.
    fn update(
        &mut self,
        tree: &mut Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &Renderer,
        shell: &mut Shell<'_, M>,
        viewport: &Rectangle,
    ) {
        let state = tree.state.downcast_mut::<CaptionState>();
        widget::text::update_state(state, event, layout.bounds(), cursor, shell);
        // Let the control process the original event once with the hit region
        // expanded to this label. Gaps between line fragments stay inactive.
        let cursor =
            if cursor.is_over(layout.child(0).bounds()) || state.hit(layout.bounds(), cursor) {
                cursor
            } else {
                mouse::Cursor::Unavailable
            };
        self.marker.as_widget_mut().update(
            // CLEANUP-IGNORE: Iced Widget::update arguments after per-fragment marker hit testing.
            &mut tree.children[0],
            event,
            layout,
            cursor,
            renderer,
            shell,
            viewport,
        );
    }

    /// Resolve pointer feedback for the labeled control.
    fn mouse_interaction(
        &self,
        tree: &Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &Renderer,
    ) -> mouse::Interaction {
        if tree
            .state
            .downcast_ref::<CaptionState>()
            .hit(layout.bounds(), cursor)
        {
            return mouse::Interaction::Text;
        }
        self.marker.as_widget().mouse_interaction(
            &tree.children[0],
            layout.child(0),
            cursor,
            viewport,
            renderer,
        )
    }

    /// Forward any overlay owned by the embedded marker.
    fn overlay<'a>(
        &'a mut self,
        tree: &'a mut Tree,
        _: Layout<'a>,
        renderer: &Renderer,
        _: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'a, M, Theme, Renderer>> {
        widget::text::context_menu_overlay(
            tree.state.downcast_mut::<CaptionState>(),
            renderer,
            translation,
        )
    }
}
