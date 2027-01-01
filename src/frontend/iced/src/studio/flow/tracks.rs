//! Use the flex and grid algorithms on a single formatting context at a
//! time. Children remain Iced widgets. Fractional positions survive until
//! the renderer snaps device pixels.
use super::{Context, Spec, baseline, metrics};
use crate::studio::style::{Display, Style, Tag};
use iced::advanced::layout::{Limits, Node};
use iced::time::Instant;
use iced::{Length, Size};
use std::cell::Cell;
use std::ops::Range;
use taffy::style_helpers::{auto, fr, length, minmax, percent};
use taffy::{
    self as css, AlignItems, AvailableSpace, JustifyContent, LayoutInput, LayoutOutput, NodeId,
};

// Iced's limits only carry dimensions. Keep the intrinsic question scoped
// to the current measurement, restoring it across nested formatting contexts.
/// Measurement mode used to request intrinsic size or baseline information from a child.
#[derive(Clone, Copy)]
enum Probe {
    /// Perform ordinary layout without an intrinsic measurement override.
    None,
    /// Measure the preferred size without forcing a minimum contribution.
    Preferred,
    /// Measure the smallest content contribution before applying specified width.
    Minimum(
        /// Optional width reported by the inner formatting context.
        Option<f32>,
    ),
    /// Request the line position used to align neighboring controls.
    Baseline,
}

thread_local! {
    //// Thread-local intrinsic sizing request scoped to the current measurement.
    static PROBE: Cell<Probe> = const { Cell::new(Probe::None) };
    //// Layout generation and timestamp shared by nested track measurements.
    static PASS: Cell<Option<(u64, Instant)>> = const { Cell::new(None) };
    //// Sequence used to distinguish independent outer layout passes.
    static NEXT: Cell<u64> = const { Cell::new(0) };
}

/// Return one stable timestamp for measuring and placing nested disclosures within a pass. This
/// keeps reported height consistent with the placed children across repeated probes.
pub(crate) fn layout_instant() -> Instant {
    PASS.get().map_or_else(Instant::now, |(_, time)| time)
}

/// Check whether the current invocation is measuring intrinsic properties.
pub(crate) fn measuring() -> bool {
    !matches!(PROBE.get(), Probe::None)
}

/// Test for a minimum content measurement specifically.
pub(super) fn minimum() -> bool {
    matches!(PROBE.get(), Probe::Minimum(_))
}

// An Iced container reports its specified width even on an intrinsic probe.
// Keep the inner contribution available until the solver applies the CSS
// automatic minimum and the preferred-size cap.
/// Record the inner width before applying the container's preferred size and automatic minimum.
pub(super) fn min_content(width: f32) {
    if minimum() {
        PROBE.set(Probe::Minimum(Some(width)));
    }
}

/// Grid and flex probe min-content, max-content and final dimensions. Nested
/// probes often ask the same question. The closure owns one immutable list of
/// child styles. Only sizes can be reused, and only within one layout pass.
#[derive(Default)]
pub(super) struct Measurements {
    /// Generation for which the cached child sizes are valid.
    pass: Option<u64>,
    /// Solver children and measurements corresponding to the current formatting context.
    children: Vec<Child>,
}

impl Measurements {
    /// Share a generation across nested solves and clear measurements when the outer pass changes.
    pub(super) fn layout(&mut self, solve: impl FnOnce(&mut Self) -> Node) -> Node {
        if let Some((pass, _)) = PASS.get() {
            if self.pass != Some(pass) {
                self.pass = Some(pass);
                for child in &mut self.children {
                    child.sizes.clear();
                }
            }
            solve(self)
        } else {
            let pass = NEXT.get().wrapping_add(1);
            NEXT.set(pass);
            crate::studio::local::scoped(&PASS, Some((pass, Instant::now())), || self.layout(solve))
        }
    }
}

/// Layout solver entry for one item or a group of adjacent anonymous text leaves.
struct Child {
    /// Half-open range of original children represented by this entry.
    sources: Range<usize>,
    /// Computed CSS inputs supplied to the track solver.
    style: css::Style,
    /// Unrounded position and size produced for final placement.
    layout: css::Layout,
    /// Cached measurements keyed by constraints and minimum-content mode.
    sizes: Vec<(Limits, bool, Size)>,
}

