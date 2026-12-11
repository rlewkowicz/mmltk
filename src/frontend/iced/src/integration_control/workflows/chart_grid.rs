//! Observe all mounted chart tiles and page controls in one Iced layout traversal.
use iced::Rectangle;
use iced::advanced::widget::{Id, Operation, operation::Outcome};

pub(super) const DEFAULTS: &[&str] = &["Loss", "LearningRate", "Ap", "AverageRecall", "Confidence"];
pub(super) const ALL: &[&str] = &[
    "Loss",
    "LearningRate",
    "Errors",
    "Ap",
    "AverageRecall",
    "Confidence",
    "Area",
    "Throughput",
    "Gpu",
];
pub(super) const PERFORMANCE: [&str; 2] = ["Throughput", "Gpu"];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(in crate::integration_control) enum Selection {
    Defaults,
    All,
    Expanded,
}
impl Selection {
    pub(super) fn expected(self) -> &'static [&'static str] {
        match self {
            Self::Defaults => DEFAULTS,
            Self::All => ALL,
            Self::Expanded => &["Loss"],
        }
    }
}

#[derive(Debug, Clone, Default)]
pub struct Observation {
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
        } else if let Some(name) = id.strip_prefix("train.metrics.chart.") {
            self.tiles.push((name.to_owned(), bounds));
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
    // Compare named physical cells in reading order. Every coordinate comes
    // from this traversal, so revealing a page control cannot shift one sample.
    pub(super) fn check(&mut self, remaining: &[&str], columns: usize) -> Result<(), String> {
        self.tiles
            .sort_by(|(_, a), (_, b)| a.y.total_cmp(&b.y).then(a.x.total_cmp(&b.x)));
        let Some((_, first)) = self.tiles.first() else {
            return Err("No chart tiles in the plot".into());
        };
        if self.tiles.len() > remaining.len() {
            return Err(format!("Unexpected chart tiles after {remaining:?}"));
        }
        let near = |a: f32, b: f32| (a - b).abs() <= 1.0;
        let gap = crate::fluent_theme::CONTROL_GAP;
        for (i, (name, tile)) in self.tiles.iter().enumerate() {
            if name != remaining[i] || !super::widget_ops::contains_rectangle(self.plot, *tile) {
                return Err(format!(
                    "Expected {} within {:?}, found {name} at {tile:?}",
                    remaining[i], self.plot
                ));
            }
            if self.tiles[..i]
                .iter()
                .any(|(_, other)| tile.intersects(other))
            {
                return Err(format!("Overlapping chart tile {name} at {tile:?}"));
            }
            let column = i % columns;
            let row = i / columns;
            let left = if column == 0 {
                self.plot.x
            } else {
                let prev = self.tiles[i - 1].1;
                prev.x + prev.width + gap
            };
            let top = if row == 0 {
                self.plot.y
            } else {
                let above = self.tiles[i - columns].1;
                above.y + above.height + gap
            };
            if !near(tile.x, left)
                || !near(tile.y, top)
                || !near(tile.width, first.width)
                || !near(tile.height, first.height)
                || !near(
                    tile.width * columns as f32 + gap * (columns - 1) as f32,
                    self.plot.width,
                )
            {
                return Err(format!(
                    "{name} at {tile:?} does not fill row {row}, column {column} of {:?}",
                    self.plot
                ));
            }
        }
        let bottom = self.tiles.last().unwrap().1;
        if !near(bottom.y + bottom.height, self.plot.y + self.plot.height) {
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
    use crate::view::metrics::{Chart, Component, Message};
    use iced::Size;
    use iced::advanced::{Layout, layout, renderer::Headless, widget};

    #[test]
    fn populated_and_empty_dashboards_fit_their_measured_plot_at_both_column_counts() {
        let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("chart layout requires the container renderer");
        let observe = |component: &Component, width: f32| {
            let height = 511.875;
            let mut view = component.view(width, width, height);
            let mut tree = widget::Tree::new(&view);
            tree.diff(&mut view);
            let node = view.as_widget_mut().layout(
                &mut tree,
                &renderer,
                &layout::Limits::new(Size::ZERO, Size::new(width, 800.0)),
            );
            let mut observed = Observation::default();
            view.as_widget_mut().operate(
                &mut tree,
                Layout::new(&node),
                &renderer,
                &mut widget::operation::black_box(&mut observed),
            );
            assert_eq!(observed.plot.size(), Size::new(width, height));
            observed
        };
        for saved in [false, true] {
            let (mut component, _) = crate::view::metrics::tests::dashboard(saved);
            for (width, columns, per_page) in [(450.0, 1, 3), (910.0, 2, 6)] {
                component.update(Message::PlotSize(Size::new(width, 511.875)));
                component.update(Message::Reset);
                for expected in [DEFAULTS, ALL] {
                    if expected == ALL {
                        for kind in Chart::ALL {
                            component.update(Message::Visible(kind, true));
                        }
                    }
                    let pages = expected.chunks(per_page);
                    for (page, names) in pages.clone().enumerate() {
                        component.update(Message::Page(page));
                        let mut observed = observe(&component, width);
                        assert_eq!(observed.tiles.len(), names.len());
                        assert_eq!(
                            observed.pages.len(),
                            if pages.len() > 1 { pages.len() } else { 0 }
                        );
                        observed.check(names, columns).unwrap();
                    }
                }
                for kind in Chart::ALL {
                    component.update(Message::Visible(kind, false));
                }
                let empty = observe(&component, width);
                assert!(empty.tiles.is_empty() && empty.pages.is_empty());
                component.update(Message::Expand(Some(Chart::Loss)));
                let mut expanded = observe(&component, width);
                assert!(expanded.pages.is_empty());
                expanded.check(&["Loss"], 1).unwrap();
                component.update(Message::Expand(None));
            }
        }
    }
}
