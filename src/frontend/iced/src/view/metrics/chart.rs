use super::{
    catalog::{Chart, Metric},
    history::{BUCKETS, History},
};
use iced_plot::{
    AxisScale, LineStyle, MarkerPlacement, MarkerStyle, PlotWidget, PlotWidgetBuilder,
    ScrollAction, Series, ShapeId,
};

// Gaps have no selectable observation. Record order is local to a segment.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
struct Observation {
    segment: u64,
    order: Option<u64>,
}

#[derive(Default)]
pub(super) struct RetainedSeries {
    pub(super) catalog_index: usize,
    pub(super) shape: Option<ShapeId>,
    endpoint: Option<f64>,
    observations: Vec<Observation>,
}

pub(super) struct Reading<'a> {
    pub shape: ShapeId,
    pub label: &'a str,
    pub value: f64,
    pub color: iced::Color,
}

pub(super) struct RetainedChart {
    pub kind: Chart,
    pub visible: bool,
    pub dirty: bool,
    pub plot: PlotWidget,
    pub(super) series: Vec<RetainedSeries>,
    preferred: usize,
    primary: Option<usize>,
    positions: Vec<[f64; 2]>,
    next_observations: Vec<Observation>,
    axes: Option<(bool, bool)>,
    expanded: bool,
}
impl RetainedChart {
    pub(super) fn from_catalog(metrics: &[Metric]) -> Vec<Self> {
        let mut charts: Vec<_> = Chart::ALL.into_iter().map(Self::new).collect();
        for (catalog_index, metric) in metrics.iter().enumerate() {
            let chart = &mut charts[metric.chart as usize];
            if let Some(previous) = chart.series.get(chart.preferred)
                && metric.source.preference() > metrics[previous.catalog_index].source.preference()
            {
                chart.preferred = chart.series.len();
            }
            chart.series.push(RetainedSeries {
                catalog_index,
                ..Default::default()
            });
        }
        charts
    }

