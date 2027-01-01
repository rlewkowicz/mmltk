//! Presentation, interaction and inspection for authored elements. The
//! formatting context owns sizing and placement of all direct children.
mod image;

use super::flow::{self, Item};
use super::style::{ButtonPaint, Display, Palette};
use super::{Attrs, Icon, Style};
use crate::decoration::{Decoration, Frame};
use crate::fluent_theme::Element;
use crate::integration_control::{DatasetTextKind, observe_dataset_text};
use crate::view::{modal, shared};
use iced::widget::{Grid, Stack, container, scrollable, text};
use iced::{Center, Fill, Length};

/// Render styled text with selection, alignment and typography determined by the element
/// attributes.
pub(super) fn span<'a, M: 'a>(
    attrs: Attrs<M>,
    content: iced::advanced::text::Fragment<'a>,
) -> Element<'a, M> {
    let style = attrs.style;
    if style.selectable {
        let mut value = shared::status_text(content);
        if style.width() == Length::Shrink {
            value = value.compact();
        }
        if style.font_size > 0.0 {
            value = value.size(style.font_size);
        }
        if style.text_center {
            value = value.align_x(Center);
        } else if style.text_end {
            value = value.align_x(iced::Right);
        }
        if let Some(paint) = style.text_paint() {
            value = value.style(paint);
        }
        return if let Some(id) = attrs.hint_for {
            value.with_hint().for_target(id).into()
        } else {
            value.into()
        };
    }
    let mut value = text(content);
    if style.font_size > 0.0 {
        value = value.size(style.font_size);
    }
    let metrics = flow::metrics(style);
    value = value
        .line_height(iced::advanced::text::LineHeight::Absolute(
            metrics.line_height.into(),
        ))
        .shaping(iced::advanced::text::Shaping::Advanced)
        .wrapping(text::Wrapping::None);
    if style.width() != Length::Fit {
        value = value.width(style.width());
    }
    if style.height() != Length::Fit {
        value = value.height(style.height());
    }
    if style.text_center {
        value = value.align_x(Center);
    } else if style.text_end {
        value = value.align_x(iced::Right);
    }
    if style.align_center {
        value = value.align_y(Center);
    } else if style.align_end {
        value = value.align_y(iced::Alignment::End);
    }
    if style.nowrap {
        value = value.single_line();
    }
    if style.ellipsis {
        value = value.ellipsis(iced::advanced::text::Ellipsis::End);
    }
    if let Some(paint) = style.text_paint() {
        value = value.style(paint);
    }
    value.font_maybe(style.font()).into()
}

/// Each canonical import has one slot in the compiled site. Only the host
/// compiler constructs these values from validated, oriented RGBA pixels.
#[derive(Clone, Copy, Debug)]
pub(super) struct ImageAsset {
    /// Index of the compiled import in the renderer's binding cache.
    pub(super) slot: usize,
    /// Natural pixel dimensions of the oriented image.
    pub(super) size: iced::Size<u32>,
    /// Static premultiplied RGBA bytes supplied by the compiled site.
    pub(super) pixels: &'static [u8],
}

/// Select a themed icon or an imported static raster for image display.
pub(super) enum ImageSource {
    /// Draw a control glyph using the current style and interaction state.
    Glyph(
        /// Icon whose appearance reflects selection and availability.
        Icon,
    ),
    /// Draw an image compiled into the site.
    Asset(
        /// Static image slot and pixel data used by the shader.
        ImageAsset,
    ),
}

impl From<Icon> for ImageSource {
    /// Select the glyph path for a supplied icon.
    fn from(value: Icon) -> Self {
        Self::Glyph(value)
    }
}

impl From<ImageAsset> for ImageSource {
    /// Select the raster path for a compiled image import.
    fn from(value: ImageAsset) -> Self {
        Self::Asset(value)
    }
}

