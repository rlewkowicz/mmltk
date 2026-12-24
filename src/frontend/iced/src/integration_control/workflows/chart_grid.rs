//! Observe all mounted chart tiles and page controls in one Iced layout traversal.
use crate::view::metrics::{Chart, ChartPage};
use iced::Rectangle;
use iced::advanced::widget::{Id, Operation, operation::Outcome};

// Check the product order and default selection independently of the catalog.
const DEFAULTS: &[Chart] = &[
    Chart::Loss,
    Chart::LearningRate,
    Chart::Ap,
    Chart::AverageRecall,
    Chart::Confidence,
];
pub(super) const PERFORMANCE: [Chart; 2] = [Chart::Throughput, Chart::Gpu];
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
    pub(super) samples: Vec<[f64; 6]>,
}

impl Curve {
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

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(in crate::integration_control) enum Selection {
    Defaults,
    All,
    Expanded,
}
impl Selection {
    pub(super) fn expected(self) -> &'static [Chart] {
        match self {
            Self::Defaults => DEFAULTS,
            Self::All => ALL,
            Self::Expanded => &[Chart::Loss],
        }
    }
}

#[derive(Debug, Clone)]
pub struct Observation {
    prepared: ChartPage,
    pub(super) plot: Rectangle,
    pub(super) tiles: Vec<(String, Rectangle)>,
    pub(super) pages: Vec<usize>,
}
impl Operation<Observation> for Observation {
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation<Observation>)) {
        visit(self);
    }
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
    fn finish(&self) -> Outcome<Observation> {
        Outcome::Some(self.clone())
    }
}
impl Observation {
    pub(super) fn new(prepared: ChartPage) -> Self {
        Self {
            prepared,
            plot: Rectangle::default(),
            tiles: Vec::new(),
            pages: Vec::new(),
        }
    }

    // Compare named physical cells in reading order. Every coordinate comes
    // from this traversal, so revealing a page control cannot shift one sample.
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
        let near = |a: f32, b: f32| (a - b).abs() < 0.75;
        let columns = prepared.columns;
        let gap = prepared.gap;
        let inner_width = self.plot.width - 2.0;
        let width = (inner_width - gap * (columns - 1) as f32) / columns as f32;
        let lead = usize::from(prepared.lead > 0.0);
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
            let cell = i.saturating_sub(lead);
            let column = cell % columns;
            let row = cell / columns;
            let left = self.plot.x + 1.0 + column as f32 * (width + gap);
            let top = self.plot.y
                + 1.0
                + row as f32 * (prepared.tile_height + gap)
                + if i >= lead {
                    prepared.lead + lead as f32 * gap
                } else {
                    0.0
                };
            if !near(tile.x, left)
                || !near(tile.y, top)
                || !near(tile.width, if i < lead { inner_width } else { width })
                || !near(
                    tile.height,
                    if i < lead {
                        prepared.lead
                    } else {
                        prepared.tile_height
                    },
                )
            {
                return Err(format!(
                    "{id} at {tile:?} does not fill row {row}, column {column} of {:?}",
                    self.plot
                ));
            }
        }
        let bottom = self.tiles.last().unwrap().1;
        if !near(
            bottom.y + bottom.height,
            self.plot.y + self.plot.height - 1.0,
        ) {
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
    use crate::view::metrics::{
        Component, Message,
        tests::{DashboardInput, dashboard},
    };
    use iced::Size;
    use iced::advanced::widget::operation;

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
            let (mut component, _) = dashboard(saved);
            for (key, width, height, columns, per_page, lead) in [
                ("dock", 450.0, 511.875, 1, 3, 0.0),
                ("dock", 562.0, 500.0, 1, 3, 0.0),
                ("dock", 563.0, 500.0, 2, 4, 0.0),
                ("dock", 857.0, 482.0625, 2, 4, 0.0),
                ("dock", 910.0, 511.875, 2, 4, 0.0),
                ("sheet", 910.0, 511.875, 3, 4, 0.56),
                ("stage", 910.0, 511.875, 3, 4, 0.60),
                ("stage", 1088.0, 612.0, 3, 4, 0.60),
                ("sheet", 788.0, 443.25, 3, 4, 0.56),
                ("sheet", 788.0, 388.0, 3, 6, 0.0),
                ("stage", 700.0, 332.0, 2, 2, 0.0),
                ("dock", 910.0, 700.0, 2, 6, 0.0),
                ("dock", 330.0, 283.0, 1, 2, 0.0),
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
                    let pages = selection.expected().chunks(per_page);
                    for (page, kinds) in pages.clone().enumerate() {
                        component.update(Message::Page(page));
                        let mut observed = observe(&mut component, size);
                        assert_eq!(observed.tiles.len(), kinds.len());
                        assert_eq!(observed.prepared.gap, 1.0);
                        let lead = if kinds.len() > 1 { lead } else { 0.0 };
                        let cells = kinds.len() - usize::from(lead > 0.0);
                        assert_eq!(observed.prepared.columns, cells.min(columns));
                        assert!((observed.prepared.lead - (height - 3.0) * lead).abs() < 0.01);
                        assert_eq!(
                            observed.pages.len(),
                            if pages.len() > 1 { pages.len() } else { 0 }
                        );
                        observed.check(kinds, page).unwrap();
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
