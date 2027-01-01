//! Observe all mounted chart tiles and page controls in one Iced layout traversal.
use crate::view::metrics::{Chart, ChartPage};
use iced::Rectangle;
use iced::advanced::widget::{Id, Operation, operation::Outcome};

/// Expected five-chart reading order before editing dashboard visibility.
const DEFAULTS: &[Chart] = &[
    Chart::Loss,
    Chart::LearningRate,
    Chart::Ap,
    Chart::AverageRecall,
    Chart::Confidence,
];
/// Throughput and GPU charts checked individually after enabling performance metrics.
pub(super) const PERFORMANCE: [Chart; 2] = [Chart::Throughput, Chart::Gpu];
/// Expected order with errors, area and both performance charts enabled.
const ALL: &[Chart] = &[
    Chart::Loss,
    Chart::LearningRate,
    Chart::Errors,
    Chart::Ap,
    Chart::AverageRecall,
    Chart::Confidence,
    Chart::Area,
    PERFORMANCE[0],
    PERFORMANCE[1],
];

/// Keep a fully visible dot or stroke midpoint per series, preferring
/// the largest clearance from the plot edge. The read canvas must contain
/// both curve ink at one of these locations and unpainted plot background.
#[derive(Default)]
pub(super) struct Curve {
    /// Store scaled plot dimensions, padding and surface RGB followed by series positions, radii
    /// and RGB.
    pub(super) samples: Vec<[f64; 6]>,
}

impl Curve {
    /// Capture visible ink candidates with greatest edge clearance for each series and the plot
    /// background.
    pub(super) fn capture(&mut self, plot: &iced_plot::PlotWidget, scale: f32) {
        use crate::studio::layout::{ColorToken, active_color};
        self.samples.clear();
        let Some(bounds) = plot.view_bounds() else {
            return;
        };
        let bg = active_color(ColorToken::PlotSurface);
        self.samples.push(
            [
                bounds.width * scale,
                bounds.height * scale,
                iced_plot::PlotWidget::CONTENT_PADDING * scale,
                bg.r,
                bg.g,
                bg.b,
            ]
            .map(f64::from),
        );
        let mut prior = None;
        let mut margin = 0.0;
        plot.visit_ink(|id, [x, y], color, radius| {
            let edge = x.min(y).min(bounds.width - x).min(bounds.height - y) - radius;
            if edge < 0.0 || !edge.is_finite() || radius <= 0.0 {
                return;
            }
            let sample = [
                x * scale,
                y * scale,
                radius * scale,
                color.r,
                color.g,
                color.b,
            ]
            .map(f64::from);
            if prior != Some(id) {
                self.samples.push(sample);
                prior = Some(id);
            } else if edge > margin {
                *self.samples.last_mut().unwrap() = sample;
            } else {
                return;
            }
            margin = edge;
        });
    }
}

/// Choose the independent expected chart order for a dashboard configuration.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(in crate::integration_control) enum Selection {
    /// Check the initial training metric selection.
    Defaults,
    /// Require the complete selection after enabling additional groups.
    All,
    /// Expect only the enlarged loss chart.
    Expanded,
}
impl Selection {
    /// Return the ordered chart identities required by this configuration.
    pub(super) fn expected(self) -> &'static [Chart] {
        match self {
            Self::Defaults => DEFAULTS,
            Self::All => ALL,
            Self::Expanded => &[Chart::Loss],
        }
    }
}