/// Partial tree adapter exposing authored children to grid and flex layout.
struct Tracks<'c, 'b, 'a> {
    /// Borrowed Iced measurements and leaf layout callbacks.
    context: &'c mut Context<'b, 'a>,
    /// Computed style of the formatting container.
    root: css::Style,
    /// Mutable track entries receiving the solver's results.
    children: &'c mut [Child],
    /// Whether the parent is an inline flex container requiring a baseline.
    inline: bool,
}

/// Convert a finite nonnegative length to a fixed CSS value, otherwise select auto.
fn bound(value: f32) -> css::LengthPercentageAuto {
    if value.is_finite() && value >= 0.0 {
        length(value)
    } else {
        auto()
    }
}

/// Map fixed, filling and intrinsic Iced lengths to their CSS equivalents.
fn dimension(value: Length) -> css::Dimension {
    match value {
        Length::Fixed(px) => length(px),
        _ if value.is_fill() => percent(1.0),
        _ => auto(),
    }
}

/// Resolve the sizing and alignment inputs of a track child or anonymous text group.
fn item(specs: &[Spec<'_>], row: bool) -> css::Style {
    let spec = &specs[0];
    let s = spec.style;
    if s.display == Display::None
        || s.tag == Tag::Text
            && specs.iter().all(|spec| {
                spec.text
                    .as_ref()
                    .is_some_and(|t| t.content.bytes().all(super::inline::space))
            })
    {
        // Formatting whitespace makes no anonymous flex or grid item. The
        // original slot stays in place for keyed reconciliation.
        return css::Style {
            display: css::Display::None,
            ..css::Style::default()
        };
    }
    let [top, right, bottom, left] = s.margin.map(bound);
    let inset = s.insets();
    let mut result = css::Style {
        box_sizing: if s.border_box {
            css::BoxSizing::BorderBox
        } else {
            css::BoxSizing::ContentBox
        },
        // The track solver needs the padding floor and inner base size for
        // shrink, not just the item's precomputed outer width.
        padding: css::Rect {
            top: length(inset.top),
            right: length(inset.right),
            bottom: length(inset.bottom),
            left: length(inset.left),
        },
        size: css::Size {
            width: if s.width_fraction > 0.0 {
                percent(s.width_fraction)
            } else {
                dimension(s.width)
            },
            height: if s.height_fraction > 0.0 {
                percent(s.height_fraction)
            } else {
                dimension(s.height)
            },
        },
        min_size: css::Size {
            width: bound(s.min_width),
            height: bound(s.min_height),
        },
        max_size: css::Size {
            width: bound(s.max_width),
            height: bound(s.max_height),
        },
        overflow: s.track_overflow(),
        margin: css::Rect {
            top,
            right,
            bottom,
            left,
        },
        flex_grow: s.grow,
        flex_shrink: s.shrink,
        flex_basis: dimension(s.basis),
        ..css::Style::default()
    };
    // A native slot uses Iced's fill factor to share available space.
    // An authored percentage instead has a preferred size on that axis.
    if spec.native {
        let main = if row { s.width } else { s.height };
        if s.width.is_fill() {
            result.min_size.width = length(0.0);
        }
        if s.height.is_fill() {
            result.min_size.height = length(0.0);
        }
        if main.is_fill() {
            result.flex_grow = main.fill_factor() as f32;
            result.flex_basis = length(0.0);
        }
    }
    result
}

/// Translate authored container properties and available limits into solver constraints.
fn container(s: Style, limits: Limits) -> css::Style {
    let grid = s.display == Display::Grid;
    let mut style = css::Style {
        display: if grid {
            css::Display::Grid
        } else {
            css::Display::Flex
        },
        flex_direction: if s.horizontal {
            css::FlexDirection::Row
        } else {
            css::FlexDirection::Column
        },
        flex_wrap: if s.wrap {
            css::FlexWrap::Wrap
        } else {
            css::FlexWrap::NoWrap
        },
        gap: css::Size {
            width: length(s.column_gap.unwrap_or(s.gap)),
            height: length(s.row_gap.unwrap_or(s.gap)),
        },
        align_items: if s.align_center {
            AlignItems::CENTER
        } else if s.align_end {
            AlignItems::END
        } else if s.baseline {
            AlignItems::BASELINE
        } else if s.stretch {
            AlignItems::STRETCH
        } else {
            AlignItems::START
        },
        justify_content: if s.justify_center {
            JustifyContent::CENTER
        } else if s.justify_end {
            JustifyContent::END
        } else if s.space_between {
            JustifyContent::SPACE_BETWEEN
        } else {
            JustifyContent::NORMAL
        },
        min_size: css::Size {
            width: length(limits.min().width),
            height: length(limits.min().height),
        },
        max_size: css::Size {
            width: bound(limits.max().width),
            height: bound(limits.max().height),
        },
        ..css::Style::default()
    };
    if grid {
        // A min-content query has no assigned width yet. Using its unbounded
        // limit to enable a wider track list would prevent the grid shrinking
        // below the combined minimum of those tracks.
        let width = limits.max().width;
        style.grid_template_columns = if s.auto_fill > 0.0 {
            // Iced assigns the available inner width before Taffy sizes the
            // tracks. Count complete minima including the intervening gaps.
            let gap = s.column_gap.unwrap_or(s.gap);
            let count = if width.is_finite() {
                (((width + gap) / (s.auto_fill + gap)).floor() as usize).clamp(1, 32)
            } else {
                1
            };
            vec![minmax(length(s.auto_fill), fr(1.0)); count]
        } else {
            let cols = if width < s.breakpoint
                || (s.breakpoint > 0.0 && minimum() && !width.is_finite())
            {
                1
            } else {
                s.columns.max(1)
            };
            vec![fr(1.0); cols]
        };
        if let Some(zero_minimum) = s.equal_rows {
            style.grid_auto_rows = vec![if zero_minimum {
                css::style_helpers::flex(1.0)
            } else {
                fr(1.0)
            }];
        }
    }
    style
}

impl css::TraversePartialTree for Tracks<'_, '_, '_> {
    /// Iterator over the direct child indices represented as solver node IDs.
    type ChildIter<'a>
        = std::iter::Map<std::ops::Range<usize>, fn(usize) -> NodeId>
    where
        Self: 'a;
    /// Enumerate the flat child entries in document order.
    fn child_ids(&self, _: NodeId) -> Self::ChildIter<'_> {
        (0..self.children.len()).map(NodeId::from)
    }
    /// Report the number of solver children after text grouping.
    fn child_count(&self, _: NodeId) -> usize {
        self.children.len()
    }
    /// Convert a child position into its matching solver ID.
    fn get_child_id(&self, _: NodeId, index: usize) -> NodeId {
        index.into()
    }
}