/// Render a state-aware icon or scale a static image down to fit available space.
pub(super) fn img<'a, M: 'a>(attrs: Attrs<M>, source: impl Into<ImageSource>) -> Element<'a, M> {
    match source.into() {
        ImageSource::Glyph(icon) => {
            let selected = attrs.selected || matches!(icon, Icon::Disclosure(true));
            let color = attrs.style.paint.color;
            icon.view(selected, !attrs.disabled, move |theme| {
                if color == super::Paint::CanvasText {
                    None
                } else {
                    color.color(theme)
                }
            })
        }
        ImageSource::Asset(asset) => {
            let natural = iced::Size::from((asset.size.width, asset.size.height));
            iced::widget::responsive(move |bounds| {
                let size = iced::ContentFit::ScaleDown.fit(natural, bounds);
                iced::widget::shader(asset)
                    .width(size.width)
                    .height(size.height)
            })
            .width(Length::Shrink)
            .height(Length::Shrink)
            .into()
        }
    }
}

/// Clip horizontal primitives to the viewport while preserving measured size and progress fraction.
enum Track {
    /// Paint an inset horizontal separator.
    InsetRule,
    /// Paint the visible part of a progress track.
    Progress,
}

/// Distinct tree state tag separating a track decoration from its stateless child.
#[derive(Default)]
struct TrackState;

impl Decoration for Track {
    /// Use the track-specific marker for Iced state reconciliation.
    type State = TrackState;

    /// Clip track painting to the visible region without changing child layout.
    fn draw<M>(&self, frame: Frame<'_, M>, renderer: &mut iced::Renderer) {
        use iced::advanced::{Renderer as _, renderer::Quad};
        use iced::{Color, Rectangle};

        let bounds = frame.layout.bounds();
        let Some(clip) = bounds.intersection(frame.viewport) else {
            return;
        };
        let paint = |renderer: &mut iced::Renderer| match self {
            Self::Progress => frame.draw(renderer),
            Self::InsetRule => {
                // The inset's top and left are two thirds of CSS gray.
                let mut edge = |x, y, width, height, gray| {
                    renderer.fill_quad(
                        Quad {
                            bounds: Rectangle {
                                x,
                                y,
                                width,
                                height,
                            },
                            snap: true,
                            ..Default::default()
                        },
                        Color::from_rgb8(gray, gray, gray),
                    );
                };
                let Rectangle {
                    x,
                    y,
                    width,
                    height,
                } = bounds;
                edge(x, y, width, 1., 85);
                edge(x, y + height - 1., width, 1., 128);
                if height > 2. {
                    edge(x, y + 1., 1., height - 2., 85);
                    edge(x + width - 1., y + 1., 1., height - 2., 128);
                }
            }
        };
        if bounds.is_within(frame.viewport) {
            paint(renderer);
        } else {
            renderer.with_layer(clip, paint);
        }
    }
}

/// Construct the styled horizontal rule with inset clipping when required.
pub(super) fn hr<'a, M: 'a>(attrs: Attrs<M>) -> Element<'a, M> {
    let mut style = attrs.style;
    if !style.studio_control {
        if matches!(style.width, Length::Fit | Length::Shrink) {
            style.width = Fill;
        }
        let rule = iced::widget::space()
            .width(style.outer_width())
            .height(style.insets().y());
        return annotate(Track::InsetRule.wrap(rule.into()), attrs.id, None, None);
    }
    if attrs.id.is_none() && style.padding == [0.0; 4] && style.width() == Length::Fit {
        return iced::widget::rule::horizontal(1).into();
    }
    let mut line = container(
        iced::widget::rule::horizontal(1).style(crate::fluent_theme::card_section_divider),
    )
    .padding(style.padding())
    .width(style.width());
    if let Some(id) = attrs.id {
        line = line.id(id);
    }
    line.into()
}