/// Compare all mounted tiles and page controls from one layout traversal.
#[derive(Debug, Clone)]
pub struct Observation {
    /// Use the prepared page as the reference for membership, track sizes and gaps.
    prepared: ChartPage,
    /// Measured outer rectangle containing the rendered chart grid.
    pub(super) plot: Rectangle,
    /// Capture named tile bounds for sorting into reading order.
    pub(super) tiles: Vec<(String, Rectangle)>,
    /// Collect numeric page controls in traversal order.
    pub(super) pages: Vec<usize>,
}
impl Operation<Observation> for Observation {
    /// Visit every descendant to capture all cells without changing scroll position.
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation<Observation>)) {
        visit(self);
    }
    /// Recognize the plot container, chart tile identities and numeric page targets.
    fn container(&mut self, id: Option<&Id>, bounds: Rectangle) {
        let Some(id) = id else { return };
        let id = id.to_string();
        if id == "train.metrics.plot" {
            self.plot = bounds;
        } else if id.starts_with("train.metrics.chart.") {
            self.tiles.push((id, bounds));
        } else if let Some(page) = id.strip_prefix("train.metrics.page.") {
            if let Ok(index) = page.parse() {
                self.pages.push(index);
            }
        }
    }
    /// Return a copy of the complete mounted grid observation.
    fn finish(&self) -> Outcome<Observation> {
        Outcome::Some(self.clone())
    }
}
impl Observation {
    /// Associate an empty measurement pass with the prepared chart page.
    pub(super) fn new(prepared: ChartPage) -> Self {
        Self {
            prepared,
            plot: Rectangle::default(),
            tiles: Vec::new(),
            pages: Vec::new(),
        }
    }

    /// Group adjacent sorted tiles whose top coordinates differ by less than 0.75 logical units.
    fn rows(&self) -> impl Iterator<Item = &[(String, Rectangle)]> {
        self.tiles.chunk_by(|a, b| (a.1.y - b.1.y).abs() < 0.75)
    }

    /// Sort measured cells and reject incorrect pages, ordering, overlap or misaligned grid
    /// geometry. Resolve physical sample coordinates from this traversal before revealing controls.
    pub(super) fn check(&mut self, remaining: &[Chart], page: usize) -> Result<(), String> {
        self.tiles
            .sort_by(|(_, a), (_, b)| a.y.total_cmp(&b.y).then(a.x.total_cmp(&b.x)));
        let prepared = self.prepared;
        let kinds = Chart::ALL
            .into_iter()
            .filter(|kind| prepared.contains(*kind));
        if self.tiles.is_empty()
            || self.tiles.len() > remaining.len()
            || !kinds.eq(remaining[..self.tiles.len()].iter().copied())
            || prepared.index != page
            || !self.pages.iter().copied().eq(0..if prepared.pages > 1 {
                prepared.pages
            } else {
                0
            })
        {
            return Err(format!(
                "Mounted charts disagree with page {page}, expected {remaining:?}, found {self:?}"
            ));
        }
        for (i, (id, tile)) in self.tiles.iter().enumerate() {
            let expected = remaining[i];
            if id != &format!("train.metrics.chart.{expected:?}")
                || !super::widget_ops::contains_rectangle(self.plot, *tile)
            {
                return Err(format!(
                    "Expected {expected:?} within {:?}, found {id} at {tile:?}",
                    self.plot
                ));
            }
            if self.tiles[..i]
                .iter()
                .any(|(_, other)| tile.intersects(other))
            {
                return Err(format!("Overlapping chart tile {id} at {tile:?}"));
            }
        }
        // Discover rows from the mounted tiles and walk their physical edges,
        // independently of the prepared track widths and positions.
        let near = |a: f32, b: f32| (a - b).abs() < 0.75;
        let gap = prepared.gap;
        let mut expected = prepared.rows();
        let mut top = self.plot.y + 1.0;
        for (row, tiles) in self.rows().enumerate() {
            let first = tiles[0].1;
            if expected.next().is_none_or(|(columns, height)| {
                columns != tiles.len() || !near(height, first.height)
            }) {
                return Err(format!("Unexpected chart row {row} in {self:?}"));
            }
            let mut left = self.plot.x + 1.0;
            for (id, tile) in tiles {
                if !near(tile.x, left)
                    || !near(tile.y, top)
                    || !near(tile.width, first.width)
                    || !near(tile.height, first.height)
                {
                    return Err(format!("Misaligned chart {id} at {tile:?} in row {row}"));
                }
                left = tile.x + tile.width + gap;
            }
            if !near(left - gap, self.plot.x + self.plot.width - 1.0) {
                return Err(format!(
                    "Chart row {row} does not reach the right edge of {:?}",
                    self.plot
                ));
            }
            top = first.y + first.height + gap;
        }
        if expected.next().is_some() || !near(top - gap, self.plot.y + self.plot.height - 1.0) {
            return Err(format!(
                "Last chart row does not reach the bottom of {:?}",
                self.plot
            ));
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::WorkspaceAspectRatio as Aspect;
    use crate::view::aspect_ratio::extent_for_width;
    use crate::view::metrics::{
        Component, Message,
        tests::{DashboardInput, dashboard},
    };
    use iced::Size;
    use iced::advanced::widget::operation;

    struct ReadingGroup {
        id: String,
        bounds: Rectangle,
        cells: Vec<(String, Rectangle)>,
    }

    #[derive(Default)]
    struct Readings {
        band: Option<Rectangle>,
        groups: Vec<ReadingGroup>,
    }

    impl Operation for Readings {
        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation)) {
            visit(self);
        }
        fn container(&mut self, id: Option<&Id>, bounds: Rectangle) {
            let Some(id) = id else { return };
            let id = id.to_string();
            if id == "train.metrics.readings" {
                assert!(self.band.replace(bounds).is_none());
            } else if id.starts_with("train.metrics.readings.") {
                self.groups.push(ReadingGroup {
                    id,
                    bounds,
                    cells: Vec::new(),
                });
            }
        }
        fn text(&mut self, _: Option<&Id>, bounds: Rectangle, text: &str) {
            if let Some(group) = self.groups.last_mut() {
                group.cells.push((text.into(), bounds));
            }
        }
    }

