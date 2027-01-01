//! CSS formatting contexts over the direct children of one authored box.
//! Keep the Iced tree in document order, even when a line wraps or an item
//! is visually offset. Layout never replays a binding or creates controls.
#[cfg(test)]
pub(in crate::studio) mod tests;
mod tracks;
pub(crate) use tracks::{layout_instant, measuring as intrinsic_measurement};

use super::style::{Display, Style, Tag};
use super::{control, inline, typography};
use crate::fluent_theme::Element;
use iced::advanced::{
    layout::{Limits, Node},
    text::Fragment,
    widget::Tree,
};
use iced::{Length, Point, Renderer, Size};
use std::cell::{Cell, OnceCell};
use std::ops::Range;
use taffy::Baselines;

// Iced returns a Node across a widget boundary, without its line metrics.
// Read those from the same layout, scoped to the enclosing authored box.
thread_local! {
    //// Thread-local baseline exchange scoped to the layout of one authored box.
    static LINES: Cell<Baselines> = const { Cell::new(Baselines::NONE) };
}

/// Include a child's first and last baselines after translating by its vertical offset.
fn include_lines(parent: &mut Baselines, top: f32, child: Baselines) {
    if let Some(y) = child.first {
        parent.first.get_or_insert(top + y);
    }
    if let Some(y) = child.last.or(child.first) {
        parent.last = Some(top + y);
    }
}

/// One authored flow child combining its widget with layout metadata.
pub(super) struct Item<'a, M> {
    /// Iced element retained in document order.
    element: Element<'a, M>,
    /// Layout facts needed to measure and position this child.
    spec: Spec<'a>,
}

/// Formatting information independent of the element's message type.
struct Spec<'a> {
    /// Computed box, typography and display properties for this child.
    style: Style,
    /// Optional text content available for shared inline shaping.
    text: Option<Box<Text<'a>>>,
    /// Whether the child uses a native widget's intrinsic sizing behavior.
    native: bool,
    /// Whether the source supplied collapsible spacing before this item.
    preceded_by_space: bool,
}

/// Text storage and reusable shaping retained for the immutable view. A width change still rebuilds
/// line breaks and visual order.
struct Text<'a> {
    /// Original fragment borrowed or owned by the view.
    content: Fragment<'a>,
    /// Lazily shaped paragraph reused when available width changes.
    paragraph: OnceCell<inline::Paragraph>,
}

impl Spec<'_> {
    /// Identify an anonymous text leaf eligible for inline grouping.
    fn anonymous(&self) -> bool {
        self.style.tag == Tag::Text && self.text.is_some()
    }
}

/// Associate text and resolved type metrics with a source item index.
fn text_item(index: usize, s: Style, text: &str) -> inline::Item<'_> {
    inline::Item {
        index,
        nowrap: s.nowrap,
        content: inline::Content::Text {
            text,
            font: s.font().unwrap_or(iced_fluent_theme::font::REGULAR),
            size: s.font_size,
            metrics: metrics(s),
        },
    }
}

impl<'a, M: 'a> Item<'a, M> {
    /// Consume the flow item and return its Iced element.
    pub(super) fn into_element(self) -> Element<'a, M> {
        self.element
    }

    /// Apply an element wrapper while preserving the child's formatting metadata.
    pub(super) fn wrap(mut self, wrap: impl FnOnce(Element<'a, M>) -> Element<'a, M>) -> Self {
        self.element = wrap(self.element);
        self
    }

    /// Pair a styled widget with an ordinary flow specification.
    pub(super) fn new(style: Style, element: Element<'a, M>) -> Self {
        let element = if style.display == Display::None {
            iced::widget::space().width(0).height(0).into()
        } else {
            element
        };
        Self {
            element,
            spec: Spec {
                style,
                text: None,
                native: false,
                preceded_by_space: false,
            },
        }
    }

    /// Create a text flow item with a lazily initialized shaping cache.
    pub(super) fn text(style: Style, text: Fragment<'a>, element: Element<'a, M>) -> Self {
        if style.display == Display::None {
            return Self::new(style, element);
        }
        Self {
            element,
            spec: Spec {
                style: style.resolved_text(),
                text: Some(Box::new(Text {
                    content: text,
                    paragraph: OnceCell::new(),
                })),
                native: false,
                preceded_by_space: false,
            },
        }
    }

    /// Record a source space preceding the item for whitespace normalization.
    pub(super) fn preceded_by_space(mut self) -> Self {
        self.spec.preceded_by_space = true;
        self
    }

    /// Wrap an existing native element for use in the authored formatting context.
    pub(super) fn native(element: Element<'a, M>) -> Self {
        let size = element.as_widget().size();
        let style = Style {
            width: size.width,
            height: size.height,
            border_box: true,
            ..Style::default()
        };
        Self {
            element,
            spec: Spec {
                style,
                text: None,
                native: true,
                preceded_by_space: false,
            },
        }
    }
}