impl Context<'_, '_> {
    /// Measure a source range with known dimensions and available space, reusing equivalent probes.
    fn measure(
        &mut self,
        sources: Range<usize>,
        cache: &mut Vec<(Limits, bool, Size)>,
        known: css::Size<Option<f32>>,
        space: css::Size<AvailableSpace>,
    ) -> css::Size<f32> {
        let i = sources.start;
        let spec = &self.specs[i];
        let s = spec.style;
        // Taffy supplies a border-box constraint but an inner available
        // space. Iced widgets receive and return border boxes.
        let inset = s.insets();
        let available = |value| match value {
            AvailableSpace::Definite(px) => px.max(0.0),
            AvailableSpace::MinContent => 0.0,
            AvailableSpace::MaxContent => f32::INFINITY,
        };
        let width = known
            .width
            .unwrap_or_else(|| available(space.width) + inset.x());
        if let Some(paragraph) = self.paragraph(sources) {
            let width = known
                .width
                .unwrap_or_else(|| width.clamp(paragraph.min_width, paragraph.max_width));
            let height = known
                .height
                .unwrap_or_else(|| paragraph.layout(width, metrics(s), iced::Left).height);
            return css::Size { width, height };
        }
        let min = Size::new(known.width.unwrap_or(0.0), known.height.unwrap_or(0.0));
        // A zero-wide limit clips every nested block to zero. Ask for
        // its narrowest line without constraining that line's outer box.
        let minimum =
            !spec.native && known.width.is_none() && space.width == AvailableSpace::MinContent;
        let max = Size::new(
            if minimum { f32::INFINITY } else { width },
            known.height.unwrap_or(f32::INFINITY),
        );
        let limits = Limits::with_compression(
            min,
            max,
            Size::new(known.width.is_none(), known.height.is_none()),
        );
        let size = if let Some((_, _, value)) = cache
            .iter()
            .find(|(key, min, _)| limits == *key && minimum == *min)
        {
            *value
        } else {
            let probe = if minimum {
                Probe::Minimum(None)
            } else {
                Probe::Preferred
            };
            let size = crate::studio::local::scoped(&PROBE, probe, || {
                let mut size = self.child(i, &limits).size();
                if s.tag == Tag::Div
                    && !s.stack
                    && !s.scroll_x()
                    && !s.scroll_y()
                    && let Probe::Minimum(Some(inner)) = PROBE.get()
                {
                    size.width = inner + inset.x();
                }
                size
            });
            cache.push((limits, minimum, size));
            size
        };
        css::Size {
            width: (known.width.unwrap_or(size.width) - inset.x()).max(0.0),
            height: (known.height.unwrap_or(size.height) - inset.y()).max(0.0),
        }
    }
}