    impl Readings {
        fn check(&self, width: f32, kinds: &[Chart], columns: usize) {
            use crate::integration_control::widget_ops::contains_rectangle;
            assert_eq!(self.groups.len(), kinds.len());
            if kinds.is_empty() {
                assert!(self.band.is_none());
                return;
            }
            let band = self.band.unwrap();
            let near = |a: f32, b: f32| (a - b).abs() < 0.75;
            assert!(near(band.center_x(), width / 2.0));
            let limit = if kinds.len() == 1 { 560.0 } else { 1504.0 };
            assert!(near(band.width, width.min(limit)));
            let pitch = (band.width + 16.0) / columns as f32;
            for (i, group) in self.groups.iter().enumerate() {
                let kind = kinds[i];
                let bounds = group.bounds;
                assert_eq!(group.id, format!("train.metrics.readings.{kind:?}"));
                assert!(contains_rectangle(band, bounds));
                assert!(near(bounds.x, band.x + pitch * (i % columns) as f32));
                assert!(near(bounds.width, pitch - 16.0));
                assert!(near(bounds.y, self.groups[i - i % columns].bounds.y));
                if i >= columns {
                    let above = self.groups[i - columns].bounds;
                    assert!(bounds.y > above.y + above.height);
                }
                let cells = &group.cells;
                assert!(cells.len() >= 9 && (cells.len() - 5).is_multiple_of(4));
                assert_eq!(cells[0].0, kind.label());
                let headings = &cells[1..5];
                assert!(
                    headings
                        .iter()
                        .map(|(s, _)| s.as_str())
                        .eq(["Series", "Epoch", "Step", "Value"])
                );
                assert!(headings.windows(2).all(|pair| {
                    let left = pair[0].1;
                    left.x + left.width < pair[1].1.x
                }));
                let rows = cells[5..].chunks_exact(4);
                if kind == Chart::Loss {
                    let series =
                        |name: &str| rows.clone().find(|row| row[0].0 == name).unwrap()[0].1;
                    let long = series("Correspondence (weighted)");
                    let line = series("Classification").height;
                    // Iced exposes the original text and the union of its line fragments.
                    if near(bounds.width, 368.0) {
                        assert!(long.height > 1.5 * line, "{width}: {long:?}");
                        assert!(long.width < headings[0].1.width);
                    } else {
                        assert!(near(long.height, line), "{width}: {long:?}");
                    }
                }
                for row in rows {
                    assert_ne!(row[0].0, kind.label());
                    let series = row[0].1;
                    assert!(near(series.x, headings[0].1.x));
                    assert!(series.width > 0.0 && series.width <= headings[0].1.width + 0.75);
                    assert!(series.x + series.width < row[1].1.x);
                    assert!(contains_rectangle(bounds, series));
                    for ((_, cell), (_, heading)) in row[1..].iter().zip(&headings[1..]) {
                        assert!(contains_rectangle(bounds, *cell));
                        assert!(near(cell.x, heading.x) && near(cell.width, heading.width));
                    }
                }
            }
        }
    }