/// Route children to stacking, specialized workspace grids or the ordinary CSS flow solver.
fn layout<'a, M: 'a>(s: Style, children: Vec<Item<'a, M>>) -> Element<'a, M> {
    if s.stack {
        return Stack::from_vec(flow::elements(children)).into();
    }
    // The workspace's paired groups and full-row detail slots are native
    // extensions. Ordinary equal tracks always use the CSS grid algorithm.
    if s.display == Display::Grid {
        if s.separator {
            return shared::separator::paired_groups(
                ((s.breakpoint - s.gap) / 2.0).max(1.0),
                s.gap,
                flow::elements(children),
            );
        }
        if let Some(cell) = s.detail_after {
            let grid = Grid::from_vec(flow::elements(children))
                .spacing(s.gap)
                .leading_detail_after(cell);
            return if s.breakpoint > 0.0 {
                let min = (s.breakpoint - (s.columns - 1) as f32 * s.gap) / s.columns as f32;
                grid.responsive_columns(min.max(1.0), s.columns)
            } else {
                grid.columns(s.columns)
            }
            .into();
        }
    }
    flow::view(s, children)
}

/// Constrain and style a container around a measured child with an optional widget ID.
fn decorate<'a, M: 'a>(s: Style, id: Option<String>, child: Element<'a, M>) -> Element<'a, M> {
    let mut panel = container(child).constrain_content();
    if let Some(id) = id {
        panel = panel.id(id);
    }
    if s.absolute {
        panel = panel.width(Fill).height(Fill);
    } else {
        if s.outer_width() != Length::Fit {
            panel = panel.width(s.outer_width());
        }
        if s.outer_height() != Length::Fit {
            panel = panel.height(s.outer_height());
        }
    }
    if !s.scroll_x() && !s.scroll_y() {
        panel = panel.padding(s.insets());
    }
    if s.has_box() {
        let background = s.paint.background;
        panel = if background == super::Paint::Card {
            crate::integration_control::observe_card(panel, s.container_paint())
        } else if s.has_decoration() || s.animation.is_some() {
            panel.style(s.container_paint())
        } else {
            panel.style(move |theme| background.panel(theme))
        };
    }
    panel.clip_axes(s.clip_axes()).into()
}

/// Assemble a standard block using the resolved child layout.
pub(super) fn div<'a, M: Clone + 'a>(
    attrs: Attrs<'a, M>,
    children: Vec<Item<'a, M>>,
) -> Element<'a, M> {
    div_with(attrs, children, std::convert::identity)
}

/// Lay out block or dropdown content and apply the caller's wrapper before framing.
pub(super) fn div_with<'a, M: Clone + 'a>(
    mut attrs: Attrs<'a, M>,
    mut children: Vec<Item<'a, M>>,
    wrap: impl FnOnce(Element<'a, M>) -> Element<'a, M>,
) -> Element<'a, M> {
    let content = if let Some(dismiss) = attrs.dismiss.take() {
        let panel = (children.len() == 2).then(|| children.pop().unwrap());
        super::dropdown::view(
            layout(attrs.style, children),
            panel.map(Item::into_element),
            dismiss,
        )
    } else {
        layout(attrs.style, children)
    };
    frame(attrs, wrap(content))
}

/// Apply container styling, scrolling and interaction behavior around the inner content.
pub(super) fn frame<'a, M: Clone + 'a>(
    mut attrs: Attrs<'a, M>,
    mut child: Element<'a, M>,
) -> Element<'a, M> {
    let s = attrs.style;
    if let Some(visible) = attrs.reveal {
        let id = attrs.id.take().expect("reveal requires a stable id");
        let disclosure = shared::disclosure(id, visible, child);
        child = if attrs.animate_resize {
            disclosure.animate_resize()
        } else {
            disclosure
        }
        .into();
    }
    let scrolling = s.scroll_x() || s.scroll_y();
    if scrolling {
        use scrollable::{Direction, Scrollbar};
        if s.insets() != iced::Padding::ZERO {
            child = container(child).padding(s.insets()).into();
        }
        let mut bar = Scrollbar::new();
        if let Some(width) = s.scrollbar_width {
            bar = bar.width(width).scroller_width(width);
        }
        if let Some(spacing) = s.scrollbar_spacing {
            bar = bar.spacing(spacing);
        }
        let direction = match (s.scroll_x(), s.scroll_y()) {
            (true, true) => Direction::Both {
                horizontal: bar,
                vertical: bar,
            },
            (true, false) => Direction::Horizontal(bar),
            _ => Direction::Vertical(bar),
        };
        let mut viewport = scrollable(child)
            .direction(direction)
            .style(crate::fluent_theme::scrollable_default);
        if let Some(position) = attrs.remember {
            viewport = viewport.remember(position);
        }
        if let Some(id) = attrs.id.take() {
            viewport = viewport.id(id);
        }
        if s.absolute {
            viewport = viewport.height(Fill).width(Fill);
        } else {
            if s.outer_width() != Length::Fit {
                viewport = viewport.width(s.outer_width());
            }
            if s.outer_height() != Length::Fit {
                viewport = viewport.height(s.outer_height());
            }
        }
        child = viewport.into();
    }
    if attrs.handles_escape {
        child = modal::layer(true, child)
            .escape_group(attrs.escape, attrs.return_focus)
            .into();
    }
    if attrs.id.is_some()
        || s.absolute
        || s.clip_axes() != [false; 2]
        || s.has_box()
        || (!scrolling && (s.outer_width() != Length::Fit || s.outer_height() != Length::Fit))
        || (!scrolling && s.insets() != iced::Padding::ZERO)
    {
        child = decorate(s, attrs.id, child);
    }
    if attrs.opaque {
        child = iced::widget::opaque(child);
    }
    if let Some((cover, covered)) = attrs.cover {
        child = modal::layer(!covered, child).cover(cover).into();
    }
    if s.hidden {
        return crate::view::image_viewer::control_footprint(child);
    }
    child
}