impl css::LayoutPartialTree for Tracks<'_, '_, '_> {
    /// Borrowed style type exposing the container's core properties.
    type CoreContainerStyle<'s>
        = &'s css::Style
    where
        Self: 's;
    /// String storage for named CSS identifiers used by the solver.
    type CustomIdent = String;
    /// Borrow the root formatting style for core layout queries.
    fn get_core_container_style(&self, _: NodeId) -> &css::Style {
        &self.root
    }
    /// Retain the unrounded solver output for the identified child.
    fn set_unrounded_layout(&mut self, id: NodeId, output: &css::Layout) {
        self.children[usize::from(id)].layout = *output;
    }
    /// Calculate one leaf's contribution, handling hidden layout and optional baseline probes.
    fn compute_child_layout(&mut self, id: NodeId, input: LayoutInput) -> LayoutOutput {
        if input.run_mode == css::RunMode::PerformHiddenLayout {
            return LayoutOutput::HIDDEN;
        }
        let child = &mut self.children[usize::from(id)];
        let i = child.sources.start;
        let definite = input.known_dimensions.both_axis_defined();
        let mut out = css::compute_leaf_layout(
            input,
            &child.style,
            |_, _| 0.0,
            |known, space| {
                if definite {
                    // The committed Iced layout handles actual overflow.
                    css::Size::ZERO
                } else {
                    self.context
                        .measure(child.sources.clone(), &mut child.sizes, known, space)
                }
            },
        );
        if self.root.align_items == AlignItems::BASELINE
            || self.inline
            || matches!(PROBE.get(), Probe::Baseline)
        {
            let spec = &self.context.specs[i];
            let s = spec.style;
            let first = if matches!(s.tag, Tag::Div | Tag::Button)
                && !spec.native
                && input.run_mode == css::RunMode::PerformLayout
            {
                let size = Size::new(out.size.width, out.size.height);
                crate::studio::local::scoped(&PROBE, Probe::Baseline, || {
                    self.context.item(i, Limits::new(size, size)).1.first
                })
            } else {
                None
            };
            out.baselines.first = Some(first.unwrap_or_else(|| baseline(s, out.size.height)));
        }
        out
    }
}

impl css::LayoutFlexboxContainer for Tracks<'_, '_, '_> {
    /// Borrowed style representation for flex container properties.
    type FlexboxContainerStyle<'s>
        = &'s css::Style
    where
        Self: 's;
    /// Borrowed style representation for flex child properties.
    type FlexboxItemStyle<'s>
        = &'s css::Style
    where
        Self: 's;
    /// Provide the root style to the flexbox algorithm.
    fn get_flexbox_container_style(&self, _: NodeId) -> &css::Style {
        &self.root
    }
    /// Provide the indexed child's computed flex sizing and alignment.
    fn get_flexbox_child_style(&self, id: NodeId) -> &css::Style {
        &self.children[usize::from(id)].style
    }
}