    #[test]
    fn latest_readings_follow_the_pane_across_both_column_thresholds() {
        let mut input = DashboardInput::new();
        crate::studio::layout::activate("dock");
        for saved in [false, true] {
            let (_, mut model) = dashboard(saved);
            let workflow = &mut model.workflow;
            let record = if let Some(output) = workflow.output.saved_mut() {
                output.page.as_mut().unwrap().records.last_mut().unwrap()
            } else {
                workflow
                    .training
                    .as_mut()
                    .unwrap()
                    .metrics
                    .as_mut()
                    .unwrap()
            };
            record.progress.scalars.correspondenceweighted = Some(0.25);
            let mut component = Component::default();
            component.rebase(&model, true);
            component.update(Message::Reset);
            // A square keeps all five charts on the same page at each width.
            for (width, count, columns) in [
                (751.0, 5, 1),
                (752.0, 5, 2),
                (1135.0, 5, 2),
                (1136.0, 5, 3),
                (1760.0, 5, 3),
                (1760.0, 4, 2),
                (1760.0, 3, 3),
                (1760.0, 2, 2),
                (1760.0, 1, 1),
                (1760.0, 0, 0),
            ] {
                if count < DEFAULTS.len() {
                    component.update(Message::Visible(DEFAULTS[count], false));
                }
                let mut readings = Readings::default();
                input.redraw_grid(&mut component, Size::new(width, width), &mut readings);
                readings.check(width, &DEFAULTS[..count], columns);
            }
        }
        crate::studio::layout::activate("");
    }

    fn assert_rows(observed: &Observation, expected: &[usize]) {
        assert_eq!(
            observed.rows().map(|row| row.len()).collect::<Vec<_>>(),
            expected
        );
    }

