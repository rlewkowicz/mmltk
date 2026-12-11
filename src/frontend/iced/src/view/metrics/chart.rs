use super::{
    catalog::Chart,
    history::{BUCKETS, Curve},
};
use iced_plot::{
    AxisScale, LineStyle, MarkerStyle, PlotWidget, PlotWidgetBuilder, ScrollAction, Series, ShapeId,
};

// Gaps have no selectable observation. Record order is local to a segment.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
struct Observation {
    segment: u64,
    order: Option<u64>,
}

pub(super) struct RetainedChart {
    pub kind: Chart,
    pub visible: bool,
    pub dirty: bool,
    pub plot: PlotWidget,
    pub shapes: Vec<Option<ShapeId>>,
    positions: Vec<[f64; 2]>,
    observations: Vec<Vec<Observation>>,
    next_observations: Vec<Observation>,
    labels: Vec<String>,
    axes: Option<(bool, bool)>,
    expanded: bool,
}
impl RetainedChart {
    pub fn new(kind: Chart, count: usize) -> Self {
        let mut plot = PlotWidgetBuilder::new()
            .with_autoscale_on_updates(true)
            .with_axis_label_size(11.0)
            .with_tick_label_size(10.0)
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
            labels: vec![String::new(); count],
            kind,
            visible: kind.main(),
            dirty: true,
            plot,
            shapes: vec![None; count],
            positions: Vec::with_capacity(BUCKETS * 5),
            observations: vec![Vec::new(); count],
            next_observations: Vec::with_capacity(BUCKETS * 5),
        }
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
    pub fn prepare(
        &mut self,
        curves: &[Curve],
        metrics: &[super::catalog::Metric],
        epoch: bool,
        log: bool,
        step_frequency: u64,
    ) {
        if !self.dirty {
            return;
        }
        let log = log && self.kind.loss();
        if self.axes != Some((epoch, log)) {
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
        for (index, (curve, _metric)) in curves
            .iter()
            .zip(metrics)
            .enumerate()
            .filter(|(_, (_, metric))| metric.chart == self.kind)
        {
            self.positions.clear();
            self.next_observations.clear();
            let mut segment = None;
            let mut anchor: Option<i64> = None;
            let mut previous_order = None;
            for bucket in &curve.buckets {
                if segment != Some(bucket.segment) {
                    if !self.positions.is_empty() {
                        self.positions.push([f64::NAN; 2]);
                        self.next_observations.push(Observation { segment: bucket.segment, order: None });
                    }
                    segment = Some(bucket.segment);
                    anchor = None;
                    previous_order = None;
                }
                let mut points = [bucket.first, bucket.min, bucket.max, bucket.last];
                points.sort_by_key(|point| point.order);
                for point in points {
                    if previous_order == Some(point.order) {
                        continue;
                    }
                    previous_order = Some(point.order);
                    if anchor.is_none_or(|step| point.step.abs_diff(step) >= step_frequency) {
                        self.positions.push([
                            if epoch {
                                point.epoch
                            } else {
                                point.step as f64
                            },
                            point.value,
                        ]);
                        self.next_observations.push(Observation { segment: bucket.segment, order: Some(point.order) });
                        anchor = Some(point.step);
                    }
                }
            }
            crate::integration_control::report_metric_projection(&curve.name, &self.positions);
            if let Some(id) = self.shapes[index] {
                let previous = &self.observations[index];
                let next = &self.next_observations;
                let reindexed = !next.starts_with(previous);
                let ordered = reindexed && next.is_sorted();
                let resolve = |old: usize| {
                    let observation = previous.get(old).filter(|observation| observation.order.is_some())?;
                    if next.get(old) == Some(observation) {
                        Some(old)
                    } else if ordered {
                        next.binary_search(observation).ok()
                    } else {
                        // A late evaluation may arrive outside recorded order.
                        next.iter().position(|candidate| candidate == observation)
                    }
                };
                self.plot.set_series_projection(&id, &self.positions, reindexed.then_some(&resolve));
                if self.labels[index] != curve.name {
                    let _ = self
                        .plot
                        .update_series(&id, |series| series.label = Some(curve.name.clone()));
                    self.labels[index].clone_from(&curve.name);
                }
            } else if !self.positions.is_empty() {
                let color = crate::presentation_surface::labels::class_color(
                    &crate::generated::AnnotationColor {
                        hue: index as f32 * 137.5,
                        saturation: 0.8,
                        value: 0.8,
                    },
                );
                let series = Series::new(
                    self.positions.clone(),
                    MarkerStyle::circle(3.0),
                    LineStyle::solid().with_pixel_width(1.5),
                )
                .with_label(curve.name.clone())
                .with_color(color);
                self.shapes[index] = Some(series.id);
                self.labels[index].clone_from(&curve.name);
                let _ = self.plot.add_series(series);
            }
            std::mem::swap(&mut self.observations[index], &mut self.next_observations);
        }
        self.dirty = false;
    }
}