impl css::LayoutGridContainer for Tracks<'_, '_, '_> {
    /// Borrowed representation of the grid container's style.
    type GridContainerStyle<'s>
        = &'s css::Style
    where
        Self: 's;
    /// Borrowed representation of a grid item's positioning rules.
    type GridItemStyle<'s>
        = &'s css::Style
    where
        Self: 's;
    /// Expose the root track and gap definitions to grid layout.
    fn get_grid_container_style(&self, _: NodeId) -> &css::Style {
        &self.root
    }
    /// Expose the indexed grid child's computed placement and sizing.
    fn get_grid_child_style(&self, id: NodeId) -> &css::Style {
        &self.children[usize::from(id)].style
    }
}

/// Solve flex or grid tracks and place the original Iced children using cached intrinsic
/// measurements.
pub(super) fn layout(
    context: &mut Context<'_, '_>,
    s: Style,
    limits: Limits,
    width: Option<f32>,
    height: Option<f32>,
    cache: &mut Measurements,
) -> (Node, css::Baselines) {
    if cache.children.is_empty() {
        // After slots and conditionals expand, a contiguous text run has
        // one track. Keep the source range for keyed state and placement.
        let mut start = 0;
        cache.children = context
            .specs
            .chunk_by(|a, b| a.anonymous() && b.anonymous())
            .map(|specs| {
                let sources = start..start + specs.len();
                start = sources.end;
                Child {
                    sources,
                    style: item(specs, s.horizontal),
                    layout: css::Layout::new(),
                    sizes: Vec::new(),
                }
            })
            .collect();
    }
    let mut tracks = Tracks {
        context,
        root: container(s, limits),
        children: &mut cache.children,
        inline: s.display == Display::InlineFlex,
    };
    let available = |value: f32| {
        if value.is_finite() {
            AvailableSpace::Definite(value)
        } else {
            AvailableSpace::MaxContent
        }
    };
    let input = LayoutInput {
        // Only actual placement and baseline queries need child positions.
        run_mode: match PROBE.get() {
            Probe::Preferred | Probe::Minimum(_) => css::RunMode::ComputeSize,
            Probe::None | Probe::Baseline => css::RunMode::PerformLayout,
        },
        known_dimensions: css::Size { width, height },
        available_space: css::Size {
            width: if width.is_none() && minimum() {
                AvailableSpace::MinContent
            } else {
                available(limits.max().width)
            },
            height: available(limits.max().height),
        },
        ..LayoutInput::HIDDEN
    };
    let id = NodeId::from(usize::MAX);
    let result = if s.display == Display::Grid {
        css::compute_grid_layout(&mut tracks, id, input)
    } else {
        css::compute_flexbox_layout(&mut tracks, id, input)
    };
    let size = Size::new(result.size.width, result.size.height);
    if measuring() {
        min_content(size.width);
        return (Node::new(size), result.baselines);
    }
    let Tracks {
        context, children, ..
    } = tracks;
    let mut nodes = vec![Node::default(); context.specs.len()];
    for child in children {
        let i = child.sources.start;
        let layout = &child.layout;
        let size = Size::new(layout.size.width, layout.size.height);
        let spec = &context.specs[i];
        if spec.anonymous()
            && let Some(paragraph) = context.paragraph(child.sources.clone())
        {
            let lines = paragraph.layout(size.width, metrics(spec.style), spec.style.alignment());
            context.place_run(
                child.sources.clone(),
                paragraph,
                &lines,
                iced::Point::new(layout.location.x, layout.location.y),
                &mut nodes,
            );
            continue;
        }
        let (mut node, _) = context.item(i, Limits::new(size, size));
        node.move_to_mut((layout.location.x, layout.location.y));
        if context.specs[i].native && node.size() != size {
            let alignment = if s.align_center {
                iced::Alignment::Center
            } else if s.align_end {
                iced::Alignment::End
            } else {
                iced::Alignment::Start
            };
            let start = iced::Alignment::Start;
            if s.horizontal {
                node.align_mut(start, alignment, size);
            } else {
                node.align_mut(alignment, start, size);
            }
        }
        nodes[i] = node;
    }
    (Node::with_children(size, nodes), result.baselines)
}