    #[test]
    fn mounted_charts_match_the_prepared_page_at_each_layout_and_breakpoint() {
        let mut input = DashboardInput::new();
        let mut observe = |component: &mut Component, size: Size| {
            let mut observed = Observation::new(component.prepared_page());
            input.redraw_grid(component, size, &mut operation::black_box(&mut observed));
            assert_eq!(observed.plot.size(), size);
            observed
        };
        for saved in [false, true] {
            crate::studio::layout::activate("dock");
            let (mut component, _) = dashboard(saved);
            let square = Size::new(910.0, 910.0);
            let initial = observe(&mut component, square);
            assert_eq!(initial.tiles.len(), ALL.len());
            assert!(initial.pages.is_empty());
            for &aspect in crate::generated::WORKSPACE_ASPECT_RATIO_VALUES {
                let (width, height) = extent_for_width(1200.0, aspect);
                let size = Size::new(width, height);
                for &kind in ALL {
                    component.update(Message::Visible(kind, true));
                }
                observe(&mut component, size);
                let full: &[usize] = match aspect {
                    Aspect::Widescreen | Aspect::SixteenTen => &[3, 3],
                    Aspect::Standard | Aspect::Photo => &[2, 2],
                    Aspect::Square => &[2, 2, 2],
                    Aspect::Portrait => &[1, 1, 1],
                };
                let capacity = full.iter().sum::<usize>();
                for count in (1..=ALL.len()).rev() {
                    let mut observed = observe(&mut component, size);
                    observed.check(&ALL[..count], 0).unwrap();
                    assert_eq!(observed.prepared.pages, count.div_ceil(capacity));
                    let rows: &[usize] = match count {
                        1 => &[1],
                        2 => match aspect {
                            Aspect::Widescreen | Aspect::Photo | Aspect::SixteenTen => &[2],
                            _ => &[1, 1],
                        },
                        3 if aspect != Aspect::Portrait => &[1, 2],
                        4 if capacity > 4 => &[2, 2],
                        5 if aspect == Aspect::Square => &[1, 2, 2],
                        5 if capacity > 4 => &[2, 3],
                        _ => full,
                    };
                    assert_rows(&observed, rows);
                    let lead = observed.tiles[0].1.height;
                    if rows == [1, 2] || rows == [2, 3] {
                        assert!((lead - (height - 3.0) * 0.60).abs() < 0.01);
                    } else if rows == [1, 2, 2] {
                        assert!((lead - (height - 4.0) * 0.50).abs() < 0.01);
                    }
                    component.update(Message::Visible(ALL[count - 1], false));
                }
            }
            for (key, width, height, full) in [
                ("dock", 450.0, 511.875, &[1, 1, 1][..]),
                ("dock", 562.0, 500.0, &[1, 1, 1]),
                ("dock", 563.0, 500.0, &[2, 2]),
                ("dock", 843.0, 482.0625, &[2, 2]),
                ("dock", 844.0, 482.0625, &[3, 3]),
                ("dock", 857.0, 482.0625, &[3, 3]),
                ("dock", 910.0, 511.875, &[3, 3]),
                ("sheet", 910.0, 511.875, &[3, 3]),
                ("stage", 910.0, 511.875, &[3, 3]),
                ("stage", 1088.0, 612.0, &[3, 3]),
                ("sheet", 788.0, 443.25, &[3, 3]),
                ("sheet", 788.0, 388.0, &[3, 3]),
                ("sheet", 465.0, 350.0, &[2]),
                ("stage", 700.0, 332.0, &[2]),
                ("stage", 910.0, 332.0, &[3]),
                ("dock", 910.0, 700.0, &[2, 2]),
                ("dock", 330.0, 283.0, &[1, 1]),
                ("dock", 330.0, 282.0, &[1]),
            ] {
                crate::studio::layout::activate(key);
                let size = Size::new(width, height);
                component.update(Message::Reset);
                // The first redraw delivers the sensor's content size.
                observe(&mut component, size);
                for selection in [Selection::Defaults, Selection::All] {
                    if selection == Selection::All {
                        for kind in Chart::ALL {
                            component.update(Message::Visible(kind, true));
                        }
                    }
                    let full = if selection == Selection::Defaults && full == [3, 3] {
                        &[2, 2][..]
                    } else {
                        full
                    };
                    let per_page = full.iter().sum::<usize>();
                    let pages = selection.expected().chunks(per_page);
                    for (page, kinds) in pages.clone().enumerate() {
                        component.update(Message::Page(page));
                        let mut observed = observe(&mut component, size);
                        assert_eq!(observed.tiles.len(), kinds.len());
                        assert_eq!(observed.prepared.gap, 1.0);
                        assert_eq!(
                            observed.pages.len(),
                            if pages.len() > 1 { pages.len() } else { 0 }
                        );
                        observed.check(kinds, page).unwrap();
                        if kinds.len() == per_page {
                            assert_rows(&observed, full);
                        } else if kinds.len() == 3 {
                            assert_rows(&observed, &[1, 2]);
                            let share = if key == "sheet" { 0.56 } else { 0.60 };
                            let lead = ((height - 3.0) * share).min(height - 3.0 - 180.0);
                            assert!((observed.tiles[0].1.height - lead).abs() < 0.01);
                        }
                    }
                }
                for kind in Chart::ALL {
                    component.update(Message::Visible(kind, false));
                }
                let empty = observe(&mut component, size);
                assert!(empty.tiles.is_empty() && empty.pages.is_empty());
                component.update(Message::Expand(Some(Chart::Loss)));
                let mut expanded = observe(&mut component, size);
                assert!(expanded.pages.is_empty());
                expanded.check(Selection::Expanded.expected(), 0).unwrap();
                component.update(Message::Expand(None));
            }
        }
        crate::studio::layout::activate("");
    }
}