/// Extract child elements in document order for a specialized layout.
pub(super) fn elements<'a, M: 'a>(children: Vec<Item<'a, M>>) -> Vec<Element<'a, M>> {
    children.into_iter().map(Item::into_element).collect()
}

/// Resolve typography for the element's selected font, size and line height.
pub(super) fn metrics(style: Style) -> typography::Metrics {
    typography::metrics(
        style.font().unwrap_or(iced_fluent_theme::font::REGULAR),
        style.font_size,
        style.line_height,
    )
}

/// Determine whether a display style participates in an inline run.
fn inline_level(s: Style) -> bool {
    matches!(
        s.display,
        Display::Inline | Display::InlineBlock | Display::InlineFlex
    )
}

/// Compute a widget's baseline from its control style and measured height.
fn baseline(s: Style, height: f32) -> f32 {
    match s.tag {
        Tag::Select | Tag::TextInput | Tag::Number | Tag::Checkbox | Tag::Radio => {
            control::baseline(s, height)
        }
        Tag::Span | Tag::Text | Tag::Label | Tag::H2 | Tag::H3 => metrics(s).baseline,
        _ => height,
    }
}

/// When a mount returns text directly to an Iced slot, there is no
/// surrounding formatting context to collapse whitespace and break lines.
pub(super) fn standalone<'a, M: 'a>(item: Item<'a, M>) -> Element<'a, M> {
    let style = item.spec.style;
    if style.selectable || style.ellipsis {
        item.element
    } else {
        view(style, vec![item])
    }
}

/// Build one formatting context while preserving child state in document order.
pub(super) fn view<'a, M: 'a>(style: Style, children: Vec<Item<'a, M>>) -> Element<'a, M> {
    let (elements, specs): (Vec<_>, Vec<_>) =
        children.into_iter().map(|i| (i.element, i.spec)).unzip();
    let mut cache = tracks::Measurements::default();
    iced::widget::Row::from_vec(elements)
        .width(if style.width.is_fill() && !style.scroll_x() {
            Length::Fill
        } else {
            Length::Shrink
        })
        .height(if style.height.is_fill() && !style.scroll_y() {
            Length::Fill
        } else {
            Length::Shrink
        })
        .layout_with(move |elements, trees, renderer, limits| {
            cache.layout(|cache| {
                let mut flow = Context {
                    layout: &mut |i, tree, limits| {
                        elements[i].as_widget_mut().layout(tree, renderer, limits)
                    },
                    trees,
                    renderer,
                    specs: &specs,
                };
                flow.solve(style, *limits, cache)
            })
        })
        .into()
}

/// Borrowed layout inputs shared by block, inline and track measurement.
struct Context<'b, 'a> {
    /// Message-independent callback for laying out a child by index.
    layout: &'b mut dyn FnMut(usize, &mut Tree, &Limits) -> Node,
    /// Mutable retained widget states corresponding to source items.
    trees: &'b mut [Tree],
    /// Renderer used for measuring and placing child elements.
    renderer: &'b Renderer,
    /// Immutable formatting specifications in document order.
    specs: &'b [Spec<'a>],
}

impl<'b> Context<'b, '_> {
    // The first source retains the paragraph for this immutable range.
    // A solitary selectable or ellipsized leaf owns its own sizing.
    /// Retrieve or shape a paragraph suitable for the requested range of children.
    fn paragraph(&self, range: Range<usize>) -> Option<&'b inline::Paragraph> {
        let first = &self.specs[range.start];
        let text = first.text.as_ref()?;
        if range.len() == 1 && (first.style.selectable || first.style.ellipsis) {
            return None;
        }
        Some(text.paragraph.get_or_init(|| {
            if range.len() == 1 {
                inline::Paragraph::new(&[text_item(range.start, first.style, &text.content)])
            } else {
                let items = range
                    .map(|i| {
                        let spec = &self.specs[i];
                        text_item(i, spec.style, &spec.text.as_ref().unwrap().content)
                    })
                    .collect::<Vec<_>>();
                inline::Paragraph::new(&items)
            }
        }))
    }

    /// Resolve the parent formatting mode within the supplied limits using pass-local measurements.
    fn solve(&mut self, style: Style, limits: Limits, cache: &mut tracks::Measurements) -> Node {
        let limits = if tracks::minimum() && style.tag == Tag::Div {
            Limits::with_compression(
                Size::new(0.0, limits.min().height),
                Size::new(f32::INFINITY, limits.max().height),
                Size::new(true, limits.compression().height),
            )
        } else {
            limits
        };
        let size = limits.max();
        let axis = |max: f32, min: f32, stretch: bool| {
            (max.is_finite() && (max == min || stretch)).then_some(max)
        };
        let width = axis(
            size.width,
            limits.min().width,
            (style.width.is_fill() || !inline_level(style) && style.tag != Tag::Button)
                && !limits.compression().width
                && !style.scroll_x(),
        );
        let height = axis(
            size.height,
            limits.min().height,
            (style.absolute || style.height.is_fill())
                && !limits.compression().height
                && !style.scroll_y(),
        );
        let (node, lines) = if matches!(
            style.display,
            Display::Flex | Display::InlineFlex | Display::Grid
        ) {
            tracks::layout(self, style, limits, width, height, cache)
        } else {
            self.block(style, limits, width, height)
        };
        LINES.set(lines);
        node
    }

    /// Invoke the leaf layout callback with its matching widget state.
    fn child(&mut self, index: usize, limits: &Limits) -> Node {
        let spec = &self.specs[index];
        // A native fill surface has no intrinsic dimensions. Giving it an
        // unbounded probe would build a second, transient view and disturb
        // retained focus, scroll and disclosure state.
        if spec.native
            && spec.style.width.is_fill()
            && spec.style.height.is_fill()
            && tracks::measuring()
        {
            return Node::new(limits.min());
        }
        let max = limits.max();
        let mut compression = limits.compression();
        compression.width |= !max.width.is_finite();
        compression.height |= !max.height.is_finite();
        let available = Limits::with_compression(limits.min(), max, compression);
        (self.layout)(index, &mut self.trees[index], &available)
    }

    /// Place shaped fragments into the existing text child at its computed origin.
    fn place_text(
        &mut self,
        index: usize,
        paragraph: &inline::Paragraph,
        fragments: &[inline::Fragment],
        origin: Point,
        size: Size,
    ) -> Node {
        if tracks::measuring() {
            return Node::new(size);
        }
        let node = self.child(index, &Limits::new(size, size));
        inline::place(
            &mut self.trees[index],
            self.renderer,
            paragraph,
            fragments,
            origin,
            self.specs[index].style,
        );
        node
    }

    /// Measure one child and return its layout node and reported baselines.
    fn item(&mut self, index: usize, limits: Limits) -> (Node, Baselines) {
        let specs = self.specs;
        let spec = &specs[index];
        let s = spec.style;
        if let Some(p) = self.paragraph(index..index + 1) {
            let width = p.max_width.min(limits.max().width).max(limits.min().width);
            let lines = p.layout(width, metrics(s), s.alignment());
            let size = Size::new(
                width,
                lines.height.clamp(limits.min().height, limits.max().height),
            );
            let node = self.place_text(index, p, &lines.fragments, Point::ORIGIN, size);
            return (
                node,
                Baselines {
                    first: lines.first_baseline,
                    last: lines.last_baseline,
                },
            );
        }
        if !spec.native && !s.stack && matches!(s.tag, Tag::Button | Tag::Div) {
            return super::local::scoped(&LINES, Baselines::NONE, || {
                let node = self.child(index, &limits);
                let mut lines = Baselines::NONE;
                include_lines(&mut lines, s.insets().top, LINES.get());
                (node, lines)
            });
        }
        (self.child(index, &limits), Baselines::NONE)
    }

    /// Resolve the measured node and baseline for an indivisible inline child.
    fn atomic(&mut self, index: usize, limits: Limits) -> (Node, f32) {
        let s = self.specs[index].style;
        let (node, lines) = self.item(index, limits);
        let height = node.size().height;
        let y = if s.display == Display::InlineFlex {
            lines.first
        } else {
            lines.last
        };
        let y = y.unwrap_or_else(|| match s.tag {
            Tag::Button => height - s.insets().bottom,
            _ => baseline(s, height),
        });
        (node, y)
    }

    /// Shape and measure a consecutive inline sequence including embedded controls.
    fn run(
        &mut self,
        parent: Style,
        range: Range<usize>,
        width: Option<f32>,
        height: Option<f32>,
        limits: Limits,
        top: f32,
        nodes: &mut [Node],
    ) -> (Size, Baselines) {
        let specs = self.specs;
        let available = width.unwrap_or_else(|| {
            if tracks::minimum() {
                0.0
            } else {
                limits.max().width
            }
        });
        let mut items = Vec::new();
        let single = (range.len() == 1)
            .then(|| &specs[range.start])
            .filter(|spec| {
                spec.style.display == Display::Inline
                    && spec.style.margin[1] == 0.0
                    && spec.style.margin[3] == 0.0
            })
            .and_then(|_| self.paragraph(range.clone()));
        if single.is_none() {
            items.reserve(range.len());
            for i in range.clone() {
                let spec = &specs[i];
                let mut s = spec.style.in_parent(width, height);
                if let Some(text) = &spec.text {
                    // An inter-element line ending belongs to the parent's
                    // text flow. Give it a shaping slot outside the child
                    // range so it contributes no widget, margin or hit area.
                    if spec.preceded_by_space && i > range.start && specs[i - 1].text.is_some() {
                        items.push(text_item(specs.len(), parent, " "));
                    }
                    if s.display == Display::Inline && !s.ellipsis && !s.selectable {
                        items.push(text_item(i, s, &text.content));
                        continue;
                    }
                }
                let [mt, mr, mb, ml] = s.margin;
                // Resolve a full axis against the containing content box before
                // margins, insets or constraints. An indefinite axis stays auto.
                if !spec.native {
                    for (length, basis) in [(&mut s.width, width), (&mut s.height, height)] {
                        if length.is_fill() {
                            *length = basis.map_or(Length::Fit, Length::Fixed);
                        }
                    }
                    if s.tag == Tag::Progress {
                        s = s.progress_dimensions();
                    }
                }
                let max = if matches!(s.width, Length::Fixed(_)) {
                    f32::INFINITY
                } else {
                    (available - ml - mr).max(0.0)
                };
                let bounds = Limits::new(Size::ZERO, Size::new(max, f32::INFINITY))
                    .width(s.outer_width())
                    .height(s.outer_height());
                let (node, baseline) = self.atomic(i, bounds);
                let size = node.size();
                nodes[i] = node;
                items.push(inline::Item {
                    index: i,
                    nowrap: parent.nowrap,
                    content: inline::Content::Atomic {
                        width: ml + size.width + mr,
                        height: mt + size.height + mb,
                        baseline: mt
                            + if s.tag == Tag::Progress {
                                size.height + mb - typography::app_px(s.font_size * 0.2)
                            } else {
                                baseline
                            },
                    },
                });
            }
        }
        let multi;
        let paragraph = match single {
            Some(p) => p,
            None => {
                multi = inline::Paragraph::with_margins(&items, |i| {
                    let Some(spec) = specs.get(i) else {
                        return [0.; 2];
                    };
                    let [_, right, _, left] = spec.style.margin;
                    [left, right]
                });
                &multi
            }
        };
        let used = width.unwrap_or_else(|| {
            paragraph
                .max_width
                .min(available)
                .max(paragraph.min_width)
                .max(limits.min().width)
        });
        let lines = paragraph.layout(used, metrics(parent), parent.alignment());
        self.place_run(range, paragraph, &lines, Point::new(0.0, top), nodes);
        (
            Size::new(used, lines.height),
            Baselines {
                first: lines.first_baseline,
                last: lines.last_baseline,
            },
        )
    }

    /// Apply resolved run positions to child nodes without reordering the tree.
    fn place_run(
        &mut self,
        range: Range<usize>,
        paragraph: &inline::Paragraph,
        lines: &inline::Layout,
        offset: Point,
        nodes: &mut [Node],
    ) {
        if tracks::measuring() {
            return;
        }
        // Bidi moves fragments visually, but the source ordering (including
        // slots with no visible bytes) is also the keyed Iced child ordering.
        let count = self.specs.len();
        let mut groups = lines
            .fragments
            .chunk_by(|a, b| a.index == b.index)
            .filter(|parts| parts[0].index < count)
            .peekable();
        for index in range {
            let spec = &self.specs[index];
            let s = spec.style;
            let Some(group) = groups.next_if(|parts| parts[0].index == index) else {
                nodes[index] = self.place_text(index, paragraph, &[], Point::ORIGIN, Size::ZERO);
                continue;
            };
            let first = &group[0];
            if !first.text.is_empty() {
                let mut origin = Point::new(first.x, first.y);
                let mut right: f32 = 0.0;
                let mut bottom: f32 = 0.0;
                for part in group {
                    origin.x = origin.x.min(part.x);
                    origin.y = origin.y.min(part.y);
                    right = right.max(part.x + part.width);
                    bottom = bottom.max(part.y + part.height);
                }
                let (above, below) = typography::inline_edges(
                    s.font().unwrap_or(iced_fluent_theme::font::REGULAR),
                    s.font_size,
                    s.line_height,
                );
                origin.y += above;
                bottom -= below;
                let extent = Size::new(right - origin.x, bottom - origin.y);
                nodes[index] = self
                    .place_text(index, paragraph, group, origin, extent)
                    .move_to((offset.x + origin.x, offset.y + origin.y));
            } else {
                nodes[index].move_to_mut((
                    offset.x + first.x + s.margin[3],
                    offset.y + first.y + s.margin[0],
                ));
            }
        }
    }

    /// Arrange block children and intervening inline runs in the parent formatting context.
    fn block(
        &mut self,
        s: Style,
        limits: Limits,
        width: Option<f32>,
        height: Option<f32>,
    ) -> (Node, Baselines) {
        let mut nodes = vec![Node::default(); self.specs.len()];
        let mut lines = Baselines::NONE;
        let mut size = Size::ZERO;
        let mut margin = 0.0_f32;
        let mut i = 0;
        while i < nodes.len() {
            let item = &self.specs[i];
            let child = item.style.in_parent(width, height);
            if child.display == Display::None {
                i += 1;
                continue;
            }
            if inline_level(child) {
                let start = i;
                while i < nodes.len() && inline_level(self.specs[i].style) {
                    i += 1;
                }
                let top = size.height + margin;
                let (run, child_lines) =
                    self.run(s, start..i, width, height, limits, top, &mut nodes);
                if run.height > 0.0 {
                    include_lines(&mut lines, top, child_lines);
                    size.height += run.height + margin;
                    size.width = size.width.max(run.width);
                    margin = 0.0;
                }
                continue;
            }
            let [mt, right, mb, left] = child.margin;
            let (ml, mr) = (left.max(0.), right.max(0.));
            let available = (width.unwrap_or(limits.max().width) - ml - mr).max(0.0);
            let mut max = Size::new(
                if matches!(child.width, Length::Fixed(_)) {
                    f32::INFINITY
                } else {
                    available
                },
                if child.height.is_fill() || item.native {
                    height.unwrap_or(limits.max().height)
                } else {
                    f32::INFINITY
                },
            );
            let mut preferred = child.outer_width();
            let mut vertical = child.outer_height();
            if !item.native {
                // Auto consumes the remaining width. A percentage instead
                // resolves against the containing content box, before margins.
                if let Some(width) = width
                    && !matches!(child.width, Length::Fixed(_))
                {
                    let used = if child.width.is_fill() {
                        child.outer(
                            Length::Fixed(width),
                            child.min_width,
                            child.max_width,
                            child.insets().x(),
                        )
                    } else {
                        let edges = if child.border_box {
                            0.0
                        } else {
                            child.insets().x()
                        };
                        child.outer(
                            Length::Fixed((available - edges).max(0.0)),
                            child.min_width,
                            child.max_width,
                            child.insets().x(),
                        )
                    };
                    max.width = f32::INFINITY;
                    preferred = used;
                }
                if let Some(height) = height
                    && child.height.is_fill()
                {
                    max.height = f32::INFINITY;
                    vertical = child.outer(
                        Length::Fixed(height),
                        child.min_height,
                        child.max_height,
                        child.insets().y(),
                    );
                }
            } else if child.width.is_fill() && width.is_some() {
                preferred = Length::Fixed(available);
            }
            let bounds = Limits::new(Size::ZERO, max)
                .width(preferred)
                .height(vertical);
            size.height += margin.max(mt);
            let (node, child_lines) = self.item(i, bounds);
            include_lines(&mut lines, size.height, child_lines);
            let x = if left == Style::DEFAULT_MARGIN && width.is_some() {
                let free = (available - node.size().width).max(0.);
                if right == Style::DEFAULT_MARGIN {
                    typography::app_px(free * 0.5)
                } else {
                    free
                }
            } else {
                ml
            };
            let node = node.move_to((x, size.height));
            size.width = size.width.max(ml + node.size().width + mr);
            size.height += node.size().height;
            nodes[i] = node;
            margin = mb;
            i += 1;
        }
        size.height += margin;
        tracks::min_content(size.width);
        let extent = Size::new(
            width.unwrap_or(size.width.clamp(limits.min().width, limits.max().width)),
            height.unwrap_or(size.height.clamp(limits.min().height, limits.max().height)),
        );
        if s.tag == Tag::Button && extent.height > size.height {
            let dy = (extent.height - size.height) / 2.0;
            lines.first = lines.first.map(|line| line + dy);
            lines.last = lines.last.map(|line| line + dy);
            for node in &mut nodes {
                node.translate_mut(iced::Vector::new(0.0, dy));
            }
        }
        (Node::with_children(extent, nodes), lines)
    }
}