    fn new(kind: Chart) -> Self {
        let mut plot = PlotWidgetBuilder::new()
            .with_autoscale_on_updates(true)
            .with_axis_label_size(11.0)
            .with_tick_label_size(11.0)
            .with_style(iced_plot::flat_style)
            .with_pick_highlight_provider(PlotWidgetBuilder::default_hover_highlight_provider)
            .build()
            .expect("valid plot");
        plot.update(iced_plot::PlotUiMessage::ToggleLegend);
        plot.set_cursor_overlay(true);
        plot.set_crosshairs(true);
        plot.get_controls_mut().clear_scroll_bindings();
        Self {
            axes: None,
            expanded: false,
            kind,
            visible: kind.main(),
            dirty: true,
            plot,
            series: Vec::new(),
            preferred: 0,
            primary: None,
            // Four samples and a segment break. A retained nonpositive minimum
            // leaves at most one adjacent positive pair needing an extra gap.
            positions: Vec::with_capacity(BUCKETS * 6),
            next_observations: Vec::with_capacity(BUCKETS * 6),
        }
    }
    pub(super) fn reading(&self) -> Option<Reading<'_>> {
        if self.dirty {
            return None;
        }
        let retained = &self.series[self.primary?];
        let shape = retained.shape?;
        let series = self.plot.visible_series(shape)?;
        Some(Reading {
            shape,
            label: series.label.as_deref()?,
            value: retained.endpoint?,
            color: series.display_color(),
        })
    }

    pub(super) fn update(&mut self, message: iced_plot::PlotUiMessage) {
        let visibility = matches!(message, iced_plot::PlotUiMessage::ToggleSeriesVisibility(_));
        self.plot.update(message);
        if visibility {
            self.select_primary();
        }
    }

    fn select_primary(&mut self) {
        let available = |series: &RetainedSeries| {
            series.endpoint.is_some()
                && series
                    .shape
                    .is_some_and(|id| self.plot.visible_series(id).is_some())
        };
        let primary = if self.series.get(self.preferred).is_some_and(available) {
            Some(self.preferred)
        } else {
            self.series.iter().position(available)
        };
        if self.primary == primary {
            return;
        }
        if let Some(old) = self.primary.and_then(|i| self.series[i].shape) {
            self.plot
                .set_series_stroke(old, 1.7.into(), MarkerPlacement::Isolated);
        }
        if let Some(new) = primary.and_then(|i| self.series[i].shape) {
            self.plot.set_series_stroke(
                new,
                2.2.into(),
                MarkerPlacement::LastAndIsolated { radius: 3.3 },
            );
        }
        self.primary = primary;
    }
    pub(super) fn has_data(&self, history: &History) -> bool {
        self.series
            .iter()
            .any(|series| !history.curves[series.catalog_index].buckets.is_empty())
    }
    /// Scroll custody follows the dashboard placement, independent of data or remounts.
    pub fn set_expanded(&mut self, expanded: bool) {
        if self.expanded == expanded {
            return;
        }
        self.expanded = expanded;
        let controls = self.plot.get_controls_mut();
        controls.clear_scroll_bindings();
        if expanded {
            controls.bind_scroll(iced::keyboard::Modifiers::CTRL, ScrollAction::Zoom);
        }
    }
    pub fn prepare(&mut self, history: &History, epoch: bool, log: bool, step_frequency: u64) {
        if !self.dirty {
            return;
        }
        let log = log && self.kind.loss();
        if self.axes != Some((epoch, log)) {
            self.plot.set_compact_axes(!epoch);
            self.plot
                .set_x_axis_label(if epoch { "Epoch" } else { "Optimizer step" });
            self.plot.set_y_axis_label(match self.kind {
                Chart::Loss => "Loss",
                Chart::LearningRate => "Rate",
                Chart::Errors => "Error",
                Chart::Throughput => "Images/s",
                Chart::Gpu => "Value",
                _ => "Score",
            });
            self.plot.set_y_axis_scale(if log {
                AxisScale::Log { base: 10.0 }
            } else {
                AxisScale::Linear
            });
            self.axes = Some((epoch, log));
        }
        for (index, retained) in self.series.iter_mut().enumerate() {
            let curve = &history.curves[retained.catalog_index];
            retained.endpoint = None;
            self.positions.clear();
            self.next_observations.clear();
            let mut segment = None;
            let mut anchor: Option<(i64, u64)> = None;
            let mut previous_order = None;
            for bucket in &curve.buckets {
                if segment != Some(bucket.segment) {
                    previous_order = None;
                }
                let mut points = [bucket.first, bucket.min, bucket.max, bucket.last];
                points.sort_by_key(|point| point.order);
                for point in points {
                    if previous_order == Some(point.order) {
                        continue;
                    }
                    previous_order = Some(point.order);
                    let x = if epoch {
                        point.epoch
                    } else {
                        point.step as f64
                    };
                    let valid =
                        x.is_finite() && point.value.is_finite() && (!log || point.value > 0.0);
                    let discarded_gap =
                        log && valid && anchor.is_some_and(|(_, run)| run != point.log_run);
                    if segment != Some(bucket.segment) || discarded_gap {
                        if !self.positions.is_empty() {
                            self.positions.push([f64::NAN; 2]);
                            self.next_observations.push(Observation {
                                segment: bucket.segment,
                                order: None,
                            });
                        }
                        segment = Some(bucket.segment);
                        anchor = None;
                    }
                    // Even an unsampled invalid point interrupts the stroke.
                    // Keep its original offset in the projection for picking.
                    if !valid
                        || anchor
                            .is_none_or(|(step, _)| point.step.abs_diff(step) >= step_frequency)
                    {
                        self.positions.push([x, point.value]);
                        self.next_observations.push(Observation {
                            segment: bucket.segment,
                            order: Some(point.order),
                        });
                        anchor = valid.then_some((point.step, point.log_run));
                        if valid {
                            retained.endpoint = Some(point.value);
                        }
                    }
                }
            }
            crate::integration_control::report_metric_projection(&curve.name, &self.positions);
            if let Some(id) = retained.shape {
                let previous = &retained.observations;
                let next = &self.next_observations;
                let reindexed = !next.starts_with(previous);
                let ordered = reindexed && next.is_sorted();
                let resolve = |old: usize| {
                    let observation = previous
                        .get(old)
                        .filter(|observation| observation.order.is_some())?;
                    if next.get(old) == Some(observation) {
                        Some(old)
                    } else if ordered {
                        next.binary_search(observation).ok()
                    } else {
                        // A late evaluation may arrive outside recorded order.
                        next.iter().position(|candidate| candidate == observation)
                    }
                };
                self.plot.set_series_projection(
                    &id,
                    &self.positions,
                    reindexed.then_some(&resolve),
                );
                self.plot.set_series_label(id, &curve.name);
            } else if !self.positions.is_empty() {
                let kind = self.kind;
                let slot = if index == self.preferred {
                    0
                } else if index < self.preferred {
                    index + 1
                } else {
                    index
                };
                let series = Series::new(
                    self.positions.clone(),
                    MarkerStyle::circle(3.0),
                    LineStyle::solid().with_pixel_width(1.7),
                )
                .with_marker_placement(MarkerPlacement::Isolated)
                .with_label(curve.name.clone())
                .with_palette_color(move || kind.color(slot));
                retained.shape = Some(series.id);
                let _ = self.plot.add_series(series);
            }
            std::mem::swap(&mut retained.observations, &mut self.next_observations);
        }
        self.select_primary();
        self.dirty = false;
    }
}
