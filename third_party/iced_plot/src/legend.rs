use crate::{Element, PlotUiMessage, PlotWidget, ShapeId, Theme};
use iced::advanced::{Layout, Renderer as _, Widget, layout, renderer, widget::{Operation, Tree, tree}};
use iced::alignment::{Horizontal, Vertical};
use iced::widget::{Container, button, column, container, row, space, text};
use iced::{Color, Length, Rectangle, Size, mouse};
use iced_fluent_theme::button::rounded::subtle;

#[derive(Debug, Clone, Copy)]
pub(crate) struct LegendEntry<'a> {
    pub(crate) id: ShapeId,
    pub(crate) label: &'a str,
    pub(crate) color: Color,
    pub(crate) hidden: bool,
}

const SWATCH: f32 = 12.0;
const THICKNESS: f32 = 3.0;
const GAP: f32 = 5.0;

/// The inline row measures only the visible prefix, with the reading's shape
/// first. The ordinary full legend retains the complete order and hidden rows.
struct Inline<'a> {
    plot: &'a PlotWidget,
    primary: Option<ShapeId>,
}

impl Inline<'_> {
    fn labels(&self) -> impl Iterator<Item = LegendEntry<'_>> {
        let primary = self.primary.and_then(|id| self.plot.legend_entries().find(|e| e.id == id));
        primary.into_iter()
            .chain(self.plot.legend_entries().filter(|e| Some(e.id) != self.primary))
            .filter(|e| !e.hidden)
    }
}

type Labels = Vec<text::State<<iced::Renderer as iced::advanced::text::Renderer>::Paragraph>>;

impl Widget<PlotUiMessage, Theme, iced::Renderer> for Inline<'_> {
    fn tag(&self) -> tree::Tag {
        tree::Tag::of::<Labels>()
    }

    fn state(&self) -> tree::State {
        tree::State::new(Labels::new())
    }

    fn size(&self) -> Size<Length> {
        Size::new(Length::Fill, Length::Shrink)
    }

    fn layout(&mut self, tree: &mut Tree, renderer: &iced::Renderer, limits: &layout::Limits) -> layout::Node {
        let states = tree.state.downcast_mut::<Labels>();
        let mut nodes = Vec::with_capacity(states.len());
        let mut x = SWATCH + GAP;
        let mut height = 0.0_f32;
        for (i, entry) in self.labels().enumerate() {
            if x >= limits.max().width { break; }
            if i == states.len() { states.push(text::State::default()); }
            let available = limits.max().width - x;
            let width = if i == 0 { available } else { f32::INFINITY };
            let node = text::layout(
                &mut states[i], renderer,
                &layout::Limits::new(Size::ZERO, Size::new(width, limits.max().height)),
                entry.label,
                text::Format {
                    size: Some(12.0.into()), wrapping: text::Wrapping::None,
                    ellipsis: text::Ellipsis::End, ..Default::default()
                },
            );
            if node.size().width > available { break; }
            let next = x + node.size().width + 12.0 + SWATCH + GAP;
            height = height.max(node.size().height);
            nodes.push(node.move_to((x, 0.0)));
            x = next;
        }
        let size = limits.resolve(Length::Fill, Length::Shrink, Size::new(0.0, height));
        layout::Node::with_children(size, nodes)
    }

    fn operate(&mut self, _: &mut Tree, layout: Layout<'_>, _: &iced::Renderer, operation: &mut dyn Operation) {
        for (node, entry) in layout.children().zip(self.labels()) {
            operation.text(None, node.bounds(), entry.label);
        }
    }

    fn draw(
        &self, tree: &Tree, renderer: &mut iced::Renderer, theme: &Theme,
        style: &renderer::Style, layout: Layout<'_>, _: mouse::Cursor, viewport: &Rectangle,
    ) {
        let Some(clip) = layout.bounds().intersection(viewport) else { return };
        let states = tree.state.downcast_ref::<Labels>();
        for ((node, state), entry) in layout.children().zip(states).zip(self.labels()) {
            let bounds = node.bounds();
            let swatch = Rectangle {
                x: bounds.x - GAP - SWATCH, y: bounds.center_y() - THICKNESS * 0.5,
                width: SWATCH, height: THICKNESS,
            };
            if let Some(bounds) = swatch.intersection(&clip) {
                renderer.fill_quad(renderer::Quad { bounds, ..Default::default() }, entry.color);
            }
            text::draw_state(state, renderer, style, bounds, text::Style {
                color: Some(theme.tokens().neutral_foreground2),
            }, &clip);
        }
    }
}

pub(crate) fn inline(plot: &PlotWidget, primary: Option<ShapeId>) -> Element<'_, PlotUiMessage> {
    let labels = Element::new(Inline { plot, primary });
    let caption = if plot.legend_collapsed() { "Legend ▾" } else { "Legend ▴" };
    button(row![labels, text(caption).size(11.0).single_line()].spacing(4.0).align_y(Vertical::Center))
        .width(Length::Fill)
        .height(18.0)
        .padding(0.0)
        .style(subtle)
        .id(plot.legend_control_id())
        .focusable()
        .accessible_name("Toggle legend")
        .on_press(PlotUiMessage::ToggleLegend)
        .into()
}

pub(crate) fn entries(plot: &PlotWidget) -> Element<'_, PlotUiMessage> {
    let mut list = column![].spacing(2.0);
    for entry in plot.legend_entries() {
        let swatch = container(space())
            .width(SWATCH)
            .height(THICKNESS)
            .style(move |theme: &Theme| {
                let color = if entry.hidden { theme.tokens().neutral_stroke1 } else { entry.color };
                color.into()
            });
        let label = text(entry.label).size(12.0).wrapping(text::Wrapping::WordOrGlyph);
        let item = button(row![swatch, label].spacing(GAP).align_y(Vertical::Center))
            .id(plot.series_control_id(entry.id))
            .focusable()
            .style(subtle)
            .padding(2.0)
            .on_press(PlotUiMessage::ToggleSeriesVisibility(entry.id));
        list = list.push(item);
    }
    list.into()
}

pub(crate) fn legend(widget: &PlotWidget, collapsed: bool) -> Option<Element<'_, PlotUiMessage>> {
    widget.legend_entries().next()?;
    let toggle = button(text(if collapsed { "▶ Legend" } else { "▼ Legend" }).size(12.0))
        .on_press(PlotUiMessage::ToggleLegend);
    if collapsed {
        return Some(legend_container(toggle).into());
    }
    Some(legend_container(column![toggle, entries(widget)].spacing(4.0))
        .style(|theme| widget.update_style(theme).legend)
        .into())
}

fn legend_container<'a>(
    content: impl Into<Element<'a, PlotUiMessage>>,
) -> Container<'a, PlotUiMessage, Theme> {
    container(content)
        .padding(4.0)
        .align_x(Horizontal::Left)
        .align_y(Vertical::Top)
}