/// Construct an interactive button around its laid-out children.
pub(super) fn button<'a, M: Clone + 'a>(
    attrs: Attrs<M>,
    children: Vec<Item<'a, M>>,
) -> Element<'a, M> {
    let child = button_content(attrs.style, children);
    button_child(attrs, child)
}

/// Resolve the button's child formatting context from its style.
pub(super) fn button_content<'a, M: 'a>(
    style: Style,
    children: Vec<Item<'a, M>>,
) -> Element<'a, M> {
    layout(style, children)
}

/// Wrap a single prepared child in a button with default paint behavior.
pub(super) fn button_child<'a, M: Clone + 'a>(
    attrs: Attrs<M>,
    child: Element<'a, M>,
) -> Element<'a, M> {
    painted_button(attrs, child, None::<ButtonPaint>)
}

/// Combine authored paint and pointer rules with focus and activation behavior.
pub(super) fn painted_button<'a, M: Clone + 'a>(
    attrs: Attrs<M>,
    child: Element<'a, M>,
    rules: Option<ButtonPaint<impl Fn(&mut Palette, bool, bool, bool) + Copy + 'a>>,
) -> Element<'a, M> {
    let s = attrs.style;
    let selected = attrs.selected;
    let pointer = attrs.pointer;
    let rules = (rules.is_some() || pointer.is_some()).then(|| ButtonPaint {
        focus_visible: rules.is_some_and(|r| r.focus_visible)
            || pointer.is_some_and(|r| r.focus_visible),
        update: move |palette: &mut Palette, hover, active, focus| {
            if let Some(rules) = rules {
                (rules.update)(palette, hover, active, focus);
            }
            if let Some(pointer) = pointer {
                pointer.apply(palette, hover, active, focus);
            }
        },
    });
    let mut target = iced::widget::button(child)
        .on_press_maybe(attrs.press.filter(|_| !attrs.disabled))
        .width(s.outer_width())
        .height(s.outer_height())
        .padding(s.insets())
        .clip_axes(s.clip_axes());
    if attrs.focusable {
        target = target.focusable();
    }
    let sample = crate::integration_control::ButtonSample::for_id(attrs.id.as_deref());
    let paint = |visible| s.button_paint(selected, visible, rules);
    let mut target = match sample {
        Some(sample) => target.style(sample.observe(paint(false))),
        None if s.paint.background == super::Paint::Navigation
            || pointer.is_some_and(|p| p.navigation) =>
        {
            crate::integration_control::observe_navigation(target, selected, paint(false))
        }
        None if s.studio_control && !s.has_button_overrides(rules.is_some()) => {
            // Keep each function item zero-sized when Iced boxes the style.
            if selected {
                target.style(crate::fluent_theme::button_selected)
            } else {
                target.style(crate::fluent_theme::button_secondary)
            }
        }
        None => target.style(paint(false)),
    };
    if rules.is_some_and(|rules| rules.focus_visible) {
        target = match sample {
            Some(sample) => target.focus_visible_style(sample.observe(paint(true))),
            None => target.focus_visible_style(paint(true)),
        };
    }
    let hint_owner = attrs
        .title
        .as_ref()
        .and(attrs.id.as_deref())
        .map(|id| iced::widget::Id::from(id.to_owned()));
    if let Some(id) = attrs.id {
        target = target.id(id);
    }
    if let Some(name) = attrs.accessible_name {
        target = target.accessible_name(name);
    }
    with_hint(
        target.into(),
        hint_owner,
        attrs.title.map(|title| (title, s.tooltip)),
    )
}

/// Text and glyphs use a container only for an authored inspection id.
/// Interactive widgets own their id directly so focus stays on the control.
pub(super) fn annotate<'a, M: 'a>(
    mut target: Element<'a, M>,
    id: Option<String>,
    title: Option<(String, super::style::Tooltip)>,
    owner: Option<iced::widget::Id>,
) -> Element<'a, M> {
    if let Some(id) = id {
        target = match DatasetTextKind::Description.sample(Some(&id)) {
            Some(key) => observe_dataset_text(Some(key), DatasetTextKind::Description, target),
            None => container(target).constrain_content().id(id).into(),
        };
    }
    with_hint(target, owner, title)
}

/// Attach an optional styled tooltip to its target and owner.
fn with_hint<'a, M: 'a>(
    target: Element<'a, M>,
    owner: Option<iced::widget::Id>,
    title: Option<(String, super::style::Tooltip)>,
) -> Element<'a, M> {
    let Some((title, style)) = title else {
        return target;
    };
    let mut caption = text(title);
    if style.font_size > 0.0 {
        caption = caption.size(style.font_size);
    }
    if style.max_width > 0.0 {
        caption = caption.width(Length::Shrink.max(style.max_width));
    }
    if style.wrap_anywhere {
        caption = caption.wrapping(text::Wrapping::WordOrGlyph);
    }
    // A fixed tooltip reserves the panel width while its lines keep their
    // measured extent for selection and text operations.
    let label: Element<'a, M> = if style.width > 0.0 {
        let width = if style.max_width > 0.0 {
            style.width.min(style.max_width)
        } else {
            style.width
        };
        container(caption).width(width).into()
    } else {
        caption.into()
    };
    let hint = shared::tooltip::passive(target, label).show_on_focus();
    match owner {
        Some(id) => hint.for_target(id).into(),
        None => hint.into(),
    }
}

/// Render the current progress value inside a clipped track.
pub(super) fn progress<'a, M: 'a>(attrs: Attrs<M>, fraction: f32) -> Element<'a, M> {
    let style = attrs.style.progress_dimensions();
    let title = attrs.title.map(|title| (title, style.tooltip));
    let width = style.outer_width();
    let height = style.outer_height();
    let bar = iced::widget::progress_bar(0.0..=1.0, fraction);
    let track = if style.studio_control {
        bar.length(width).girth(height).into()
    } else {
        // The default rail is six pixels high, centered in the native box.
        container(bar.girth(6)).width(width).center_y(height).into()
    };
    annotate(Track::Progress.wrap(track), attrs.id, title, None)
}

#[cfg(test)]
mod tests;
