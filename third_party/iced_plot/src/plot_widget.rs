use crate::Theme;
use crate::Element;
use core::fmt;
use std::{
    collections::{HashMap, HashSet},
    sync::{
        Arc, RwLock,
        atomic::{AtomicBool, AtomicU64, Ordering},
    },
};

use glam::{DVec2, Vec2};
use iced::{
    Color, Length, Rectangle,
    alignment::{Horizontal, Vertical},
    keyboard,
    mouse::{self, Interaction},
    padding::{self, Padding},
    wgpu::TextureFormat,
    widget::{
        self, container,
        shader::{self, Pipeline, Viewport},
        stack,
    },
};
use indexmap::IndexMap;

use crate::{
    AxisScale, DragEvent, Fill, HLine, HoverPickEvent, KeyAction, MarkerStyle, PlotUiMessage,
    PointId, Series, Size, TooltipContext, Transform, VLine, axes_labels,
    axis_link::AxisLink,
    axis_scale::plot_point_to_data,
    camera::Camera,
    controls::PlotControls,
    default_style,
    legend::{self, LegendEntry},
    message::{CursorPositionUiPayload, PlotRenderUpdate, TooltipUiPayload},
    picking, plot_overlay,
    plot_renderer::{PlotRenderStrategy, PlotRenderer, RenderParams},
    plot_state::PlotState,
    series::{SeriesError, ShapeId},
    style::{PlotStyle, StyleFn},
    ticks::{self, PositionedTick, TickFormatter, TickProducer},
    transform::{PositionTransform, data_point_to_plot_with_transform},
};

type PointHint<'a> = fn(
    Element<'a, PlotUiMessage>,
    Element<'a, PlotUiMessage>,
) -> widget::Tooltip<'a, PlotUiMessage, Theme>;

pub(crate) type CursorProvider = Arc<dyn Fn(f64, f64) -> String + Send + Sync>;

/// Provider for highlighting a point.
///
/// Modifies the highlight point in mutable reference.
///
/// Returns the tooltip text to display for the point, if any.
pub(crate) type HighlightPointProvider =
    Arc<dyn Fn(TooltipContext<'_>, &mut HighlightPoint) -> Option<String> + Send + Sync>;

/// A dataset replacement retires gestures. A change of point addresses within
/// that dataset retires point input while its camera drag can continue.
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub(crate) struct PointSource {
    dataset: u64,
    addresses: u64,
}

/// The exact source incorporated by a published camera. Tree-local projection
/// versions do not establish that a retained plot has consumed a data update.
#[derive(Debug, Clone, Copy, PartialEq)]
pub(crate) struct ViewSource {
    instance: u64,
    point_source: PointSource,
    data: u64,
    x_lim: Option<(f64, f64)>,
    y_lim: Option<(f64, f64)>,
    x_scale: AxisScale,
    y_scale: AxisScale,
    ignore_y_outliers: bool,
}

#[derive(Debug, Clone, Copy)]
pub(crate) struct SettledView {
    source: ViewSource,
    prev_data_max_x: Option<f64>,
    prev_last_point_y: Option<f64>,
    follow_reset_seen: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct PointVisit {
    source: PointSource,
    data: u64,
    start: PointId,
}

fn same_positions<'a>(
    current: &[[f64; 2]],
    replacement: impl Iterator<Item = &'a [f64; 2]>,
) -> bool {
    let bits = |point: &[f64; 2]| point.map(f64::to_bits);
    current.iter().map(bits).eq(replacement.map(bits))
}

#[derive(Debug, PartialEq)]
struct RetainedPoint {
    sample: [f64; 2],
    // The input generation and address at the start of this visit survive a remap.
    visit: PointVisit,
    marker: HighlightPoint,
    follows_palette: bool,
    tooltip: Option<TooltipUiPayload>,
}

impl RetainedPoint {
    fn from_series(
        series: &Series, index: usize, provider: &HighlightPointProvider,
        camera_bounds: &(Camera, Rectangle), x_scale: AxisScale, y_scale: AxisScale,
        visit: PointVisit,
    ) -> Option<Self> {
        let position = series.positions.get(index)?;
        let color = series.display_color();
        let mut highlight_point = HighlightPoint {
            x: position[0],
            y: position[1],
            transform: series.transform.clone(),
            color: series
                .point_colors
                .as_ref()
                .and_then(|colors| colors.get(index))
                .copied()
                .unwrap_or(color),
            marker_style: series.marker_style,
            mask_padding: Some(3.0),
        };
        let tooltip_text = provider(
            TooltipContext {
                series_id: series.id,
                series_label: series.label.as_deref().unwrap_or(""),
                point_index: index,
            },
            &mut highlight_point,
        );
        let tooltip = tooltip_text.map(|text| TooltipUiPayload {
            screen_xy: PlotWidget::world_to_screen_position(
                PlotWidget::tooltip_anchor_world(&highlight_point),
                camera_bounds,
                x_scale,
                y_scale,
                &highlight_point.transform,
            ),
            text,
        });
        let follows_palette = series.point_colors.is_none() && highlight_point.color == color;
        Some(Self { sample: *position, visit, marker: highlight_point, follows_palette, tooltip })
    }
}

/// The complete view under which an immutable caption was derived.
#[derive(Debug, Clone, Copy, PartialEq)]
struct CaptionView {
    source: ViewSource,
    camera_bounds: (Camera, Rectangle),
}

/// A plot widget that renders data series with interactive features.
pub struct PlotWidget {
    pub(crate) instance_id: u64,
    // Data
    pub(crate) series: IndexMap<ShapeId, Series>,
    pub(crate) fills: IndexMap<ShapeId, Fill>,
    pub(crate) vlines: IndexMap<ShapeId, VLine>,
    pub(crate) hlines: IndexMap<ShapeId, HLine>,
    pub(crate) hidden_shapes: HashSet<ShapeId>,
    pub(crate) data_version: u64,
    point_source: PointSource,
    pub(crate) reference_version: u64,
    // Configuration
    pub(crate) autoscale_on_updates: bool,
    pub(crate) ignore_y_outliers: bool,
    pub(crate) controls: PlotControls,
    pub(crate) highlight_on_hover: bool,
    pub(crate) show_controls_help: bool,
    pub(crate) legend_enabled: bool,
    pub(crate) legend_collapsed: bool,
    pub(crate) x_axis_label: String,
    pub(crate) y_axis_label: String,
    pub(crate) x_lim: Option<(f64, f64)>,
    pub(crate) y_lim: Option<(f64, f64)>,
    /// Follow mode: automatically scale Y-axis on each data update.
    /// X remains under user control (pan/zoom is preserved).
    pub(crate) autoscale_y_on_updates: bool,
    /// Follow mode: locks camera X to the right edge (data_max.x) on each data update.
    /// Zoom level (half_extents.x) is preserved — user can zoom in/out.
    pub(crate) follow_right_edge: bool,
    pub(crate) follow_reset_counter: u64,
    pub(crate) x_axis_scale: AxisScale,
    pub(crate) y_axis_scale: AxisScale,
    pub(crate) x_axis_link: Option<AxisLink>,
    pub(crate) y_axis_link: Option<AxisLink>,
    pub(crate) hover_radius_px: f32,
    pub(crate) pick_highlight_provider: Option<HighlightPointProvider>,
    pub(crate) hover_highlight_provider: Option<HighlightPointProvider>,
    pub(crate) cursor_overlay: bool,
    pub(crate) cursor_provider: Option<CursorProvider>,
    pub(crate) crosshairs_enabled: bool,
    pub(crate) render_strategy: PlotRenderStrategy,
    pub(crate) controls_overlay_open: bool,
    #[cfg(feature = "canvas")]
    pub(crate) canvas_caches: crate::plot_renderer::canvas::CanvasCaches,
    pub(crate) x_axis_formatter: Option<TickFormatter>,
    pub(crate) y_axis_formatter: Option<TickFormatter>,
    pub(crate) x_tick_producer: Option<TickProducer>,
    pub(crate) y_tick_producer: Option<TickProducer>,
    pub(crate) tick_label_size: f32,
    pub(crate) compact_axes: Option<bool>,
    pub(crate) axis_label_size: f32,
    pub(crate) data_aspect: Option<f64>,
    pub(crate) style: StyleFn,
    pub(crate) resolved_style: RwLock<PlotStyle>,
    // UI state
    /// Map of picked point id to highlight point data & tooltip text.
    picked_points: IndexMap<PointId, RetainedPoint>,
    /// Map of hovered point id to highlight point data & tooltip text.
    hovered_points: IndexMap<PointId, RetainedPoint>,
    remapped_points: Vec<(PointId, RetainedPoint)>,
    pub(crate) cursor_ui: Option<Arc<CursorPositionUiPayload>>,
    pub(crate) x_ticks: Arc<Vec<PositionedTick>>,
    pub(crate) y_ticks: Arc<Vec<PositionedTick>>,
    pub(crate) shape_overlays_enabled: AtomicBool,
    // Camera and bounds for coordinate conversion (updated when ticks are updated)
    pub(crate) camera_bounds: Option<(Camera, Rectangle)>,
    settled_view: Option<SettledView>,
    next_publication: AtomicU64,
    accepted_publication: u64,
    // Issued view state survives tree remounts before queued messages reduce.
    pending_caption: std::sync::Mutex<Option<(CaptionView, u64, Option<Arc<CursorPositionUiPayload>>)>>,
}

impl Default for PlotWidget {
    fn default() -> Self {
        Self::new()
    }
}

impl PlotWidget {
    /// Inset between the plot area control and the shader or canvas content.
    pub const CONTENT_PADDING: f32 = 2.0;

    /// Create a new plot widget with default settings.
    pub fn new() -> Self {
        Self {
            instance_id: NEXT_ID.fetch_add(1, Ordering::Relaxed),
            series: IndexMap::new(),
            fills: IndexMap::new(),
            vlines: IndexMap::new(),
            hlines: IndexMap::new(),
            hidden_shapes: HashSet::new(),
            data_version: 1,
            point_source: PointSource::default(),
            reference_version: 1,
            autoscale_on_updates: false,
            ignore_y_outliers: false,
            controls: PlotControls::default(),
            highlight_on_hover: true,
            show_controls_help: true,
            legend_enabled: true,
            legend_collapsed: false,
            x_axis_label: String::new(),
            y_axis_label: String::new(),
            x_lim: None,
            y_lim: None,
            autoscale_y_on_updates: false,
            follow_right_edge: false,
            follow_reset_counter: 0,
            x_axis_scale: AxisScale::Linear,
            y_axis_scale: AxisScale::Linear,
            x_axis_link: None,
            y_axis_link: None,
            hover_radius_px: 8.0,
            pick_highlight_provider: None,
            hover_highlight_provider: None,
            cursor_overlay: true,
            cursor_provider: None,
            crosshairs_enabled: false,
            render_strategy: PlotRenderStrategy::default(),
            controls_overlay_open: false,
            #[cfg(feature = "canvas")]
            canvas_caches: crate::plot_renderer::canvas::CanvasCaches::default(),
            x_axis_formatter: Some(Arc::new(ticks::default_formatter)),
            y_axis_formatter: Some(Arc::new(ticks::default_formatter)),
            x_tick_producer: Some(Arc::new(ticks::default_tick_producer)),
            y_tick_producer: Some(Arc::new(ticks::default_tick_producer)),
            tick_label_size: 10.0,
            compact_axes: None,
            axis_label_size: 16.0,
            data_aspect: None,
            style: Arc::new(default_style),
            resolved_style: RwLock::new(PlotStyle::default()),
            x_ticks: Arc::new(Vec::new()),
            y_ticks: Arc::new(Vec::new()),
            picked_points: IndexMap::new(),
            hovered_points: IndexMap::new(),
            remapped_points: Vec::new(),
            cursor_ui: None,
            shape_overlays_enabled: AtomicBool::new(false),
            camera_bounds: None,
            settled_view: None,
            next_publication: AtomicU64::new(1),
            accepted_publication: 0,
            pending_caption: std::sync::Mutex::new(None),
        }
    }

    fn view_source(&self) -> ViewSource {
        ViewSource { instance: self.instance_id, point_source: self.point_source, data: self.data_version,
            x_lim: self.x_lim, y_lim: self.y_lim,
            x_scale: self.x_axis_scale, y_scale: self.y_axis_scale,
            ignore_y_outliers: self.ignore_y_outliers }
    }

    /// Last settled camera ranges in plot coordinates, or None before first render.
    /// Log axes return logarithmic coordinates. This read does not request rendering.
    pub fn view_ranges(&self) -> Option<[[f64; 2]; 2]> {
        self.camera_bounds.map(|(camera, _)| {
            let (x, y) = camera.axis_ranges();
            [x, y]
        })
    }

    /// Current plot-area rectangle in logical layout coordinates, before scroll translation.
    pub fn view_bounds(&self) -> Option<Rectangle> { self.camera_bounds.map(|(_, bounds)| bounds) }

    /// Visit circle centers and solid stroke midpoints in the settled data
    /// rectangle. Positions and painted radii are in logical pixels.
    pub fn visit_ink(&self, mut visit: impl FnMut(ShapeId, [f32; 2], Color, f32)) {
        let Some(view) = &self.camera_bounds else { return };
        if self.settled_view.is_none_or(|settled| settled.source != self.view_source()) { return; }
        for series in self.series.values().filter(|s| !self.hidden_shapes.contains(&s.id)) {
            let color = series.display_color();
            let color_at = |i: usize| series.point_colors.as_ref().and_then(|colors| colors.get(i)).copied().unwrap_or(color);
            let mut projected = series.positions.iter().enumerate().filter_map(|(i, &position)| {
                Self::world_to_screen_position_unclipped(position, view, self.x_axis_scale,
                    self.y_axis_scale, &series.transform).map(|p| (i, p))
            }).peekable();
            let mut previous: Option<(usize, [f32; 2])> = None;
            while let Some((i, point)) = projected.next() {
                let left = previous.filter(|(index, _)| *index + 1 == i);
                if let Some((index, start)) = left
                    && let Some(line) = series.line_style
                    && line.line_type == crate::LineType::Solid && start != point {
                    let center = [(start[0] + point[0]) * 0.5, (start[1] + point[1]) * 0.5];
                    let a = color_at(index);
                    let b = color_at(i);
                    let mid = Color::from_rgba((a.r+b.r)*0.5, (a.g+b.g)*0.5, (a.b+b.b)*0.5, (a.a+b.a)*0.5);
                    visit(series.id, center, mid, line.width.to_px(&view.0, &view.1) * 0.5);
                }
                let next = projected.peek();
                let isolated = series.line_style.is_none() || (left.is_none() && next.is_none_or(|(index, _)| *index != i + 1));
                if let Some(marker) = series.marker_style
                    && marker.marker_type == crate::MarkerType::FilledCircle
                    && let Size::Pixels(size) = marker.size
                    && let Some(radius) = series.marker_placement.radius(isolated, next.is_none()) {
                    visit(series.id, point, color_at(i), if radius > 0.0 { radius } else { size });
                }
                previous = Some((i, point));
            }
        }
    }

    /// Stable identifier of this plot's legend control container.
    pub fn legend_control_id(&self) -> String { format!("plot.legend.{}", self.instance_id) }

    /// Stable identifier of this plot's controls help.
    pub fn help_control_id(&self) -> String { format!("plot.help.{}", self.instance_id) }

    /// Stable identifier of a visibility button in this plot's full legend.
    pub fn series_control_id(&self, shape: ShapeId) -> String {
        format!("plot.series.{}.{}", self.instance_id, shape.0)
    }

    /// Stable identifier of the plot-area container for scroll-aware widget operations.
    pub fn plot_area_control_id(&self) -> String { format!("plot.area.{}", self.instance_id) }

    /// Whether the retained legend is collapsed.
    pub fn legend_collapsed(&self) -> bool { self.legend_collapsed }

    /// Add a data series to the plot.
    /// If there exists a series with the same `item.id` ([ShapeId]), the old one will be replaced.
    pub fn add_series(&mut self, item: Series) -> Result<(), SeriesError> {
        item.validate()?;
        let id = item.id;
        if self.series.insert(id, item).is_some() {
            self.reconcile_series_points(id, true, None);
        }
        self.data_version += 1;
        Ok(())
    }

    /// Set the data aspect ratio (y units per x unit). Use 1.0 for square pixels.
    pub fn set_data_aspect(&mut self, aspect: f64) {
        if aspect.is_finite() && aspect > 0.0 {
            self.data_aspect = Some(aspect);
        } else {
            self.data_aspect = None;
        }
        self.data_version = self.data_version.wrapping_add(1);
    }

    /// Set a style function for the plot widget.
    pub fn set_style<F>(&mut self, style: F)
    where
        F: Fn(&Theme) -> PlotStyle + Send + Sync + 'static,
    {
        self.style = Arc::new(style);
    }

    /// Remove a data series from the plot by its ID.
    pub fn remove_series(&mut self, id: &ShapeId) -> Result<(), SeriesError> {
        if self.series.shift_remove(id).is_some() {
            self.reconcile_series_points(*id, false, None);
            self.hidden_shapes.remove(id);
            self.data_version += 1;
            Ok(())
        } else {
            Err(SeriesError::NotFound(*id))
        }
    }

    /// Remove a fill from the plot by its ID.
    pub fn remove_fill(&mut self, id: &ShapeId) -> Result<(), SeriesError> {
        if self.fills.shift_remove(id).is_some() {
            self.hidden_shapes.remove(id);
            self.data_version += 1;
            Ok(())
        } else {
            Err(SeriesError::NotFound(*id))
        }
    }

    /// Update a data series by its id.
    pub fn update_series<F: FnMut(&mut Series)>(
        &mut self,
        id: &ShapeId,
        mut f: F,
    ) -> Result<(), SeriesError> {
        if let Some(series) = self.series.get_mut(id) {
            f(series);
            self.reconcile_series_points(*id, true, None);
            self.data_version += 1;
            Ok(())
        } else {
            Err(SeriesError::NotFound(*id))
        }
    }

    /// Add a vertical reference line to the plot.
    /// If there exists a line with the same `vline.id` ([ShapeId]), the old one will be replaced.
    pub fn add_vline(&mut self, vline: VLine) {
        if self.vlines.get(&vline.id) == Some(&vline) { return; }
        let geometry_changed = self.vlines.get(&vline.id).is_none_or(|old| !old.geometry_eq(&vline));
        self.vlines.insert(vline.id, vline);
        if !geometry_changed { return; }
        self.reference_version = self.reference_version.wrapping_add(1);
        self.data_version += 1;
    }

    /// Add a filled region between two shapes.
    pub fn add_fill(&mut self, fill: Fill) -> Result<(), SeriesError> {
        if fill.begin == fill.end {
            return Err(SeriesError::InvalidFillEndpoints);
        }
        if !self.is_fill_endpoint_available(fill.begin) {
            return Err(SeriesError::FillEndpointNotFound(fill.begin));
        }
        if !self.is_fill_endpoint_available(fill.end) {
            return Err(SeriesError::FillEndpointNotFound(fill.end));
        }
        self.fills.insert(fill.id, fill);
        self.data_version = self.data_version.wrapping_add(1);
        Ok(())
    }

    /// Add a horizontal reference line to the plot.
    /// If there exists a line with the same `hline.id` ([ShapeId]), the old one will be replaced.
    pub fn add_hline(&mut self, hline: HLine) {
        if self.hlines.get(&hline.id) == Some(&hline) { return; }
        let geometry_changed = self.hlines.get(&hline.id).is_none_or(|old| !old.geometry_eq(&hline));
        self.hlines.insert(hline.id, hline);
        if !geometry_changed { return; }
        self.reference_version = self.reference_version.wrapping_add(1);
        self.data_version += 1;
    }

    /// Set the x-axis label.
    pub fn set_x_axis_label(&mut self, label: impl Into<String>) {
        self.x_axis_label = label.into();
    }

    /// Set the y-axis label.
    pub fn set_y_axis_label(&mut self, label: impl Into<String>) {
        self.y_axis_label = label.into();
    }

    /// Set the x-axis limits (min, max) for the plot.
    ///
    /// If set, these will override autoscaling for the x-axis.
    pub fn set_x_lim(&mut self, min: f64, max: f64) {
        self.x_lim = Some((min, max));
    }

    /// Set the x-axis scale mode.
    ///
    /// This does not modify tick producer/formatter settings.
    pub fn set_x_axis_scale(&mut self, scale: AxisScale) {
        self.x_axis_scale = scale;
        self.retain_projectable_points();
        self.data_version = self.data_version.wrapping_add(1);
    }

    /// Set the y-axis limits (min, max) for the plot.
    ///
    /// If set, these will override autoscaling for the y-axis.
    pub fn set_y_lim(&mut self, min: f64, max: f64) {
        self.y_lim = Some((min, max));
    }

    /// Clear the x-axis limits, allowing autoscaling to use data bounds.
    pub fn clear_x_lim(&mut self) {
        self.x_lim = None;
    }

    /// Follow mode: only scale Y-axis on each data update.
    /// X camera is preserved under user pan/zoom state.
    pub fn set_autoscale_y_on_updates(&mut self, enabled: bool) {
        self.autoscale_y_on_updates = enabled;
    }

    /// Follow mode: lock camera X to data right edge (data_max.x) on each update.
    /// User's zoom level (half_extents.x) is preserved — only position changes.
    pub fn set_follow_right_edge(&mut self, enabled: bool) {
        if enabled {
            self.follow_reset_counter = self.follow_reset_counter.wrapping_add(1);
        }
        self.follow_right_edge = enabled;
    }

    /// Set the y-axis scale mode.
    ///
    /// This does not modify tick producer/formatter settings.
    pub fn set_y_axis_scale(&mut self, scale: AxisScale) {
        self.y_axis_scale = scale;
        self.retain_projectable_points();
        self.data_version = self.data_version.wrapping_add(1);
    }

    fn retain_projectable_points(&mut self) {
        let ranges = self.camera_bounds.map(|(camera, _)| camera.axis_ranges());
        for points in [&mut self.hovered_points, &mut self.picked_points] {
            points.retain(|id, entry| {
                data_point_to_plot_with_transform(entry.sample, self.x_axis_scale, self.y_axis_scale,
                    &self.series[&id.series_id].transform, ranges).is_some()
            });
        }
    }

    /// Link the x-axis to other plots. When the x-axis is panned or zoomed,
    /// all plots sharing this link will update synchronously.
    pub fn set_x_axis_link(&mut self, link: AxisLink) {
        self.x_axis_link = Some(link);
    }

    /// Link the y-axis to other plots. When the y-axis is panned or zoomed,
    /// all plots sharing this link will update synchronously.
    pub fn set_y_axis_link(&mut self, link: AxisLink) {
        self.y_axis_link = Some(link);
    }

    /// Update and return the current plot style for a given application theme.
    pub(crate) fn update_style(&self, theme: &Theme) -> PlotStyle {
        let style = (self.style)(theme);
        *self
            .resolved_style
            .write()
            .expect("plot style lock poisoned") = style;
        style
    }

    /// Convert world position to screen position using camera and bounds
    /// Similar to how PositionedTick calculates screen position
    fn world_to_screen_position(
        world: [f64; 2],
        camera_bounds: &(Camera, Rectangle),
        x_axis_scale: AxisScale,
        y_axis_scale: AxisScale,
        transform: &PositionTransform,
    ) -> Option<[f32; 2]> {
        let (camera, bounds) = camera_bounds;
        let world = data_point_to_plot_with_transform(
            world,
            x_axis_scale,
            y_axis_scale,
            transform,
            Some(camera.axis_ranges()),
        )?;
        if let (Some(screen_x), Some(screen_y)) = (
            world_to_screen_position_x(world[0], camera, bounds),
            world_to_screen_position_y(world[1], camera, bounds),
        ) {
            Some([screen_x, screen_y])
        } else {
            None
        }
    }

    fn world_to_screen_position_unclipped(
        world: [f64; 2],
        camera_bounds: &(Camera, Rectangle),
        x_axis_scale: AxisScale,
        y_axis_scale: AxisScale,
        transform: &PositionTransform,
    ) -> Option<[f32; 2]> {
        let (camera, bounds) = camera_bounds;
        let world = data_point_to_plot_with_transform(
            world,
            x_axis_scale,
            y_axis_scale,
            transform,
            Some(camera.axis_ranges()),
        )?;
        let ndc_x = (world[0] - camera.position.x) / camera.half_extents.x;
        let ndc_y = (world[1] - camera.position.y) / camera.half_extents.y;
        let screen_x = (ndc_x as f32 + 1.0) * 0.5 * bounds.width;
        let screen_y = (1.0 - ndc_y as f32) * 0.5 * bounds.height;

        (screen_x.is_finite() && screen_y.is_finite()).then_some([screen_x, screen_y])
    }

    /// Compute the world-space anchor point for a tooltip.
    ///
    /// For pixel-sized markers (or no markers), this is the point's (x, y).
    /// For world-sized square markers, the marker is effectively bottom-left anchored,
    /// so we anchor the tooltip at the marker's center (x + size/2, y + size/2).
    fn tooltip_anchor_world(point: &HighlightPoint) -> [f64; 2] {
        if let Some(marker_style) = point.marker_style
            && let Size::World(size) = marker_style.size
        {
            let half = size * 0.5;
            [point.x + half, point.y + half]
        } else {
            [point.x, point.y]
        }
    }

    /// Update tooltip positions for all hovered and picked points
    /// This should be called when the plot canvas position changes
    fn update_tooltip_positions(&mut self) {
        if let Some(camera_bounds) = &self.camera_bounds {
            for point in self
                .hovered_points
                .values_mut()
                .chain(self.picked_points.values_mut())
            {
                if let Some(tooltip) = &mut point.tooltip {
                    tooltip.screen_xy = Self::world_to_screen_position(
                        Self::tooltip_anchor_world(&point.marker),
                        camera_bounds,
                        self.x_axis_scale,
                        self.y_axis_scale,
                        &point.marker.transform,
                    );
                }
            }
        }
    }

    /// Get an iterator over the series ids in the plot.
    pub fn series_ids(&self) -> Vec<ShapeId> {
        self.series.keys().copied().collect()
    }

    pub fn visible_series(&self, id: ShapeId) -> Option<&Series> {
        self.series.get(&id).filter(|_| !self.hidden_shapes.contains(&id))
    }

    /// A changed caption refreshes existing point hints without autoscaling.
    pub fn set_series_label(&mut self, id: ShapeId, label: &str) {
        if let Some(series) = self.series.get_mut(&id) && series.label.as_deref() != Some(label) {
            series.label = Some(label.to_owned());
            self.reconcile_series_points(id, true, None);
        }
    }

    /// Adjust visual emphasis without retiring observations or picking requests.
    pub fn set_series_stroke(&mut self, id: ShapeId, width: Size, placement: crate::MarkerPlacement) {
        if let Some(series) = self.series.get_mut(&id) && let Some(line) = &mut series.line_style {
            line.width = width;
            series.marker_placement = placement;
        }
    }
    /// Get the position of a point in the plot.
    pub fn point_position(&self, point_id: PointId) -> Option<[f64; 2]> {
        self.series
            .get(&point_id.series_id)?
            .positions
            .get(point_id.point_index)
            .copied()
    }

    /// Find the nearest point to a given position in the plot.
    pub fn nearest_point(&self, series_id: ShapeId, x: f64, y: f64) -> Option<PointId> {
        let series = self.series.get(&series_id)?;
        let mut min_distance = f64::INFINITY;
        let mut nearest_point = None;
        for (i, position) in series.positions.iter().enumerate() {
            let distance = (position[0] - x).powi(2) + (position[1] - y).powi(2);
            if distance < min_distance {
                min_distance = distance;
                nearest_point = Some(PointId {
                    series_id,
                    point_index: i,
                });
            }
        }
        nearest_point
    }

    /// Find the nearest point to a given x-coordinate in the plot.
    pub fn nearest_point_horizontal(&self, series_id: ShapeId, x: f64) -> Option<PointId> {
        let series = self.series.get(&series_id)?;
        let mut min_distance = f64::INFINITY;
        let mut nearest_point = None;
        for (i, position) in series.positions.iter().enumerate() {
            let distance = (position[0] - x).abs();
            if distance < min_distance {
                min_distance = distance;
                nearest_point = Some(PointId {
                    series_id,
                    point_index: i,
                });
            }
        }
        nearest_point
    }

    /// Find the nearest point to a given y-coordinate in the plot.
    pub fn nearest_point_vertical(&self, series_id: ShapeId, y: f64) -> Option<PointId> {
        let series = self.series.get(&series_id)?;
        let mut min_distance = f64::INFINITY;
        let mut nearest_point = None;
        for (i, position) in series.positions.iter().enumerate() {
            let distance = (position[1] - y).abs();
            if distance < min_distance {
                min_distance = distance;
                nearest_point = Some(PointId {
                    series_id,
                    point_index: i,
                });
            }
        }
        nearest_point
    }

    /// Add a hover point to the plot.
    pub fn add_hover_point(&mut self, point_id: PointId) {
        self.handle_hover_pick::<false>(point_id);
    }

    /// Add a pick point to the plot.
    pub fn add_pick_point(&mut self, point_id: PointId) {
        self.handle_hover_pick::<true>(point_id);
    }

    /// Read the retained marker at a currently picked point's public address.
    pub fn picked_marker(&self, id: PointId) -> Option<std::borrow::Cow<'_, HighlightPoint>> {
        self.picked_points.get(&id).map(|point| self.active_marker(point))
    }

    /// Clear all hover points from the plot.
    pub fn clear_hover(&mut self) {
        if !self.hovered_points.is_empty() {
            self.hovered_points.clear();
        }
    }

    /// Clear all pick points from the plot.
    pub fn clear_pick(&mut self) {
        if !self.picked_points.is_empty() {
            self.picked_points.clear();
        }
    }

    fn cached_style(&self) -> PlotStyle {
        *self
            .resolved_style
            .read()
            .expect("plot style lock poisoned")
    }

    fn handle_hover_pick<const PICK: bool>(&mut self, point_id: PointId) -> bool {
        let mut changed = false;
        let (provider, points) = if PICK {
            // Clicking an already-picked point deselects it.
            if self.picked_points.shift_remove(&point_id).is_some() {
                return true;
            }
            changed |= self.hovered_points.shift_remove(&point_id).is_some();
            (&self.pick_highlight_provider, &mut self.picked_points)
        } else {
            if self.picked_points.contains_key(&point_id) {
                return false;
            }
            (&self.hover_highlight_provider, &mut self.hovered_points)
        };
        let visit = points.get(&point_id).map_or(
            PointVisit { source: self.point_source, data: self.data_version, start: point_id },
            |point| point.visit,
        );
        if let (Some(provider), Some(series), Some(view)) =
            (provider, self.series.get(&point_id.series_id), self.camera_bounds.as_ref())
            && let Some(point) = RetainedPoint::from_series(
                series, point_id.point_index, provider, view, self.x_axis_scale, self.y_axis_scale, visit,
            )
            && points.get(&point_id) != Some(&point)
        {
            points.insert(point_id, point);
            changed = true;
        }
        changed
    }

    /// Retire a logical dataset even when its replacement reuses every coordinate.
    pub fn replace_point_source(&mut self) {
        self.point_source.dataset = self.point_source.dataset.wrapping_add(1);
        self.clear_hover();
        self.clear_pick();
    }

    // Check just the highlighted slots. Providers can adjust marker coordinates,
    // so admission compares the series sample captured before formatting.
    fn reconcile_series_points(
        &mut self, id: ShapeId, refresh_style_and_label: bool,
        remap: Option<&dyn Fn(usize) -> Option<usize>>,
    ) {
        if remap.is_some() {
            // Public offsets have changed, including when a replacement has
            // identical coordinates. Old input cannot address the new samples.
            self.point_source.addresses = self.point_source.addresses.wrapping_add(1);
        }
        let series = self.series.get(&id);
        for (points, provider) in [
            (&mut self.hovered_points, &self.hover_highlight_provider),
            (&mut self.picked_points, &self.pick_highlight_provider),
        ] {
            let reconcile = |point: PointId, retained: &mut RetainedPoint| {
                if point.series_id != id {
                    return Some(point);
                }
                let series = series?;
                let index = match remap {
                    Some(resolve) => resolve(point.point_index)?,
                    None => point.point_index,
                };
                if series.positions.get(index)?.map(f64::to_bits) != retained.sample.map(f64::to_bits) {
                    return None;
                }
                if (refresh_style_and_label || index != point.point_index)
                    && let (Some(provider), Some(view)) = (provider, &self.camera_bounds)
                {
                    *retained = RetainedPoint::from_series(
                        series, index, provider, view, self.x_axis_scale, self.y_axis_scale, retained.visit,
                    )?;
                }
                Some(PointId { point_index: index, ..point })
            };
            if remap.is_some() {
                // Reinsert in the original display order. Several moves can
                // reuse each other's old keys; perform them in a single pass.
                self.remapped_points.extend(points.drain(..).filter_map(|(old, mut retained)| {
                    let current = reconcile(old, &mut retained)?;
                    Some((current, retained))
                }));
                points.extend(self.remapped_points.drain(..));
            } else {
                points.retain(|id, retained| reconcile(*id, retained).is_some());
            }
        }
    }

    /// Handle a message sent to the plot widget.
    pub fn update(&mut self, msg: PlotUiMessage) {
        match msg {
            PlotUiMessage::ToggleLegend => {
                self.legend_collapsed = !self.legend_collapsed;
            }
            PlotUiMessage::ToggleControlsOverlay => {
                self.controls_overlay_open = !self.controls_overlay_open;
            }
            PlotUiMessage::ToggleSeriesVisibility(id) => {
                self.toggle_visibility(&id);
            }
            PlotUiMessage::RenderUpdate(payload) => {
                // Source validity governs the whole message; freshness only governs
                // replaceable view state, not explicit pick/clear-pick controls.
                if payload.view.source != self.view_source() {
                    return;
                }
                let fresh_view = payload.publication > self.accepted_publication;
                if fresh_view {
                    self.accepted_publication = payload.publication;
                    self.settled_view = Some(payload.view);
                    if self.camera_bounds != Some(payload.camera_bounds) {
                        self.camera_bounds = Some(payload.camera_bounds);
                        self.update_tooltip_positions();
                    }
                }

                match payload.hover_pick {
                    Some(HoverPickEvent::Hover(point_id)) if fresh_view => {
                        self.hovered_points.retain(|id, _| *id == point_id);
                        self.handle_hover_pick::<false>(point_id);
                    }
                    Some(HoverPickEvent::Pick(point_id)) => {
                        self.handle_hover_pick::<true>(point_id);
                    }
                    Some(HoverPickEvent::ClearHover) if fresh_view => {
                        self.hovered_points.clear();
                    }
                    Some(HoverPickEvent::ClearPick) => {
                        self.picked_points.clear();
                    }
                    _ => {}
                };
                if fresh_view {
                    self.cursor_ui = payload.cursor_position_ui;
                    self.x_ticks = payload.x_ticks;
                    self.y_ticks = payload.y_ticks;
                }
            }
        }
    }

    /// View the plot widget.
    pub fn view<'a>(&'a self) -> crate::Element<'a, PlotUiMessage> {
        self.shape_overlays_enabled.store(false, Ordering::Relaxed);
        self.view_with_shape_elements(std::iter::empty(), std::iter::empty(), |message| message, None, None)
    }

    /// Compose a caller-owned title with the existing legend and help above the plot.
    /// Expanded panels scroll within `max_panel_height`; they never cover plot data.
    pub fn view_with_header<'a, Message: 'a>(
        &'a self,
        title: Element<'a, Message>,
        primary: Option<ShapeId>,
        max_panel_height: f32,
        point_hint: PointHint<'a>,
        map_plot: impl Fn(PlotUiMessage) -> Message + Copy + 'a,
    ) -> Element<'a, Message> {
        self.shape_overlays_enabled.store(false, Ordering::Relaxed);
        self.view_with_shape_elements(std::iter::empty(), std::iter::empty(), map_plot,
            Some((title, primary, max_panel_height.max(0.0))), Some(point_hint))
    }

    /// View the plot widget with external Iced elements anchored to plot coordinates.
    pub fn view_with_shapes<'a, Message>(
        &'a self,
        shapes_bottom: impl Iterator<Item = plot_overlay::PlotOverlay<'a, Message>> + 'a,
        shapes_top: impl Iterator<Item = plot_overlay::PlotOverlay<'a, Message>> + 'a,
        map_plot: impl Fn(PlotUiMessage) -> Message + Copy + 'a,
    ) -> crate::Element<'a, Message>
    where
        Message: 'a,
    {
        self.shape_overlays_enabled.store(true, Ordering::Relaxed);

        let shapes_bottom = shapes_bottom.filter_map(|shape| self.view_shape_overlay(shape));
        let shapes_top = shapes_top.filter_map(|shape| self.view_shape_overlay(shape));
        self.view_with_shape_elements(shapes_bottom, shapes_top, map_plot, None, None)
    }

    fn view_with_shape_elements<'a, Message, MapPlot>(
        &'a self,
        shapes_bottom: impl Iterator<Item = Element<'a, Message>>,
        shapes_top: impl Iterator<Item = Element<'a, Message>>,
        map_plot: MapPlot,
        header: Option<(Element<'a, Message>, Option<ShapeId>, f32)>,
        point_hint: Option<PointHint<'a>>,
    ) -> crate::Element<'a, Message>
    where
        Message: 'a,
        MapPlot: Fn(PlotUiMessage) -> Message + Copy + 'a,
    {
        let labels = self.point_labels(point_hint).map(move |element| element.map(map_plot));
        let shapes_top = shapes_top.chain(labels);

        let inner_container = self.view_plot_area(shapes_bottom, shapes_top, map_plot);

        let legend = if self.legend_enabled && header.is_none() {
            legend::legend(self, self.legend_collapsed)
        } else {
            None
        };
        let has_legend = legend.is_some();

        let mut layers = Vec::new();
        layers.push(inner_container);
        if header.is_none() {
            layers.push(self.view_top_right_overlay(has_legend).map(map_plot));
        } else if let Some(caption) = self.view_cursor_overlay() {
            layers.push(container(caption.map(map_plot)).align_right(Length::Fill).into());
        }

        if let Some(legend) = legend {
            layers.push(container(legend.map(map_plot)).id(self.legend_control_id()).into());
        }

        let elements: Element<'a, Message> = stack(layers)
            .width(Length::Fill)
            .height(Length::Fill)
            .into();

        let plot: Element<'a, Message> = container(axes_labels::stack_with_labels(
            elements,
            self.view_tick_labels(true).map(|labels| labels.map(map_plot)).unwrap_or_else(|| container(widget::space()).height(Length::Fill).into()),
            self.view_tick_labels(false).map(|labels| labels.map(map_plot)).unwrap_or_else(|| container(widget::space()).width(Length::Fill).into()),
            self.tick_label_size,
            &self.x_axis_label,
            &self.y_axis_label,
            self.axis_label_size,
            self.compact_axes.map(|_| self.y_ticks.iter().map(|tick| tick.extent).fold(0.0, f32::max)),
            &self.style,
        ))
        .padding(if self.compact_axes.is_some() { 0.0 } else { 3.0 })
        .style(|theme: &Theme| self.update_style(theme).frame)
        .into();
        let Some((title, primary, max_panel_height)) = header else {
            return plot;
        };
        let mut content = widget::column![title].spacing(3.0);
        let has_legend = self.legend_enabled && self.legend_entries().next().is_some();
        let mut heading = widget::row![].spacing(4.0).align_y(Vertical::Center);
        let mut panels = widget::column![].spacing(4.0);
        let mut has_panel = false;
        if has_legend {
            heading = heading.push(legend::inline(self, primary).map(map_plot));
            if !self.legend_collapsed {
                panels = panels.push(container(legend::entries(self).map(map_plot))
                    .padding(4.0).style(|theme| self.update_style(theme).legend));
                has_panel = true;
            }
        }
        if let Some(help) = self.view_help_button() {
            heading = heading.push(help.map(map_plot));
        }
        if self.show_controls_help && let Some(help) = self.view_controls_overlay_panel(has_legend) {
            panels = panels.push(container(help.map(map_plot)).width(Length::FillPortion(1)));
            has_panel = true;
        }
        if has_legend || self.show_controls_help {
            content = content.push(heading);
        }
        if has_panel {
            content = content.push(self.controls.bounded_panel(
                format!("plot.panel.{}", self.instance_id), panels.into(), max_panel_height,
            ));
        }
        content.push(plot).width(Length::Fill).height(Length::Fill).into()
    }

    fn view_plot_area<'a, Message, MapPlot>(
        &'a self,
        shapes_bottom: impl Iterator<Item = Element<'a, Message>>,
        shapes_top: impl Iterator<Item = Element<'a, Message>>,
        map_plot: MapPlot,
    ) -> Element<'a, Message>
    where
        Message: 'a,
        MapPlot: Fn(PlotUiMessage) -> Message + Copy + 'a,
    {
        let plot: Element<'a, PlotUiMessage> = match self.render_strategy {
            PlotRenderStrategy::Shader => widget::shader(self)
                .width(Length::Fill)
                .height(Length::Fill)
                .into(),
            #[cfg(feature = "canvas")]
            PlotRenderStrategy::Canvas => widget::canvas(self)
                .width(Length::Fill)
                .height(Length::Fill)
                .into(),
        };
        let plot = plot.map(map_plot);

        let plot_layers = shapes_bottom.chain(std::iter::once(plot)).chain(shapes_top);

        container(stack(plot_layers).width(Length::Fill).height(Length::Fill))
            .id(self.plot_area_control_id())
            .clip(true)
            .padding(Self::CONTENT_PADDING)
            .style(|theme: &Theme| self.update_style(theme).plot_area)
            .into()
    }

    fn view_shape_overlay<'a, Message>(
        &'a self,
        shape: plot_overlay::PlotOverlay<'a, Message>,
    ) -> Option<Element<'a, Message>>
    where
        Message: 'a,
    {
        let camera_bounds = self.camera_bounds.as_ref()?;
        let mut screen_xy = Self::world_to_screen_position_unclipped(
            shape.anchor_position,
            camera_bounds,
            self.x_axis_scale,
            self.y_axis_scale,
            &shape.anchor_position_transform,
        )?;
        screen_xy[0] += shape.anchor_offset[0];
        screen_xy[1] -= shape.anchor_offset[1];

        Some(plot_overlay::positioned_overlay(
            shape.element,
            screen_xy,
            shape.align_to_anchor_horizontal,
            shape.align_to_anchor_vertical,
        ))
    }

    /// Enable or disable autoscaling on updates (default: enabled)
    pub fn autoscale_on_updates(&mut self, enabled: bool) {
        self.autoscale_on_updates = enabled;
    }

    /// Use the visible world-Y 5th/95th percentile ranks for automatic Y bounds.
    /// This never changes data, picking, X bounds, or explicit axis limits.
    pub fn set_ignore_y_outliers(&mut self, enabled: bool) {
        self.ignore_y_outliers = enabled;
    }

    /// Set hover radius in logical pixels for picking markers (default: 8 px)
    pub fn hover_radius_px(&mut self, radius: f32) {
        self.hover_radius_px = radius.max(0.0);
    }

    /// Set a custom highlighter for picked point.
    pub fn set_pick_highlight_provider(&mut self, provider: HighlightPointProvider) {
        self.pick_highlight_provider = Some(provider);
    }

    /// Set a custom highlighter for hovered point.
    pub fn set_hover_highlight_provider(&mut self, provider: HighlightPointProvider) {
        self.hover_highlight_provider = Some(provider);
    }

    /// Enable or disable the small cursor-position overlay shown in the
    /// lower-left corner of the plot. Disabled by default.
    pub fn set_cursor_overlay(&mut self, enabled: bool) {
        self.cursor_overlay = enabled;
    }

    /// Provide a custom formatter for the cursor overlay. Called with
    /// (x, y) world coordinates and should return the formatted string.
    pub fn set_cursor_provider(&mut self, provider: CursorProvider) {
        self.cursor_provider = Some(provider);
    }

    /// Enable or disable crosshairs that follow the cursor position.
    pub fn set_crosshairs(&mut self, enabled: bool) {
        self.crosshairs_enabled = enabled;
    }

    /// Set the rendering strategy used by the plot.
    pub fn set_render_strategy(&mut self, strategy: PlotRenderStrategy) {
        self.render_strategy = strategy;
        #[cfg(feature = "canvas")]
        {
            self.canvas_caches.static_layer.clear();
            self.canvas_caches.overlay_layer.clear();
        }
    }

    /// Set full interaction controls behavior for the plot.
    pub fn set_controls(&mut self, controls: PlotControls) {
        self.controls = controls;
    }

    /// Get the full interaction controls behavior for the plot.
    pub fn get_controls(&self) -> &PlotControls {
        &self.controls
    }

    /// Get the mutable full interaction controls behavior for the plot.
    pub fn get_controls_mut(&mut self) -> &mut PlotControls {
        &mut self.controls
    }

    /// Enable or disable point highlighting while hovering.
    pub fn set_highlight_on_hover(&mut self, enabled: bool) {
        self.highlight_on_hover = enabled;
    }

    /// Return whether point highlighting while hovering is enabled.
    pub fn highlight_on_hover(&self) -> bool {
        self.highlight_on_hover
    }

    /// Enable or disable the in-canvas controls/help UI (`?` button + panel).
    pub fn set_controls_help(&mut self, enabled: bool) {
        self.show_controls_help = enabled;
    }

    /// Return whether the in-canvas controls/help UI is enabled.
    pub fn controls_help_enabled(&self) -> bool {
        self.show_controls_help
    }

    /// Use compact numeric axes, optionally restricting X ticks to integers.
    /// Automatic fits leave room for visible pixel markers in short plots.
    pub fn set_compact_axes(&mut self, integer_x: bool) {
        if self.compact_axes != Some(integer_x) {
            self.compact_axes = Some(integer_x);
            self.data_version = self.data_version.wrapping_add(1);
        }
    }

    /// Set a custom formatter for the x-axis tick labels.
    /// The formatter receives a GridMark (containing the tick value and step size)
    /// and the current visible range on the x-axis.
    pub fn set_x_axis_formatter(&mut self, formatter: TickFormatter) {
        self.x_axis_formatter = Some(formatter);
    }

    /// Set a custom formatter for the y-axis tick labels.
    /// The formatter receives a GridMark (containing the tick value and step size)
    /// and the current visible range on the y-axis.
    pub fn set_y_axis_formatter(&mut self, formatter: TickFormatter) {
        self.y_axis_formatter = Some(formatter);
    }

    /// Set a custom tick producer for generating tick positions along both axes.
    pub fn set_x_tick_producer(&mut self, producer: TickProducer) {
        self.x_tick_producer = Some(producer);
        self.data_version = self.data_version.wrapping_add(1);
    }

    /// Set a custom tick producer for generating tick positions along the y-axis.
    pub fn set_y_tick_producer(&mut self, producer: TickProducer) {
        self.y_tick_producer = Some(producer);
        self.data_version = self.data_version.wrapping_add(1);
    }

    /// Set the positions of an existing series.
    pub fn set_series_positions(&mut self, id: &ShapeId, positions: &[[f64; 2]]) {
        self.set_series_projection(id, positions, None);
    }

    /// Replace a series projection. When observation offsets change, the
    /// resolver maps an old offset to the same observation's current offset.
    pub fn set_series_projection(
        &mut self, id: &ShapeId, positions: &[[f64; 2]], remap: Option<&dyn Fn(usize) -> Option<usize>>,
    ) {
        let Some(series) = self.series.get_mut(id) else { return; };
        // Bit identity recognizes retained NaN gap markers. Changes of
        // observation identity alone keep the buffers and camera in place.
        let same_geometry = series.positions.len() == positions.len()
            && same_positions(&series.positions, positions.iter());
        if !same_geometry {
            series.positions.clear();
            series.positions.extend_from_slice(positions);
            if let Some(colors) = &mut series.point_colors
                && colors.len() != series.positions.len()
            {
                colors.resize(series.positions.len(), series.color);
            }
            self.data_version += 1;
        }
        if !same_geometry || remap.is_some() {
            self.reconcile_series_points(*id, false, remap);
        }
    }

    /// Append new points to an existing series, dropping the oldest points so
    /// the series never exceeds `cap` points (`cap == 0` means unbounded).
    ///
    /// Intended for streaming telemetry: callers push only the freshly
    /// arrived samples instead of rebuilding and re-setting the full window
    /// on every update. Non-finite points (e.g. `[x, f64::NAN]`) are allowed
    /// and render as gaps in line series.
    pub fn append_series_points(&mut self, id: &ShapeId, points: &[[f64; 2]], cap: usize) {
        if points.is_empty() {
            return;
        }
        let Some(series) = self.series.get_mut(id) else { return; };
        let old_len = series.positions.len();
        let excess = if cap == 0 { 0 } else { (old_len + points.len()).saturating_sub(cap) };
        let same_geometry = cap > 0 && old_len == cap
            && same_positions(&series.positions, series.positions.iter().chain(points).skip(excess))
            && series.point_colors.as_ref().is_none_or(|colors| colors.iter().eq(
                colors.iter().chain(std::iter::repeat_n(&series.color, points.len())).skip(excess),
            ));
        if !same_geometry {
            series.positions.extend_from_slice(points);
            // Extend colors and drain the same prefix as their coordinates.
            if let Some(colors) = &mut series.point_colors {
                colors.resize(series.positions.len(), series.color);
            }
            if excess > 0 {
                series.positions.drain(..excess);
                if let Some(colors) = &mut series.point_colors {
                    colors.drain(..excess);
                }
            }
            self.data_version += 1;
        }
        if excess > 0 {
            self.reconcile_series_points(*id, false, Some(&|old| old.checked_sub(excess)));
        }
    }

    /// Set per-point colors for an existing series.
    pub fn set_series_point_colors(&mut self, id: &ShapeId, mut colors: Vec<Color>) {
        if let Some(series) = self.series.get_mut(id) {
            if colors.len() != series.positions.len() {
                colors.resize(series.positions.len(), series.color);
            }
            series.point_colors = Some(colors);
            self.reconcile_series_points(*id, true, None);
            self.data_version += 1;
        }
    }

    pub(crate) fn legend_entries(&self) -> impl Iterator<Item = LegendEntry<'_>> {
        self.series.iter()
            .filter(|(_, s)| !s.positions.is_empty() && (s.marker_style.is_some() || s.line_style.is_some()))
            .map(|(&id, s)| (id, s.label.as_deref(), s.display_color()))
            .chain(self.vlines.iter().map(|(&id, s)| (id, s.label.as_deref(), s.color)))
            .chain(self.hlines.iter().map(|(&id, s)| (id, s.label.as_deref(), s.color)))
            .chain(self.fills.iter().map(|(&id, s)| (id, s.label.as_deref(), s.color)))
            .filter_map(|(id, label, color)| Some(LegendEntry {
                id,
                label: label.filter(|name| !name.is_empty())?,
                color,
                hidden: self.hidden_shapes.contains(&id),
            }))
    }

    fn point_labels<'a>(
        &'a self,
        factory: Option<PointHint<'a>>,
    ) -> impl Iterator<Item = Element<'a, PlotUiMessage>> {
        self.visible_point_entries().filter_map(move |(pinned, point)| {
            self.view_point_hint(point, pinned, factory)
        })
    }

    fn view_point_hint<'a>(
        &'a self,
        point: &'a RetainedPoint,
        pinned: bool,
        factory: Option<PointHint<'a>>,
    ) -> Option<Element<'a, PlotUiMessage>> {
        let payload = point.tooltip.as_ref()?;
        let anchor = payload.screen_xy?;
        let (camera, bounds) = self.camera_bounds.as_ref()?;
        let marker_size = point.marker.marker_style.map_or(0.0, |marker| marker.size.to_px(camera, bounds));
        let diameter = (2.0 * self.hover_radius_px + marker_size).max(1.0);
        let hit = widget::space().width(diameter).height(diameter).into();
        let label = widget::text(payload.text.as_str())
            .size(14)
            .wrapping(widget::text::Wrapping::WordOrGlyph)
            .into();
        let hint = match factory {
            Some(make) => make(hit, label),
            None => widget::tooltip(hit, label, widget::tooltip::Position::Top)
                .gap(4)
                .padding(6)
                .style(|theme| self.update_style(theme).tooltip),
        };
        // A fresh point starts a fresh visit. The shader and independently picked
        // points keep their own trees when a hovered point changes.
        let key = (point.visit, pinned);
        let target = widget::keyed_column([(key, hint.pinned(pinned).into())]);
        Some(plot_overlay::positioned_overlay(
            target.into(), anchor, Horizontal::Center, Vertical::Center,
        ))
    }

    fn view_cursor_overlay(&self) -> Option<Element<'_, PlotUiMessage>> {
        if !self.cursor_overlay {
            return None;
        }

        let Some(payload) = &self.cursor_ui else {
            return None;
        };

        let bubble = container(widget::text(payload.text.as_str()).size(12.0))
            .padding(6.0)
            .style(|theme| self.update_style(theme).cursor_overlay);

        Some(bubble.into())
    }

    fn view_help_button(&self) -> Option<Element<'_, PlotUiMessage>> {
        self.show_controls_help.then(|| {
            let help_label = if self.controls_overlay_open { "×" } else { "?" };
            widget::button(widget::text(help_label).size(12.0).center())
                .padding(0.0)
                .width(18.0)
                .height(18.0)
                .style(iced_fluent_theme::button::rounded::subtle)
                .id(self.help_control_id())
                .focusable()
                .accessible_name("Plot controls")
                .on_press(PlotUiMessage::ToggleControlsOverlay)
                .into()
        })
    }

    fn view_top_right_overlay(&self, has_legend: bool) -> Element<'_, PlotUiMessage> {
        let help_btn = self.view_help_button();

        let top_row = widget::row![self.view_cursor_overlay(), help_btn].spacing(6.0);
        let col = widget::column![top_row, self.view_controls_overlay_panel(has_legend)]
            .spacing(6.0)
            .width(Length::Shrink)
            .height(Length::Shrink)
            .align_x(Horizontal::Right);

        container(col)
            .width(Length::Fill)
            .height(Length::Fill)
            .padding(Padding {
                top: 4.0,
                right: 4.0,
                ..Padding::ZERO
            })
            .align_x(Horizontal::Right)
            .align_y(Vertical::Top)
            .style(container::transparent)
            .into()
    }

    fn view_controls_overlay_panel(&self, has_legend: bool) -> Option<Element<'_, PlotUiMessage>> {
        if !self.controls_overlay_open {
            return None;
        }

        Some(
            container(self.controls.view_controls_overlay_panel(has_legend))
                .padding(8.0)
                .style(|theme| self.update_style(theme).controls_panel)
                .into(),
        )
    }

    fn view_tick_labels(&self, y_axis: bool) -> Option<Element<'_, PlotUiMessage>> {
        use std::borrow::Cow;
        let (_, bounds) = self.camera_bounds?;
        let (ticks, formatter) = if y_axis {
            (&self.y_ticks, self.y_axis_formatter.as_ref()?)
        } else {
            (&self.x_ticks, self.x_axis_formatter.as_ref()?)
        };
        if ticks.is_empty() { return None; }
        let size = self.tick_label_size;
        let mut labels = Vec::with_capacity(ticks.len());
        for tick in ticks.iter() {
            let label = tick.label.as_deref().map(Cow::Borrowed)
                .unwrap_or_else(|| Cow::Owned(formatter(tick.tick)));
            let width = if tick.extent > 0.0 { tick.extent } else { ticks::label_width(&label, size) };
            let text = widget::text(label).size(size).wrapping(widget::text::Wrapping::None)
                .style(|theme| widget::text::Style { color: Some((self.style)(theme).tick_label_color) });
            let offset = |extent: f32, available: f32| Self::CONTENT_PADDING
                + (tick.screen_pos - extent * 0.5).clamp(0.0, (available - extent).max(0.0));
            let label = if y_axis {
                container(text)
                    .padding(padding::top(offset((size * 1.3).ceil(), bounds.height)))
                    .align_x(Horizontal::Right)
            } else {
                container(text.width(width).align_x(Horizontal::Center))
                    .padding(padding::left(offset(width, bounds.width)))
                    .align_y(Vertical::Bottom)
            };
            labels.push(label.width(Length::Fill).height(Length::Fill).style(container::transparent).into());
        }
        Some(stack(labels).into())
    }

    pub(crate) fn visible_highlighted_points(
        &self,
    ) -> impl Iterator<Item = std::borrow::Cow<'_, HighlightPoint>> {
        self.visible_point_entries().map(move |(_, entry)| self.active_marker(entry))
    }

    fn active_marker<'a>(&self, entry: &'a RetainedPoint) -> std::borrow::Cow<'a, HighlightPoint> {
        let mut marker = std::borrow::Cow::Borrowed(&entry.marker);
        if entry.follows_palette {
            let color = self.series[&entry.visit.start.series_id].display_color();
            if color != marker.color { marker.to_mut().color = color; }
        }
        marker
    }

    fn visible_point_entries(
        &self,
    ) -> impl Iterator<Item = (bool, &RetainedPoint)> {
        [(&self.hovered_points, false), (&self.picked_points, true)]
            .into_iter()
            .flat_map(move |(points, pinned)| {
                points.iter().filter_map(move |(id, entry)| {
                    (!self.hidden_shapes.contains(&id.series_id)).then_some((pinned, entry))
                })
            })
    }

    fn toggle_visibility(&mut self, id: &ShapeId) {
        let exists = self.series.contains_key(id)
            || self.fills.contains_key(id)
            || self.vlines.contains_key(id)
            || self.hlines.contains_key(id);

        if !exists {
            return;
        }
        if self.vlines.contains_key(id) || self.hlines.contains_key(id) {
            self.reference_version = self.reference_version.wrapping_add(1);
        }
        // toggle the visibility of the shape
        if !self.hidden_shapes.remove(id) {
            self.hidden_shapes.insert(*id);
        }
        self.data_version += 1;
    }

    fn is_fill_endpoint_available(&self, id: ShapeId) -> bool {
        self.series.contains_key(&id)
            || self.vlines.contains_key(&id)
            || self.hlines.contains_key(&id)
    }

    fn shape_uses_axes_transform(&self, id: ShapeId) -> bool {
        self.series
            .get(&id)
            .map(|series| &series.transform)
            .is_some_and(PositionTransform::uses_axes_coordinates)
            || self
                .vlines
                .get(&id)
                .and_then(|vline| vline.transform.as_ref())
                .is_some_and(|transform| transform.uses_axes_coordinates())
            || self
                .hlines
                .get(&id)
                .and_then(|hline| hline.transform.as_ref())
                .is_some_and(|transform| transform.uses_axes_coordinates())
    }

    fn has_visible_dynamic_geometry_transforms(&self) -> bool {
        self.series.iter().any(|(id, series)| {
            !self.hidden_shapes.contains(id) && series.transform.uses_axes_coordinates()
        }) || self.fills.iter().any(|(id, fill)| {
            !self.hidden_shapes.contains(id)
                && !self.hidden_shapes.contains(&fill.begin)
                && !self.hidden_shapes.contains(&fill.end)
                && (self.shape_uses_axes_transform(fill.begin)
                    || self.shape_uses_axes_transform(fill.end))
        })
    }
}

#[doc(hidden)]
pub struct Primitive {
    instance_id: u64,
    plot_widget: PlotState,
}

impl std::fmt::Debug for Primitive {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Primitive")
            .field("instance_id", &self.instance_id)
            .finish_non_exhaustive()
    }
}

#[derive(Default, Debug)]
struct UpdateEffects {
    needs_redraw: bool,
    hover_pick: Option<HoverPickEvent>,
    drag_event: Option<DragEvent>,
    cursor_ui: Option<Arc<CursorPositionUiPayload>>,
    clear_cursor_position: bool,
    /// Request publishing `camera_bounds` even when ticks didn't change.
    /// This keeps overlays in sync when tick producers are disabled.
    publish_camera_bounds: bool,
}

#[derive(Default, Debug)]
struct CanvasInvalidation {
    static_layer: bool,
    overlay_layer: bool,
}

impl CanvasInvalidation {
    fn static_layer(&mut self) {
        self.static_layer = true;
    }

    fn overlay_layer(&mut self) {
        self.overlay_layer = true;
    }

    fn all(&mut self) {
        self.static_layer = true;
        self.overlay_layer = true;
    }

    fn apply(self, widget: &PlotWidget) {
        if self.static_layer {
            invalidate_static_canvas(widget);
        }
        if self.overlay_layer {
            invalidate_overlay_canvas(widget);
        }
    }
}

fn widget_has_any_tooltips(widget: &PlotWidget) -> bool {
    widget
        .hovered_points
        .values()
        .chain(widget.picked_points.values())
        .any(|point| point.tooltip.is_some())
}

fn widget_needs_camera_bounds(widget: &PlotWidget) -> bool {
    widget_has_any_tooltips(widget) || widget.shape_overlays_enabled.load(Ordering::Relaxed)
}

fn clear_hover_effect(widget: &PlotWidget, state: &mut PlotState, effects: &mut UpdateEffects) {
    let should_clear_hover =
        state.picking.last_hover_cache.is_some() || !widget.hovered_points.is_empty();

    if effects.hover_pick.is_none() && should_clear_hover {
        state.picking.last_hover_cache = None;
        effects.hover_pick = Some(HoverPickEvent::ClearHover);
    }
}

fn maybe_submit_hover_request(
    widget: &PlotWidget,
    state: &mut PlotState,
    effects: &mut UpdateEffects,
) {
    if !state.hover_enabled || state.pan.active || state.selection.active {
        return;
    }
    if !state.cursor_inside() {
        clear_hover_effect(widget, state, effects);
        return;
    }

    if effects.hover_pick.is_some() {
        return;
    }

    let PlotState {
        picking: pick_state,
        cursor_position,
        hover_radius_px,
        points,
        series,
        camera,
        bounds,
        ..
    } = state;
    let force_cpu_picking = widget.render_strategy.force_cpu_picking();

    match pick_state.request_hover(
        widget.instance_id,
        *cursor_position,
        *hover_radius_px,
        force_cpu_picking,
        points.as_ref(),
        series.as_ref(),
        camera,
        bounds,
        |pid| widget.valid_point_id(pid),
    ) {
        picking::HoverRequest::CpuHit(point) => {
            effects.hover_pick = Some(HoverPickEvent::Hover(point));
        }
        picking::HoverRequest::CpuMiss => {
            clear_hover_effect(widget, state, effects);
        }
        picking::HoverRequest::RequestedGpu => {
            // Keep drawing until the result arrives.
            effects.needs_redraw = true;
        }
    }
}

fn update_cursor_caption(
    widget: &PlotWidget,
    state: &mut PlotState,
    event: &iced::Event,
    cursor: mouse::Cursor,
    effects: &mut UpdateEffects,
) -> CaptionView {
    let view = CaptionView { source: widget.view_source(), camera_bounds: (state.camera, state.bounds) };
    // Copy only immutable ownership under the lock. Formatting and user providers
    // run after it releases, and only after the event's final camera has settled.
    let (previous_view, previous_caption) = {
        let pending = widget.pending_caption.lock().unwrap();
        if let Some((view, _, caption)) = pending.as_ref()
            .filter(|(_, publication, _)| *publication > widget.accepted_publication)
        {
            (Some(*view), caption.clone())
        } else {
            (widget.settled_view.zip(widget.camera_bounds).map(|(settled, camera_bounds)|
                CaptionView { source: settled.source, camera_bounds }), widget.cursor_ui.clone())
        }
    };
    let left = matches!(event, iced::Event::Mouse(mouse::Event::CursorLeft));
    let moved = matches!(event, iced::Event::Mouse(mouse::Event::CursorMoved { .. }));
    if previous_view == Some(view) && !(widget.cursor_overlay && (left || moved)) {
        state.cursor_caption = previous_caption;
        return view;
    }
    let caption = if widget.cursor_overlay && !left {
        state.available_cursor_local_position_inside(cursor).and_then(|position| {
            let viewport = Vec2::new(state.bounds.width, state.bounds.height);
            let plot = state.camera.screen_to_world(
                DVec2::new(position.x as f64, position.y as f64),
                DVec2::new(viewport.x as f64, viewport.y as f64),
            );
            let world = plot_point_to_data([plot.x, plot.y], widget.x_axis_scale, widget.y_axis_scale)?;
            let text = if let Some(provider) = &widget.cursor_provider {
                provider(world[0], world[1])
            } else {
                format!("{:.4}, {:.4}", world[0], world[1])
            };
            Some(Arc::new(CursorPositionUiPayload { x: world[0], y: world[1], text }))
        })
    } else {
        None
    };
    effects.clear_cursor_position = previous_caption.is_some() && caption.is_none();
    effects.cursor_ui = caption.clone();
    state.cursor_caption = caption;
    view
}

fn invalidate_static_canvas(widget: &PlotWidget) {
    _ = widget;
    #[cfg(feature = "canvas")]
    {
        widget.canvas_caches.static_layer.clear();
    }
}

fn invalidate_overlay_canvas(widget: &PlotWidget) {
    _ = widget;
    #[cfg(feature = "canvas")]
    {
        widget.canvas_caches.overlay_layer.clear();
    }
}

fn consume_gpu_pick_results(
    widget: &PlotWidget,
    state: &mut PlotState,
    effects: &mut UpdateEffects,
) {
    if !(state.hover_enabled || state.pick_enabled)
        || state.points.len() < picking::CPU_PICK_THRESHOLD
    {
        return;
    }

    if effects.hover_pick.is_some() {
        return;
    }

    match state
        .picking
        .consume_gpu_result(widget.instance_id, |pid| widget.valid_point_id(pid))
    {
        Some(picking::GpuResultEvent::Pick(point)) => {
            effects.hover_pick = Some(HoverPickEvent::Pick(point));
        }
        Some(picking::GpuResultEvent::Hover(point)) => {
            effects.hover_pick = Some(HoverPickEvent::Hover(point));
        }
        Some(picking::GpuResultEvent::HoverMiss) => {
            clear_hover_effect(widget, state, effects);
        }
        None => {}
    }
}

fn update_ticks_for_publication(
    widget: &PlotWidget,
    state: &mut PlotState,
    effects: &mut UpdateEffects,
    first_time_widget_view: bool,
) -> bool {
    if !effects.needs_redraw {
        return false;
    }

    let old_x = state.x_ticks.clone();
    let old_y = state.y_ticks.clone();
    state.update_ticks(widget);

    let ticks_changed = first_time_widget_view || state.x_ticks != old_x || state.y_ticks != old_y;

    // If tick producers are disabled, ticks might never change. Still publish camera/bounds
    // when overlays need them so screen-space positions stay in sync.
    if !ticks_changed
        && widget_needs_camera_bounds(widget)
        && widget.camera_bounds != Some((state.camera, state.bounds))
    {
        effects.publish_camera_bounds = true;
    }

    ticks_changed
}

fn update_plot_program<const IS_CANVAS: bool>(
    widget: &PlotWidget,
    state: &mut PlotState,
    event: &iced::Event,
    bounds: Rectangle,
    cursor: mouse::Cursor,
) -> Option<shader::Action<PlotUiMessage>> {
    let mut effects = UpdateEffects::default();
    let mut invalidation = CanvasInvalidation::default();
    let prev_camera = state.camera;
    let prev_bounds = state.bounds;

    // Keep these in sync early, since other phases depend on them.
    state.bounds = bounds;
    state.hover_enabled = widget.highlight_on_hover
        && (widget.hover_highlight_provider.is_some() || widget.pick_highlight_provider.is_some());
    state.pick_enabled = widget.controls.has_pick_action();
    state.hover_radius_px = widget.hover_radius_px;
    state.crosshairs_enabled = widget.crosshairs_enabled;

    if IS_CANVAS {
        let grid_style = widget.cached_style().grid;
        if state.grid_style != grid_style {
            state.grid_style = grid_style;
            effects.needs_redraw = true;
            invalidation.static_layer();
        }
    }

    // Sync highlight overlay data without rebuilding plot geometry.
    if state.sync_highlighted_points_from_widget(widget) {
        effects.needs_redraw = true;
        invalidation.overlay_layer();
    }

    let instance_switched = state.source_instance_id != Some(widget.instance_id);
    let first_time_widget_view = instance_switched && widget.settled_view.is_none();
    // Compare configuration to the camera's source, never to a fresh tree's defaults.
    let previous_source = if instance_switched {
        widget.settled_view.map(|view| view.source)
    } else {
        Some(ViewSource { instance: widget.instance_id, point_source: state.point_source, data: state.data_src_version,
            x_lim: state.x_lim, y_lim: state.y_lim,
            x_scale: state.x_axis_scale, y_scale: state.y_axis_scale,
            ignore_y_outliers: state.ignore_y_outliers })
    };
    let source = widget.view_source();

    let data_changed = previous_source.is_none_or(|previous| previous.data != source.data);
    let limits_changed = previous_source.is_some_and(|previous|
        previous.x_lim != source.x_lim || previous.y_lim != source.y_lim
        || previous.x_scale != source.x_scale || previous.y_scale != source.y_scale);

    let outlier_changed = previous_source.is_some_and(|previous|
        previous.ignore_y_outliers != source.ignore_y_outliers);

    let point_source_changed = state.point_source != widget.point_source;
    if instance_switched || state.point_source.dataset != widget.point_source.dataset {
        state.reset_pointer_interaction();
    } else if point_source_changed {
        state.reset_click();
    }
    state.point_source = widget.point_source;
    if instance_switched {
        // Keep projection origin/counters and GPU settlement in their existing
        // owners. Only transient pointer state is discarded on chart replacement.
        state.modifiers = keyboard::Modifiers::default();
        state.x_link_version = 0;
        state.y_link_version = 0;
        state.prev_data_max_x = None;
        state.prev_last_point_y = None;
        state.follow_reset_seen = widget.follow_reset_counter;
        if let Some((camera, _)) = widget.camera_bounds { state.camera = camera; }
        if let Some(view) = widget.settled_view {
            state.prev_data_max_x = view.prev_data_max_x;
            state.prev_last_point_y = view.prev_last_point_y;
            state.follow_reset_seen = view.follow_reset_seen;
        }
    }

    let projection_changed = widget.data_version != state.data_src_version || instance_switched;
    if !projection_changed && matches!(event, iced::Event::Window(iced::window::Event::RedrawRequested(_)))
        && state.sync_paint(widget) {
        effects.needs_redraw = true;
        invalidation.static_layer();
    }
    if projection_changed {
        state.rebuild_from_widget(widget);
    } else if point_source_changed {
        // Keep the unchanged geometry and ID map; reject their old requests.
        state.picking.retire_hits(widget.instance_id);
        effects.publish_camera_bounds = true;
        effects.needs_redraw = true;
        invalidation.overlay_layer();
    }
    if projection_changed || point_source_changed {
        if let Some(position) = state.available_cursor_local_position_inside(cursor) {
            state.cursor_position = position;
            maybe_submit_hover_request(widget, state, &mut effects);
        } else {
            clear_hover_effect(widget, state, &mut effects);
        }
    }
    if projection_changed || limits_changed || outlier_changed {
        if !projection_changed {
            // Limits affect the view, not ordinary series geometry or picking custody.
            state.x_lim = widget.x_lim;
            state.y_lim = widget.y_lim;
            if outlier_changed {
                state.sync_y_autoscale(widget);
            }
        }

        if first_time_widget_view || limits_changed || (data_changed && widget.autoscale_on_updates) {
            state.autoscale(!first_time_widget_view);
        } else if outlier_changed || (data_changed && widget.autoscale_y_on_updates) {
            state.autoscale_y_only();
        }

        if data_changed && widget.follow_right_edge && !widget.autoscale_on_updates {
            if state.follow_reset_seen != widget.follow_reset_counter {
                state.prev_data_max_x = None;
                state.prev_last_point_y = None;
                state.follow_reset_seen = widget.follow_reset_counter;
            }
            if let Some(data_max) = state.data_max {
                if let Some(prev_x) = state.prev_data_max_x {
                    state.camera.position.x += data_max.x - prev_x;
                }
                state.prev_data_max_x = Some(data_max.x);
            }
            if let Some(last_y) = state.last_point_y {
                if let Some(prev_y) = state.prev_last_point_y {
                    state.camera.position.y += last_y - prev_y;
                }
                state.prev_last_point_y = Some(last_y);
            }
        }

        // Even an unchanged numerical camera must publish the source it now represents.
        effects.publish_camera_bounds = true;
        effects.needs_redraw = true;
        invalidation.all();
    }

    // Check if axis links have been updated by other plots.
    if let Some(ref link) = state.x_axis_link {
        let link_version = link.version();
        if link_version != state.x_link_version {
            let (position, half_extent, version) = link.get();
            state.camera.position.x = position;
            state.camera.half_extents.x = half_extent;
            state.x_link_version = version;
            effects.needs_redraw = true;
            invalidation.all();
        }
    }
    if let Some(ref link) = state.y_axis_link {
        let link_version = link.version();
        if link_version != state.y_link_version {
            let (position, half_extent, version) = link.get();
            state.camera.position.y = position;
            state.camera.half_extents.y = half_extent;
            state.y_link_version = version;
            effects.needs_redraw = true;
            invalidation.all();
        }
    }

    match event {
        iced::Event::Mouse(mouse_event) => {
            let mouse_redraw = state.handle_mouse_event(
                *mouse_event,
                cursor,
                widget,
                &mut effects.hover_pick,
                &mut effects.drag_event,
            );
            effects.needs_redraw |= mouse_redraw;
            if mouse_redraw {
                invalidation.overlay_layer();
            }

            match mouse_event {
                iced::mouse::Event::CursorMoved { .. } => {
                    if state.available_cursor_is_inside(cursor) {
                        maybe_submit_hover_request(widget, state, &mut effects);
                    } else {
                        clear_hover_effect(widget, state, &mut effects);
                    }
                    invalidation.overlay_layer();
                }
                iced::mouse::Event::CursorLeft => {
                    clear_hover_effect(widget, state, &mut effects);
                    invalidation.overlay_layer();
                }
                _ => {}
            }
        }
        iced::Event::Keyboard(keyboard_event) => {
            if let keyboard::Event::KeyPressed { key, .. } = keyboard_event
                && state.available_cursor_is_inside(cursor)
                && widget.controls.key_action(key) == Some(KeyAction::ClearPick)
            {
                effects.hover_pick = Some(HoverPickEvent::ClearPick);
                invalidation.overlay_layer();
            }
            effects.needs_redraw |= state.handle_keyboard_event(keyboard_event, widget, cursor);
        }
        iced::Event::Window(iced::window::Event::Unfocused) => {
            state.modifiers = keyboard::Modifiers::default();
        }
        _ => {}
    }

    if let Some(aspect) = widget.data_aspect
        && apply_data_aspect(&mut state.camera, &state.bounds, aspect)
    {
        effects.needs_redraw = true;
        invalidation.all();
    }

    if (state.camera != prev_camera || state.bounds != prev_bounds)
        && widget.has_visible_dynamic_geometry_transforms()
    {
        state.rebuild_from_widget(widget);
        effects.needs_redraw = true;
        invalidation.all();
    }

    // Hover/pick highlight mask boxes are baked in clip space. Rebuild them through the
    // existing highlight_version path whenever camera or viewport bounds change.
    if !state.highlighted_points.is_empty()
        && (state.camera != prev_camera || state.bounds != prev_bounds)
    {
        state.highlight_version = state.highlight_version.wrapping_add(1);
        effects.needs_redraw = true;
        invalidation.overlay_layer();
    }

    if state.camera != prev_camera || state.bounds != prev_bounds {
        effects.needs_redraw = true;
        effects.publish_camera_bounds = true;
        invalidation.all();
    }

    let had_hover_pick = effects.hover_pick.is_some();
    // Process picking results after event handling (works for both mouse events and data updates).
    consume_gpu_pick_results(widget, state, &mut effects);
    if !had_hover_pick && effects.hover_pick.is_some() {
        invalidation.overlay_layer();
    }

    // Keep servicing both current logical requests and retained maps from an old projection.
    if !IS_CANVAS {
        effects.needs_redraw |= state.picking.has_outstanding_gpu_request();
    }

    let ticks_changed =
        update_ticks_for_publication(widget, state, &mut effects, first_time_widget_view);
    if ticks_changed {
        invalidation.static_layer();
    }

    let caption_view = update_cursor_caption(widget, state, event, cursor, &mut effects);

    let needs_publish = effects.hover_pick.is_some()
        || effects.drag_event.is_some()
        || effects.cursor_ui.is_some()
        || ticks_changed
        || effects.clear_cursor_position
        || effects.publish_camera_bounds;

    if IS_CANVAS {
        invalidation.apply(widget);
    }

    let action = if needs_publish {
        let publication = widget.next_publication.fetch_add(1, Ordering::Relaxed);
        *widget.pending_caption.lock().unwrap() = Some((caption_view, publication, state.cursor_caption.clone()));
        Some(shader::Action::publish(PlotUiMessage::RenderUpdate(
            PlotRenderUpdate {
                publication,
                view: SettledView { source,
                    prev_data_max_x: state.prev_data_max_x,
                    prev_last_point_y: state.prev_last_point_y,
                    follow_reset_seen: state.follow_reset_seen },
                hover_pick: effects.hover_pick,
                drag_event: effects.drag_event,
                clear_cursor_position: effects.clear_cursor_position,
                cursor_position_ui: state.cursor_caption.clone(),
                x_ticks: Arc::clone(&state.x_ticks),
                y_ticks: Arc::clone(&state.y_ticks),
                // Publish one coherent view even for cursor-only messages, so
                // reordered reductions never settle metadata without its camera.
                camera_bounds: (state.camera, state.bounds),
            },
        )))
    } else {
        effects.needs_redraw.then(shader::Action::request_redraw)
    };
    action.map(|action| {
        // A bound wheel gesture belongs to this plot, including when its
        // camera update also publishes a new retained view to the application.
        if matches!(event, iced::Event::Mouse(mouse::Event::WheelScrolled { .. }))
            && widget.controls.scroll_action(state.modifiers).is_some()
            && state.available_cursor_is_inside(cursor)
        {
            action.and_capture()
        } else {
            action
        }
    })
}

fn plot_mouse_interaction(state: &PlotState) -> Interaction {
    if state.pan.active {
        Interaction::Grabbing
    } else if state.selection.active {
        Interaction::Crosshair
    } else if state.picking.last_hover_cache.is_some() {
        Interaction::Pointer
    } else {
        Interaction::None
    }
}

impl shader::Program<PlotUiMessage> for PlotWidget {
    type State = PlotState;
    type Primitive = Primitive;

    fn draw(
        &self,
        state: &Self::State,
        _cursor: mouse::Cursor,
        _bounds: Rectangle,
    ) -> Self::Primitive {
        let mut plot_widget = state.clone();
        let style = self.cached_style();
        plot_widget.grid_style = style.grid;
        plot_widget.logical_pixels = style.logical_pixels;

        Primitive {
            instance_id: self.instance_id,
            plot_widget,
        }
    }
    fn update(
        &self,
        state: &mut Self::State,
        event: &iced::Event,
        bounds: Rectangle,
        cursor: mouse::Cursor,
    ) -> Option<shader::Action<PlotUiMessage>> {
        update_plot_program::<false>(self, state, event, bounds, cursor)
    }

    fn mouse_interaction(
        &self,
        state: &Self::State,
        _bounds: Rectangle,
        _cursor: mouse::Cursor,
    ) -> Interaction {
        plot_mouse_interaction(state)
    }
}

#[cfg(feature = "canvas")]
impl iced::widget::canvas::Program<PlotUiMessage, Theme> for PlotWidget {
    type State = PlotState;

    fn update(
        &self,
        state: &mut Self::State,
        event: &iced::Event,
        bounds: Rectangle,
        cursor: mouse::Cursor,
    ) -> Option<iced::widget::canvas::Action<PlotUiMessage>> {
        update_plot_program::<true>(self, state, event, bounds, cursor)
    }

    fn draw(
        &self,
        state: &Self::State,
        renderer: &iced::Renderer,
        _theme: &Theme,
        bounds: Rectangle,
        _cursor: mouse::Cursor,
    ) -> Vec<iced::widget::canvas::Geometry> {
        crate::plot_renderer::canvas::draw(renderer, &self.canvas_caches, state, bounds)
    }

    fn mouse_interaction(
        &self,
        state: &Self::State,
        _bounds: Rectangle,
        _cursor: mouse::Cursor,
    ) -> Interaction {
        plot_mouse_interaction(state)
    }
}

#[doc(hidden)]
pub struct PlotRendererState {
    renderers: HashMap<u64, PlotRenderer>,
    format: TextureFormat,
}

impl shader::Primitive for Primitive {
    type Pipeline = PlotRendererState;
    const SEPARATE_PASS: bool = crate::plot_renderer::MSAA_SAMPLE_COUNT > 1;

    fn prepare(
        &self,
        renderer_state: &mut Self::Pipeline,
        device: &iced::wgpu::Device,
        queue: &iced::wgpu::Queue,
        bounds: &Rectangle,
        viewport: &Viewport,
    ) {
        // Get or create renderer for this widget instance.
        let renderer = renderer_state
            .renderers
            .entry(self.instance_id)
            .or_insert_with(|| PlotRenderer::new(device, queue, renderer_state.format));
        renderer.prepare_frame(device, queue, viewport, bounds, &self.plot_widget);
        renderer.service_picking(self.instance_id, device, queue, &self.plot_widget);
    }

    /// Draws the plot inside iced's main surface render pass.
    ///
    /// The widget viewport and iced's physical scissor match the state
    /// `PlotRenderer::encode` establishes on its own passes. Drawing in-pass avoids per-plot render-pass
    /// fragmentation of the surface, which corrupted frames (vanishing text)
    /// on tile-based mobile GPUs. GPU picking is unaffected: it runs from
    /// `prepare` with its own encoder/submission.
    ///
    /// Only valid when the pipelines are single-sampled: iced's surface pass
    /// has sample count 1, so with MSAA pipelines (desktop, 4x) iced calls
    /// `render`, which draws into a dedicated
    /// MSAA offscreen target and composites the resolved texture.
    fn draw(
        &self,
        renderer_state: &Self::Pipeline,
        render_pass: &mut iced::wgpu::RenderPass<'_>,
        bounds: &Rectangle,
        _clip_bounds: &Rectangle<u32>,
        _resources: &mut shader::Resources,
    ) -> bool {
        if Self::SEPARATE_PASS {
            return false;
        }
        if let Some(renderer) = renderer_state.renderers.get(&self.instance_id) {
            render_pass.set_viewport(bounds.x, bounds.y, bounds.width, bounds.height, 0.0, 1.0);
            renderer.draw_in_pass(render_pass);
        }
        true
    }

    /// MSAA path (desktop): dedicated offscreen MSAA pass + resolve +
    /// composite. Android (MSAA=1) never reaches this — `draw` handles it
    /// in-pass.
    fn render(
        &self,
        renderer_state: &Self::Pipeline,
        encoder: &mut iced::wgpu::CommandEncoder,
        target: &iced::wgpu::TextureView,
        clip_bounds: &Rectangle<u32>,
        _resources: &mut shader::Resources,
    ) {
        if let Some(renderer) = renderer_state.renderers.get(&self.instance_id) {
            renderer.encode(RenderParams {
                encoder,
                target,
                clip_bounds,
            });
        }
    }
}

impl PlotWidget {
    /// Check if the point index is valid for the series
    fn valid_point_id(&self, point_id: &PointId) -> bool {
        self.series
            .get(&point_id.series_id)
            .map(|series| series.pickable && point_id.point_index < series.positions.len())
            .unwrap_or(false)
    }
}

fn apply_data_aspect(camera: &mut Camera, bounds: &Rectangle, aspect: f64) -> bool {
    let width = bounds.width.max(1.0) as f64;
    let height = bounds.height.max(1.0) as f64;
    let target_half_y = aspect * camera.half_extents.x * (height / width);
    if (camera.half_extents.y - target_half_y).abs() > f64::EPSILON {
        camera.half_extents.y = target_half_y;
        return true;
    }
    false
}

impl PlotWidget {
    pub(crate) fn pick_hit(&self, state: &mut PlotState) -> Option<PointId> {
        let PlotState {
            picking: pick_state,
            cursor_position,
            hover_radius_px,
            points,
            series,
            camera,
            bounds,
            ..
        } = state;
        let force_cpu_picking = self.render_strategy.force_cpu_picking();

        pick_state.request_pick_hit(
            self.instance_id,
            *cursor_position,
            *hover_radius_px,
            force_cpu_picking,
            points.as_ref(),
            series.as_ref(),
            camera,
            bounds,
            |pid| self.valid_point_id(pid),
        )
    }
}

impl Pipeline for PlotRendererState {
    fn new(
        _device: &iced::wgpu::Device,
        _queue: &iced::wgpu::Queue,
        format: iced::wgpu::TextureFormat,
    ) -> Self
    where
        Self: Sized,
    {
        PlotRendererState {
            renderers: HashMap::new(),
            format,
        }
    }
}

// Global unique ID generator for widget instances
static NEXT_ID: AtomicU64 = AtomicU64::new(1);

/// The highlight context for a point. You can modify
///
/// + `x` and `y` to change the position of the highlight point (not recommended);
/// + `color` to change the color of the highlight point;
/// + `transform` to change how the highlight x/y values are interpreted before drawing;
/// + `marker_style` to change the marker style of the highlight point;
/// + `mask_padding` to change the mask padding of the highlight point;
///
///  to change the highlight point.
#[derive(Debug, Clone, PartialEq)]
pub struct HighlightPoint {
    /// Raw x value for the highlight point.
    pub x: f64,
    /// Raw y value for the highlight point.
    pub y: f64,
    /// How to interpret or convert the x/y values before drawing.
    pub transform: PositionTransform,
    pub color: Color,
    /// Optional marker style for the series. If None, no markers are drawn.
    pub marker_style: Option<MarkerStyle>,
    /// Mask padding in pixels. If None, no mask is drawn.
    pub mask_padding: Option<f32>,
}

/// A point coordinate formatted to four significant figures, using percentages
/// for axes coordinates and scientific notation for very small or large values.
pub struct PositionDisplay<'a> {
    pos: f64,
    transform: &'a Option<Transform>,
}
impl fmt::Display for PositionDisplay<'_> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let percent = self.transform.as_ref().is_some_and(Transform::uses_axes_coordinates);
        let value = if percent { self.pos * 100.0 } else { self.pos };
        if value.is_finite() {
            // Use the rounded exponent so carries (0.99995 -> 1.000) still
            // display four significant figures. Scientific formatting also
            // handles subnormal and extreme values without scaling overflow.
            let scientific = format!("{value:.3e}");
            let exponent = scientific.rsplit_once('e').expect("finite scientific value").1
                .parse::<i32>().expect("scientific exponent");
            if (-4..4).contains(&exponent) {
                write!(f, "{value:.precision$}", precision = (3 - exponent) as usize)?;
            } else {
                f.write_str(&scientific)?;
            }
        } else {
            write!(f, "{value}")?;
        }
        if percent { f.write_str("%") } else { Ok(()) }
    }
}

impl HighlightPoint {
    /// Resize the marker of the highlight point.
    /// For both pixel-based and world-based markers, the size will be multiplied by the factor.
    pub fn resize_marker(&mut self, factor: f64) {
        if let Some(marker_style) = &mut self.marker_style {
            match &mut marker_style.size {
                Size::Pixels(size) => {
                    *size *= factor as f32;
                }
                Size::World(size) => {
                    *size *= factor;
                }
            }
        }
    }
    pub fn display_x(&self) -> PositionDisplay<'_> {
        PositionDisplay {
            pos: self.x,
            transform: &self.transform.x,
        }
    }
    pub fn display_y(&self) -> PositionDisplay<'_> {
        PositionDisplay {
            pos: self.y,
            transform: &self.transform.y,
        }
    }
}

/// Convert world position to screen position
pub(crate) fn world_to_screen_position_x(
    x: f64,
    camera: &Camera,
    bounds: &Rectangle,
) -> Option<f32> {
    let ndc_x = (x - camera.position.x) / camera.half_extents.x;
    let screen_x = (ndc_x as f32 + 1.0) * 0.5 * bounds.width;

    if screen_x < 0.0 || screen_x > bounds.width {
        None
    } else {
        Some(screen_x)
    }
}

/// Convert world position to screen position
pub(crate) fn world_to_screen_position_y(
    y: f64,
    camera: &Camera,
    bounds: &Rectangle,
) -> Option<f32> {
    let ndc_y = (y - camera.position.y) / camera.half_extents.y;
    let screen_y = (1.0 - ndc_y as f32) * 0.5 * bounds.height;

    if screen_y < 0.0 || screen_y > bounds.height {
        None
    } else {
        Some(screen_y)
    }
}

#[cfg(test)]
mod retained_data_tests {
    use super::*;
    fn bounds() -> Rectangle { Rectangle::with_size(iced::Size::new(640.0, 360.0)) }
    fn redraw() -> iced::Event {
        iced::Event::Window(iced::window::Event::RedrawRequested(iced::time::Instant::now()))
    }
    fn publish(plot: &PlotWidget, state: &mut PlotState, event: &iced::Event,
        bounds: Rectangle, cursor: mouse::Cursor) -> Option<PlotUiMessage> {
        use iced::widget::shader::Program;
        Program::update(plot, state, event, bounds, cursor).and_then(|action| action.into_inner().0)
    }
    fn update(plot: &mut PlotWidget, state: &mut PlotState, event: &iced::Event,
        bounds: Rectangle, cursor: mouse::Cursor) {
        if let Some(message) = publish(plot, state, event, bounds, cursor) { plot.update(message); }
    }
    fn mount(plot: &mut PlotWidget, state: &mut PlotState, bounds: Rectangle) {
        update(plot, state, &redraw(), bounds, mouse::Cursor::Unavailable);
    }
    fn fixture() -> (PlotWidget, ShapeId) {
        let mut plot = crate::PlotWidgetBuilder::new().with_autoscale_on_updates(true).build().unwrap();
        let series = Series::line_only(vec![[1.0, 2.0], [3.0, 8.0]], crate::LineStyle::solid());
        let id = series.id;
        plot.add_series(series).unwrap();
        (plot, id)
    }
    fn pan(plot: &mut PlotWidget, state: &mut PlotState) {
        for (event, position) in [
            (mouse::Event::ButtonPressed(mouse::Button::Left), iced::Point::new(320.0, 180.0)),
            (mouse::Event::CursorMoved { position: iced::Point::new(380.0, 200.0) }, iced::Point::new(380.0, 200.0)),
            (mouse::Event::ButtonReleased(mouse::Button::Left), iced::Point::new(380.0, 200.0)),
        ] { update(plot, state, &iced::Event::Mouse(event), bounds(), mouse::Cursor::Available(position)); }
    }

    #[test]
    fn point_labels_end_on_departure_and_restore_explicit_picks_with_appearance() {
        use iced::advanced::{Layout, Shell, graphics::core::shell::Waker, layout, renderer::Headless, widget::Tree};
        use iced::time::{Duration, Instant};

        fn hint<'a, const ENABLED: bool>(
            target: Element<'a, PlotUiMessage>, label: Element<'a, PlotUiMessage>,
        ) -> widget::Tooltip<'a, PlotUiMessage, Theme> {
            widget::tooltip(target, label, widget::tooltip::Position::Top)
                .delay(ENABLED.then_some(Duration::from_millis(100)))
        }

        let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(), Some("wgpu"),
        )).expect("plot labels require the container renderer");
        let (mut plot, series_id) = fixture();
        plot.set_series_positions(&series_id, &[[1.0, 2.0], [3.0, 8.0], [2.0, 5.0]]);
        plot.set_pick_highlight_provider(Arc::new(crate::PlotWidgetBuilder::default_hover_highlight_provider));
        mount(&mut plot, &mut PlotState::default(), bounds());
        let mut point = PointId { series_id, point_index: 2 };
        plot.add_hover_point(point);
        let [x, y] = plot.hovered_points[&point].tooltip.as_ref().unwrap().screen_xy.unwrap();
        let inside = mouse::Cursor::Available(iced::Point::new(x, y));
        let outside = mouse::Cursor::Unavailable;
        let start = Instant::now();
        let mut tree = Tree::empty();
        let viewport = bounds();

        for (pinned, enabled, time, cursor, visible) in [
            (false, true, 0, inside, false),
            (false, true, 99, inside, false),
            (false, true, 100, inside, true),
            (false, true, 101, inside, false),
            (false, true, 200, inside, false),
            (false, true, 201, inside, true),
            (false, true, 202, outside, false),
            (false, true, 203, inside, false),
            (false, false, 303, inside, false),
            (false, true, 304, inside, false),
            (false, true, 404, inside, true),
            (true, true, 405, outside, true),
            (true, false, 406, outside, false),
            (true, true, 407, outside, true),
        ] {
            let reordered = [[1.0, 2.0], [2.0, 5.0], [3.0, 8.0]];
            if time == 99 {
                // The original deadline follows the same observation as it moves.
                plot.set_series_projection(&series_id, &reordered, Some(&|old| match old {
                    1 => Some(2), 2 => Some(1), other => Some(other),
                }));
                point.point_index = 1;
            } else if time == 101 {
                // The same position now belongs to another observation.
                plot.set_series_projection(&series_id, &reordered, Some(&|old| (old != 1).then_some(old)));
                plot.add_hover_point(point);
            }
            if pinned && !plot.picked_points.contains_key(&point) {
                plot.add_pick_point(point);
            }
            assert_eq!(plot.visible_highlighted_points().count(), 1);
            let factory: PointHint<'_> = if enabled { hint::<true> } else { hint::<false> };
            let mut labels: Element<'_, PlotUiMessage> = widget::stack(plot.point_labels(Some(factory))).into();
            tree.diff(&mut labels);
            let node = labels.as_widget_mut().layout(
                &mut tree, &renderer, &layout::Limits::new(viewport.size(), viewport.size()),
            );
            let mut messages = Vec::new();
            labels.as_widget_mut().update(
                &mut tree,
                &iced::Event::Window(iced::window::Event::RedrawRequested(start + Duration::from_millis(time))),
                Layout::new(&node), cursor, &renderer,
                &mut Shell::new(&iced::window::Headless, Waker::noop(), &mut messages), &viewport,
            );
            assert!(messages.is_empty());
            assert_eq!(labels.as_widget().mouse_interaction(
                &tree, Layout::new(&node), cursor, &viewport, &renderer,
            ), mouse::Interaction::None);
            assert_eq!(labels.as_widget_mut().overlay(
                &mut tree, Layout::new(&node), &renderer, &viewport, iced::Vector::ZERO,
            ).is_some(), visible);
        }
        assert!(plot.picked_points.contains_key(&point));
    }

    #[test]
    fn highlights_follow_admitted_samples_and_the_current_series_label() {
        let (mut plot, series_id) = fixture();
        plot.set_pick_highlight_provider(Arc::new(|ctx, marker| {
            // Providers own the displayed marker, independently of the sample.
            marker.y += 0.5;
            Some(format!("{} at {}", ctx.series_label, ctx.point_index))
        }));
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        let picked = PointId { series_id, point_index: 0 };
        let hovered = PointId { series_id, point_index: 1 };
        plot.add_pick_point(picked);
        plot.add_hover_point(hovered);
        plot.set_series_positions(&series_id, &[[1.0, 2.0], [3.0, 8.0], [4.0, 9.0]]);
        assert_eq!(plot.visible_highlighted_points().count(), 2);
        plot.update_series(&series_id, |series| series.label = Some("Updated".into())).unwrap();
        assert_eq!(plot.picked_points[&picked].tooltip.as_ref().unwrap().text, "Updated at 0");
        assert_eq!(plot.picked_points[&picked].marker.y, 2.5);
        plot.set_series_positions(&series_id, &[[1.0, 2.0], [3.0, 7.0]]);
        assert_eq!(plot.visible_highlighted_points().count(), 1);
        assert!(plot.hovered_points.is_empty());
        mount(&mut plot, &mut state, bounds());
        assert_eq!(state.highlighted_points.len(), 1);
        assert_eq!(state.highlighted_points[0].y, 2.5);
        plot.set_series_positions(&series_id, &[]);
        plot.set_series_positions(&series_id, &[[1.0, 2.0]]);
        mount(&mut plot, &mut state, bounds());
        assert!(state.highlighted_points.is_empty());
        assert_eq!(plot.point_labels(None).count(), 0);

        // Drain point 0 and move points 1 and 2 down one slot. Their providers
        // must see the new public addresses, while both visits keep their keys.
        let points = [[0.0, 1.0], [1.0, 2.0], [3.0, 8.0]];
        plot.set_series_positions(&series_id, &points);
        mount(&mut plot, &mut state, bounds());
        let index = |point_index| PointId { series_id, point_index };
        plot.add_pick_point(index(0));
        plot.add_pick_point(index(1));
        plot.add_hover_point(index(2));
        let picked_visit = plot.picked_points[&index(1)].visit;
        let hover_visit = plot.hovered_points[&index(2)].visit;
        plot.append_series_points(&series_id, &[[4.0, 9.0]], 3);
        assert_eq!(plot.picked_points.len(), 1);
        let current = &plot.picked_points[&index(0)];
        assert_eq!(current.visit, picked_visit);
        assert_eq!(current.marker.y, 2.5);
        assert_eq!(current.tooltip.as_ref().unwrap().text, "Updated at 0");
        assert_eq!(plot.hovered_points[&index(1)].visit, hover_visit);
        assert_eq!(plot.hovered_points[&index(1)].marker.y, 8.0);

        // Replacing just one observation at the same coordinate keeps its
        // geometry and camera; the neighboring hover keeps its visit.
        let geometry = plot.data_version;
        let camera = plot.view_ranges();
        let old_point_source = plot.point_source;
        plot.set_series_projection(&series_id, &[[1.0, 2.0], [3.0, 8.0], [4.0, 9.0]],
            Some(&|old| (old != 0).then_some(old)));
        assert_eq!(plot.data_version, geometry);
        assert_eq!(plot.view_ranges(), camera);
        assert_ne!(plot.point_source, old_point_source);
        assert!(plot.picked_points.is_empty());
        assert_eq!(plot.hovered_points[&index(1)].visit, hover_visit);

        let identical = [[1.0, 2.0]; 3];
        plot.set_series_positions(&series_id, &identical);
        plot.add_pick_point(index(0));
        plot.add_pick_point(index(2));
        let surviving_visit = plot.picked_points[&index(2)].visit;
        let geometry = plot.data_version;
        plot.append_series_points(&series_id, &identical[..1], 3);
        assert_eq!(plot.data_version, geometry);
        assert_eq!(plot.picked_points.len(), 1);
        assert_eq!(plot.picked_points[&index(1)].visit, surviving_visit);
        assert_eq!(plot.picked_points[&index(1)].tooltip.as_ref().unwrap().text, "Updated at 1");

        // A retained pick and its label follow appearance independently
        // of the settled data, ID map and chosen camera.
        let light = Arc::new(AtomicBool::new(false));
        let palette = light.clone();
        let series = Series::new(
            vec![[1., 2.], [2., 0.], [3., 8.], [4., 1.], [5., 3.], [6., -1.]],
            MarkerStyle::circle(3.0), crate::LineStyle::solid(),
        ).with_label("measure").with_palette_color(move || {
            if palette.load(Ordering::Relaxed) { Color::BLACK } else { Color::WHITE }
        }).with_marker_placement(crate::MarkerPlacement::LastAndIsolated { radius: 3.3 });
        let id = series.id;
        let mut plot = crate::PlotWidgetBuilder::new().add_series(series)
            .with_pick_highlight_provider(crate::PlotWidgetBuilder::default_hover_highlight_provider)
            .with_autoscale_on_updates(true).build().unwrap();
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        for point_index in [1, 3] {
            plot.add_pick_point(PointId { series_id: id, point_index });
        }
        plot.set_y_axis_scale(AxisScale::Log { base: 10. });
        mount(&mut plot, &mut state, bounds());
        assert_eq!(plot.picked_points.len(), 1);
        let span = &state.series[0];
        assert_eq!(&*span.point_indices, &[0, 2, 3, 4]);
        assert_eq!([0, 1, 2, 3].map(|index| span.marker_radius(index)),
            [Some(0.0), None, None, Some(3.3)]);
        let mut radii = Vec::new();
        plot.visit_ink(|_, _, color, radius| {
            assert_eq!(color, Color::WHITE);
            radii.push(radius);
        });
        assert_eq!(radii, [3., 0.5, 0.5, 3.3]);
        pan(&mut plot, &mut state);
        let source = plot.view_source();
        let camera = state.camera;
        let positions = state.points.clone();
        let projection = state.markers_version;
        light.store(true, Ordering::Relaxed);
        plot.set_series_label(id, "new unit");
        mount(&mut plot, &mut state, bounds());
        assert_eq!(plot.view_source(), source);
        assert_eq!(state.camera, camera);
        assert!(Arc::ptr_eq(&state.points, &positions));
        assert_eq!(state.markers_version, projection);
        assert_eq!(state.series[0].paint.color, Color::BLACK);
        assert_eq!(state.highlighted_points[0].color, Color::BLACK);
        assert_eq!(plot.legend_entries().next().unwrap().color, Color::BLACK);
        assert!(plot.picked_points.values().next().unwrap().tooltip.as_ref().unwrap().text.contains("new unit"));
        let version = state.paint_version;
        assert!(publish(&plot, &mut state, &redraw(), bounds(), mouse::Cursor::Unavailable).is_none());
        assert_eq!(state.paint_version, version);
        plot.update(PlotUiMessage::ToggleSeriesVisibility(id));
        mount(&mut plot, &mut state, bounds());
        assert!(state.highlighted_points.is_empty());
        light.store(false, Ordering::Relaxed);
        plot.update(PlotUiMessage::ToggleSeriesVisibility(id));
        state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        assert_eq!(state.series[0].paint.color, Color::WHITE);
        assert_eq!(state.highlighted_points[0].color, Color::WHITE);
    }

    #[test]
    fn identical_geometry_retires_picks_and_queued_input_when_source_or_addresses_change() {
        for replace_dataset in [false, true] {
            let (mut plot, series_id) = fixture();
            let points = [[1.0, 2.0], [3.0, 8.0], [2.0, 5.0]];
            plot.set_series_positions(&series_id, &points);
            plot.set_pick_highlight_provider(Arc::new(crate::PlotWidgetBuilder::default_hover_highlight_provider));
            let mut state = PlotState::default();
            mount(&mut plot, &mut state, bounds());
            pan(&mut plot, &mut state);
            plot.update(PlotUiMessage::ToggleLegend);
            let camera = state.camera;
            let legend = plot.legend_collapsed();
            let geometry = Arc::clone(&state.points);
            let marker_version = state.markers_version;
            let id = PointId { series_id, point_index: 2 };
            let [x, y] = PlotWidget::world_to_screen_position(
                plot.point_position(id).unwrap(), &plot.camera_bounds.unwrap(),
                plot.x_axis_scale, plot.y_axis_scale, &plot.series[&series_id].transform,
            ).unwrap();
            let position = iced::Point::new(x, y);
            let cursor = mouse::Cursor::Available(position);
            let moved = iced::Event::Mouse(mouse::Event::CursorMoved { position });
            let button = mouse::Button::Middle;
            plot.controls.bind_click(button, crate::ClickAction::Pick);
            let down = iced::Event::Mouse(mouse::Event::ButtonPressed(button));
            let up = iced::Event::Mouse(mouse::Event::ButtonReleased(button));
            let old_hover = publish(&plot, &mut state, &moved, bounds(), cursor).unwrap();
            let _ = publish(&plot, &mut state, &down, bounds(), cursor);
            let old_pick = publish(&plot, &mut state, &up, bounds(), cursor).unwrap();
            assert!(matches!(old_hover.get_hover_pick_event(), Some(HoverPickEvent::Hover(point)) if point == id));
            assert!(matches!(old_pick.get_hover_pick_event(), Some(HoverPickEvent::Pick(point)) if point == id));
            plot.add_pick_point(id);
            let _ = publish(&plot, &mut state, &down, bounds(), cursor);
            assert_eq!(state.highlighted_points.len(), 1);
            if replace_dataset {
                plot.replace_point_source();
            } else {
                plot.set_series_projection(&series_id, &points, Some(&|_| None));
            }
            for stale in [old_hover, old_pick] {
                plot.update(stale);
                assert_eq!(plot.point_labels(None).count(), 0);
            }
            let released = publish(&plot, &mut state, &up, bounds(), cursor);
            assert!(!matches!(released.and_then(|msg| msg.get_hover_pick_event()), Some(HoverPickEvent::Pick(_))));
            assert!(state.highlighted_points.is_empty());
            assert_eq!(state.camera, camera);
            assert_eq!(plot.legend_collapsed(), legend);
            assert!(Arc::ptr_eq(&state.points, &geometry));
            assert_eq!(state.markers_version, marker_version);
        }
    }

    #[test]
    fn changing_point_addresses_preserves_pan_and_box_zoom() {
        for button in [mouse::Button::Left, mouse::Button::Right] {
            let gesture = |remap| {
                let (mut plot, series_id) = fixture();
                let mut state = PlotState::default();
                mount(&mut plot, &mut state, bounds());
                let initial = state.camera;
                let start = iced::Point::new(150.0, 110.0);
                let middle = iced::Point::new(270.0, 180.0);
                let end = iced::Point::new(410.0, 260.0);
                let pointer = |plot: &mut PlotWidget, state: &mut PlotState, event, position| {
                    update(plot, state, &iced::Event::Mouse(event), bounds(), mouse::Cursor::Available(position));
                };
                pointer(&mut plot, &mut state, mouse::Event::ButtonPressed(button), start);
                pointer(&mut plot, &mut state, mouse::Event::CursorMoved { position: middle }, middle);
                if remap {
                    plot.set_series_projection(&series_id, &[[1.0, 2.0], [3.0, 8.0]], Some(&|_| None));
                }
                pointer(&mut plot, &mut state, mouse::Event::CursorMoved { position: end }, end);
                pointer(&mut plot, &mut state, mouse::Event::ButtonReleased(button), end);
                assert_ne!(state.camera, initial);
                state.camera
            };
            assert_eq!(gesture(true), gesture(false));
        }
    }

    #[test]
    fn published_camera_survives_remount_and_equal_version_tree_reuse() {
        let (mut plot, id) = fixture();
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        let initial = state.camera;
        assert_eq!(initial.position, DVec2::new(2.0, 5.0));
        pan(&mut plot, &mut state);
        let panned = state.camera;
        assert_ne!(panned, initial);
        plot.update(PlotUiMessage::ToggleLegend);
        let large = Rectangle::with_size(iced::Size::new(900.0, 500.0));
        let mut remount = PlotState::default();
        mount(&mut plot, &mut remount, large);
        assert_eq!(remount.camera, panned);
        assert!(plot.legend_collapsed());
        assert_eq!(remount.series[0].id, id);
        assert!(!state.origin().same_as(remount.origin()));
        let points = Arc::clone(&remount.points);
        mount(&mut plot, &mut remount, large);
        assert_eq!(remount.camera, panned);
        assert!(Arc::ptr_eq(&points, &remount.points));

        let (mut other, other_id) = fixture();
        assert_eq!(other.data_version, plot.data_version);
        // An unfinished gesture belongs to the old chart, not its replacement.
        update(&mut plot, &mut remount, &iced::Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
            large, mouse::Cursor::Available(iced::Point::new(400.0, 300.0)));
        assert!(remount.pan.active);
        mount(&mut other, &mut remount, large);
        assert!(!remount.pan.active && !remount.drag.active && !remount.press.active);
        assert_eq!(remount.camera, initial);
        assert_eq!(remount.series[0].id, other_id);
        mount(&mut plot, &mut remount, large);
        assert_eq!(remount.camera, panned);
        assert_eq!(remount.series[0].id, id);
    }

    #[test]
    fn hidden_updates_apply_autoscale_and_limits_against_retained_source() {
        let (mut plot, id) = fixture();
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        pan(&mut plot, &mut state);
        plot.set_series_positions(&id, &[[10.0, 20.0], [30.0, 80.0]]);
        let mut remount = PlotState::default();
        mount(&mut plot, &mut remount, bounds());
        assert_eq!(remount.camera.position, DVec2::new(20.0, 50.0));
        plot.autoscale_on_updates(false);
        pan(&mut plot, &mut remount);
        plot.set_x_lim(100.0, 200.0);
        mount(&mut plot, &mut PlotState::default(), bounds());
        assert_eq!(plot.camera_bounds.unwrap().0.position.x, 150.0);
        // A non-default limit must not look newly changed on every mount.
        let mut limited = PlotState::default();
        mount(&mut plot, &mut limited, bounds());
        pan(&mut plot, &mut limited);
        let panned = limited.camera;
        let mut again = PlotState::default();
        mount(&mut plot, &mut again, bounds());
        assert_eq!(again.camera, panned);
        let points = Arc::clone(&again.points);
        let markers_version = again.markers_version;
        plot.clear_x_lim();
        mount(&mut plot, &mut again, bounds());
        assert_eq!(again.camera.position.x, 20.0);
        assert!(Arc::ptr_eq(&points, &again.points));
        assert_eq!(again.markers_version, markers_version);
        plot.set_y_axis_scale(AxisScale::Log { base: 10.0 });
        mount(&mut plot, &mut again, bounds());
        assert_eq!(again.camera.position.x, 20.0);
        assert!((again.camera.position.y - (20.0_f64.log10() + 80.0_f64.log10()) / 2.0).abs() < 1e-12);
    }

    #[test]
    fn retained_visibility_and_manual_camera_remain_independent_of_projection_lifetime() {
        let (mut plot, first) = fixture();
        let second = Series::line_only(vec![[20.0, 30.0], [40.0, 90.0]], crate::LineStyle::solid()).with_label("second");
        let second_id = second.id;
        plot.add_series(second).unwrap();
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        plot.update(PlotUiMessage::ToggleSeriesVisibility(second_id));
        mount(&mut plot, &mut state, bounds());
        assert_eq!(state.camera.position, DVec2::new(2.0, 5.0));
        pan(&mut plot, &mut state);
        let camera = state.camera;
        plot.autoscale_on_updates(false);
        plot.set_series_positions(&first, &[[100.0, 200.0], [300.0, 800.0]]);
        let mut remount = PlotState::default();
        mount(&mut plot, &mut remount, bounds());
        assert_eq!(remount.camera, camera);
        assert_eq!(remount.series.len(), 1);
        assert_eq!(remount.series[0].id, first);
        assert!(plot.legend_entries().any(|entry| entry.id == second_id && entry.hidden));
        plot.update(PlotUiMessage::ToggleSeriesVisibility(second_id));
        mount(&mut plot, &mut remount, bounds());
        assert_eq!(remount.series.len(), 2);
        assert_eq!(remount.camera, camera);
    }

    #[test]
    fn stale_publications_cannot_settle_new_data_or_overwrite_newer_gestures() {
        let (mut plot, id) = fixture();
        let mut state = PlotState::default();
        let old = publish(&plot, &mut state, &redraw(), bounds(), mouse::Cursor::Unavailable).unwrap();
        plot.set_series_positions(&id, &[[10.0, 20.0], [30.0, 80.0]]);
        plot.update(old);
        assert!(plot.settled_view.is_none());
        mount(&mut plot, &mut state, bounds());
        assert_eq!(state.camera.position, DVec2::new(20.0, 50.0));
        let delayed = publish(&plot, &mut state, &redraw(), Rectangle::with_size(iced::Size::new(800.0, 400.0)), mouse::Cursor::Unavailable).unwrap();
        let mut remount = PlotState::default();
        mount(&mut plot, &mut remount, bounds());
        pan(&mut plot, &mut remount);
        let camera = remount.camera;
        plot.update(delayed);
        assert_eq!(plot.camera_bounds.unwrap().0, camera);
        plot.set_y_lim(0.0, 100.0);
        let stale_limits = publish(&plot, &mut remount, &redraw(), bounds(), mouse::Cursor::Unavailable).unwrap();
        plot.set_y_lim(200.0, 400.0);
        plot.update(stale_limits);
        mount(&mut plot, &mut PlotState::default(), bounds());
        assert_eq!(plot.camera_bounds.unwrap().0.position.y, 300.0);
    }

    #[test]
    fn delayed_explicit_controls_preserve_fresh_view_and_require_matching_source() {
        for clear in [false, true] {
            for change_source in [false, true] {
                let (mut plot, id) = fixture();
                plot.set_series_positions(&id, &[[1.0, 2.0], [3.0, 8.0], [2.0, 5.0]]);
                plot.set_pick_highlight_provider(Arc::new(|_, _| Some("picked".into())));
                plot.set_hover_highlight_provider(Arc::new(|_, _| Some("hovered".into())));
                plot.set_highlight_on_hover(true);
                plot.set_cursor_overlay(true);
                plot.controls.bind_click(mouse::Button::Middle, crate::ClickAction::Pick);
                let mut state = PlotState::default();
                mount(&mut plot, &mut state, bounds());
                let position = |plot: &PlotWidget, index: usize| {
                    let series = &plot.series[&id];
                    let [x, y] = PlotWidget::world_to_screen_position(
                        series.positions[index], &plot.camera_bounds.unwrap(),
                        plot.x_axis_scale, plot.y_axis_scale, &series.transform,
                    ).unwrap();
                    iced::Point::new(x, y)
                };
                let click = |plot: &mut PlotWidget, state: &mut PlotState, point| {
                    let cursor = mouse::Cursor::Available(point);
                    update(plot, state, &iced::Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Middle)), bounds(), cursor);
                    publish(plot, state, &iced::Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Middle)), bounds(), cursor).unwrap()
                };
                let target = PointId { series_id: id, point_index: 0 };
                let point = position(&plot, 0);
                if clear {
                    let pick = click(&mut plot, &mut state, point);
                    assert!(matches!(pick.get_hover_pick_event(), Some(HoverPickEvent::Pick(found)) if found == target));
                    plot.update(pick);
                    assert!(plot.picked_points.contains_key(&target));
                    plot.controls.bind_click(mouse::Button::Middle, crate::ClickAction::ClearPick);
                }
                let old_hover = publish(&plot, &mut state,
                    &iced::Event::Mouse(mouse::Event::CursorMoved { position: point }),
                    bounds(), mouse::Cursor::Available(point)).unwrap();
                let delayed = click(&mut plot, &mut state, point);
                assert!(match delayed.get_hover_pick_event() {
                    Some(HoverPickEvent::ClearPick) => clear,
                    Some(HoverPickEvent::Pick(found)) => !clear && found == target,
                    _ => false,
                });
                let old_camera_bounds = plot.camera_bounds;
                if change_source {
                    plot.set_x_lim(-2.0, 6.0);
                    mount(&mut plot, &mut state, bounds());
                }
                pan(&mut plot, &mut state);
                let larger_bounds = Rectangle::with_size(iced::Size::new(800.0, 450.0));
                mount(&mut plot, &mut state, larger_bounds);
                let point = position(&plot, 2);
                update(&mut plot, &mut state,
                    &iced::Event::Mouse(mouse::Event::CursorMoved { position: point }),
                    larger_bounds, mouse::Cursor::Available(point));
                let camera_bounds = plot.camera_bounds;
                assert_ne!(camera_bounds.unwrap().0, old_camera_bounds.unwrap().0);
                assert_ne!(camera_bounds.unwrap().1, old_camera_bounds.unwrap().1);
                let ticks = (Arc::clone(&plot.x_ticks), Arc::clone(&plot.y_ticks));
                let cursor = plot.cursor_ui.as_ref().map(|value| (value.x, value.y, value.text.clone()));
                let hovered = plot.hovered_points.keys().copied().collect::<Vec<_>>();
                assert_eq!(hovered, [PointId { series_id: id, point_index: 2 }]);
                let publication = plot.accepted_publication;
                for message in [old_hover, delayed] {
                    plot.update(message);
                    assert_eq!(plot.camera_bounds, camera_bounds);
                    assert_eq!(plot.accepted_publication, publication);
                    assert!(Arc::ptr_eq(&plot.x_ticks, &ticks.0));
                    assert!(Arc::ptr_eq(&plot.y_ticks, &ticks.1));
                    assert_eq!(plot.cursor_ui.as_ref().map(|value| (value.x, value.y, value.text.clone())), cursor);
                    assert_eq!(plot.hovered_points.keys().copied().collect::<Vec<_>>(), hovered);
                }
                assert_eq!(plot.picked_points.contains_key(&target), if change_source { clear } else { !clear });
            }
        }
    }

    fn assert_caption_matches_final_view(
        plot: &PlotWidget, state: &PlotState, message: &PlotUiMessage, point: iced::Point,
    ) -> Arc<CursorPositionUiPayload> {
        let PlotUiMessage::RenderUpdate(payload) = message else { panic!("render publication"); };
        assert_eq!(payload.view.source, plot.view_source());
        assert_eq!(payload.camera_bounds, (state.camera, state.bounds));
        assert!(!payload.clear_cursor_position);
        let expected = state.camera.screen_to_world(
            DVec2::new((point.x - state.bounds.x) as f64, (point.y - state.bounds.y) as f64),
            DVec2::new(state.bounds.width as f64, state.bounds.height as f64),
        );
        let expected = [plot.x_axis_scale.plot_to_data(expected.x).unwrap(),
            plot.y_axis_scale.plot_to_data(expected.y).unwrap()];
        let caption = payload.cursor_position_ui.as_ref().unwrap();
        assert_eq!([caption.x, caption.y], expected);
        assert_eq!(caption.text, format!("{:.4}, {:.4}", expected[0], expected[1]));
        assert!(Arc::ptr_eq(caption, state.cursor_caption.as_ref().unwrap()));
        let pending = plot.pending_caption.lock().unwrap();
        let (view, publication, issued) = pending.as_ref().unwrap();
        assert_eq!(view.source, payload.view.source);
        assert_eq!(view.camera_bounds, payload.camera_bounds);
        assert_eq!(*publication, payload.publication);
        assert!(Arc::ptr_eq(caption, issued.as_ref().unwrap()));
        caption.clone()
    }

    #[test]
    fn settled_visible_caption_is_revalidated_after_data_limits_and_scale_replacement() {
        for replacement in 0..3 {
            for available in [false, true] {
                let (mut plot, id) = fixture();
                plot.set_cursor_overlay(true);
                let mut state = PlotState::default();
                mount(&mut plot, &mut state, bounds());
                let point = iced::Point::new(320.0, 180.0);
                let entered = publish(&plot, &mut state,
                    &iced::Event::Mouse(mouse::Event::CursorMoved { position: point }), bounds(),
                    mouse::Cursor::Available(point)).unwrap();
                plot.update(entered.clone());
                let old = plot.cursor_ui.clone().unwrap();
                assert_eq!([old.x, old.y], [2.0, 5.0]);
                match replacement {
                    0 => plot.set_series_positions(&id, &[[10.0, 20.0], [30.0, 80.0]]),
                    1 => plot.set_x_lim(100.0, 200.0),
                    _ => plot.set_y_axis_scale(AxisScale::Log { base: 10.0 }),
                }
                let cursor = if available { mouse::Cursor::Available(point) } else { mouse::Cursor::Unavailable };
                let changed = publish(&plot, &mut state, &redraw(), bounds(), cursor).unwrap();
                let expected = if available {
                    let caption = assert_caption_matches_final_view(&plot, &state, &changed, point);
                    assert!(!Arc::ptr_eq(&old, &caption));
                    assert_ne!([old.x, old.y], [caption.x, caption.y]);
                    Some(caption)
                } else {
                    let PlotUiMessage::RenderUpdate(payload) = &changed else { panic!("render publication"); };
                    assert!(payload.clear_cursor_position);
                    assert!(payload.cursor_position_ui.is_none());
                    None
                };
                plot.update(changed.clone());
                for stale in [entered, changed] { plot.update(stale); }
                match expected {
                    Some(caption) => assert!(Arc::ptr_eq(&caption, plot.cursor_ui.as_ref().unwrap())),
                    None => assert!(plot.cursor_ui.is_none()),
                }
                assert!(publish(&plot, &mut state, &redraw(), bounds(), cursor).is_none());
            }
        }
    }

    #[test]
    fn visible_caption_uses_final_wheel_keyboard_link_bounds_and_aspect_camera() {
        let point = iced::Point::new(160.0, 90.0);
        for change in 0..7 {
            let (mut plot, _) = fixture();
            plot.set_cursor_overlay(true);
            plot.controls.bind_key(keyboard::Key::Named(keyboard::key::Named::Home), KeyAction::Autoscale);
            let link = AxisLink::new();
            plot.set_x_axis_link(link.clone());
            let mut state = PlotState::default();
            mount(&mut plot, &mut state, bounds());
            if change == 3 { pan(&mut plot, &mut state); }
            let entered = publish(&plot, &mut state,
                &iced::Event::Mouse(mouse::Event::CursorMoved { position: point }), bounds(),
                mouse::Cursor::Available(point)).unwrap();
            plot.update(entered.clone());
            let old = plot.cursor_ui.clone().unwrap();
            let old_camera = state.camera;
            let mut next_bounds = bounds();
            let event = match change {
                0 | 1 => {
                    if change == 1 { state.modifiers = keyboard::Modifiers::CTRL; }
                    iced::Event::Mouse(mouse::Event::WheelScrolled {
                        delta: mouse::ScrollDelta::Lines { x: 3.0, y: 2.0 },
                    })
                }
                2 | 3 => {
                    let (named, code) = if change == 2 {
                        (keyboard::key::Named::ArrowRight, keyboard::key::Code::ArrowRight)
                    } else { (keyboard::key::Named::Home, keyboard::key::Code::Home) };
                    let key = keyboard::Key::Named(named);
                    iced::Event::Keyboard(keyboard::Event::KeyPressed {
                        modified_key: key.clone(), key,
                        physical_key: keyboard::key::Physical::Code(code),
                        location: keyboard::Location::Standard, modifiers: keyboard::Modifiers::NONE,
                        text: None, repeat: false,
                    })
                }
                4 => { link.set(77.0, 5.0); redraw() }
                5 => { next_bounds = Rectangle::with_size(iced::Size::new(800.0, 400.0)); redraw() }
                _ => {
                    plot.set_data_aspect(0.8);
                    iced::Event::Mouse(mouse::Event::CursorMoved { position: point })
                }
            };
            let changed = publish(&plot, &mut state, &event, next_bounds, mouse::Cursor::Available(point)).unwrap();
            let caption = assert_caption_matches_final_view(&plot, &state, &changed, point);
            assert!(!Arc::ptr_eq(&old, &caption));
            assert!(state.camera != old_camera || next_bounds != bounds());
            let PlotUiMessage::RenderUpdate(payload) = &changed else { panic!("render publication"); };
            assert!(Arc::ptr_eq(&payload.x_ticks, &state.x_ticks));
            assert!(Arc::ptr_eq(&payload.y_ticks, &state.y_ticks));
            plot.update(changed.clone());
            for stale in [entered, changed] { plot.update(stale); }
            assert!(Arc::ptr_eq(plot.cursor_ui.as_ref().unwrap(), &caption));
            // A later external camera adoption has no usable pointer sample.
            link.set(99.0, 8.0);
            let clear = publish(&plot, &mut state, &redraw(), next_bounds, mouse::Cursor::Unavailable).unwrap();
            let PlotUiMessage::RenderUpdate(payload) = &clear else { panic!("render publication"); };
            assert!(payload.clear_cursor_position && payload.cursor_position_ui.is_none());
            assert_eq!(payload.camera_bounds.0, state.camera);
            plot.update(clear);
            assert!(publish(&plot, &mut state, &redraw(), next_bounds, mouse::Cursor::Unavailable).is_none());
        }
    }

    #[test]
    fn cursor_provider_formats_once_from_the_final_view_and_retains_its_exact_text() {
        let (mut plot, _) = fixture();
        plot.set_cursor_overlay(true);
        let calls = Arc::new(AtomicU64::new(0));
        let observed = calls.clone();
        plot.set_cursor_provider(Arc::new(move |x, y| {
            let call = observed.fetch_add(1, Ordering::Relaxed) + 1;
            format!("人 {call}: {x:?} / {y:?}")
        }));
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        let point = iced::Point::new(160.0, 90.0);
        update(&mut plot, &mut state,
            &iced::Event::Mouse(mouse::Event::CursorMoved { position: point }), bounds(),
            mouse::Cursor::Available(point));
        assert_eq!(calls.load(Ordering::Relaxed), 1);
        plot.set_data_aspect(0.8);
        update(&mut plot, &mut state,
            &iced::Event::Mouse(mouse::Event::CursorMoved { position: point }), bounds(),
            mouse::Cursor::Available(point));
        assert_eq!(calls.load(Ordering::Relaxed), 2);
        let expected = state.camera.screen_to_world(DVec2::new(160.0, 90.0), DVec2::new(640.0, 360.0));
        let caption = plot.cursor_ui.clone().unwrap();
        assert_eq!([caption.x, caption.y], [expected.x, expected.y]);
        assert_eq!(caption.text, format!("人 2: {:?} / {:?}", expected.x, expected.y));
        mount(&mut plot, &mut PlotState::default(), bounds());
        assert_eq!(calls.load(Ordering::Relaxed), 2);
        assert!(Arc::ptr_eq(&caption, plot.cursor_ui.as_ref().unwrap()));
        assert!(plot.view_cursor_overlay().is_some());
    }

    #[test]
    fn caption_payload_is_shared_through_queue_settlement_remount_and_independent_drag() {
        let (mut plot, _) = fixture();
        plot.set_cursor_overlay(true);
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        let point = iced::Point::new(320.0, 180.0);
        let entered = publish(&plot, &mut state,
            &iced::Event::Mouse(mouse::Event::CursorMoved { position: point }), bounds(),
            mouse::Cursor::Available(point)).unwrap();
        let caption = assert_caption_matches_final_view(&plot, &state, &entered, point);
        let queued = entered.clone();
        let PlotUiMessage::RenderUpdate(payload) = &queued else { panic!("render publication"); };
        assert!(Arc::ptr_eq(&caption, payload.cursor_position_ui.as_ref().unwrap()));
        assert!(Arc::ptr_eq(&caption, state.clone().cursor_caption.as_ref().unwrap()));
        plot.update(entered);
        assert!(Arc::ptr_eq(&caption, plot.cursor_ui.as_ref().unwrap()));
        let mut remount = PlotState::default();
        let mounted = publish(&plot, &mut remount, &redraw(), bounds(), mouse::Cursor::Unavailable).unwrap();
        let retained = assert_caption_matches_final_view(&plot, &remount, &mounted, point);
        assert!(Arc::ptr_eq(&caption, &retained));
        plot.update(mounted);
        let drag = publish(&plot, &mut remount,
            &iced::Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Middle)), bounds(),
            mouse::Cursor::Available(point)).unwrap();
        assert!(matches!(drag.get_drag_event(), Some(DragEvent::Start { .. })));
        assert!(Arc::ptr_eq(&caption, &assert_caption_matches_final_view(&plot, &remount, &drag, point)));
        plot.update(drag);
        plot.update(queued);
        assert!(Arc::ptr_eq(&caption, plot.cursor_ui.as_ref().unwrap()));
    }

    #[test]
    fn cursor_caption_transitions_survive_bursts_delayed_messages_and_remounts() {
        let (mut plot, id) = fixture();
        plot.set_cursor_overlay(true);
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        let inside = iced::Point::new(320.0, 180.0);
        let outside = iced::Point::new(900.0, 500.0);
        let moved = |plot: &PlotWidget, state: &mut PlotState, point| {
            publish(plot, state, &iced::Event::Mouse(mouse::Event::CursorMoved { position: point }),
                bounds(), mouse::Cursor::Available(point))
        };
        let clear = |message: &PlotUiMessage| match message {
            PlotUiMessage::RenderUpdate(payload) => payload.clear_cursor_position,
            _ => false,
        };
        for _ in 0..3 { assert!(moved(&plot, &mut state, outside).is_none()); }
        let entered = moved(&plot, &mut state, inside).unwrap();
        let left = moved(&plot, &mut state, outside).unwrap();
        assert!(clear(&left));
        assert!(moved(&plot, &mut state, outside).is_none());
        let reentered = moved(&plot, &mut state, inside).unwrap();
        assert!(!clear(&reentered));
        plot.update(reentered.clone());
        for stale in [left, entered, reentered] { plot.update(stale); }
        assert!(plot.cursor_ui.is_some());
        let left = publish(&plot, &mut state, &iced::Event::Mouse(mouse::Event::CursorLeft),
            bounds(), mouse::Cursor::Unavailable).unwrap();
        assert!(clear(&left));
        assert!(publish(&plot, &mut state, &iced::Event::Mouse(mouse::Event::CursorLeft),
            bounds(), mouse::Cursor::Unavailable).is_none());
        // A newer camera-only publication carries the pending absent caption.
        let resized = publish(&plot, &mut state, &redraw(),
            Rectangle::with_size(iced::Size::new(800.0, 400.0)), mouse::Cursor::Unavailable).unwrap();
        assert!(!clear(&resized));
        plot.update(resized);
        plot.update(left);
        assert!(plot.cursor_ui.is_none());
        mount(&mut plot, &mut state, bounds());
        let pending = moved(&plot, &mut state, inside).unwrap();
        let mut remount = PlotState::default();
        let remounted = publish(&plot, &mut remount, &redraw(), bounds(),
            mouse::Cursor::Unavailable).unwrap();
        assert!(!clear(&remounted));
        plot.update(remounted);
        plot.update(pending);
        assert!(plot.cursor_ui.is_some());
        let left = moved(&plot, &mut remount, outside).unwrap();
        assert!(clear(&left));
        plot.update(left);
        assert!(plot.cursor_ui.is_none());
        let pending = moved(&plot, &mut state, inside).unwrap();
        plot.set_series_positions(&id, &[[10.0, 20.0], [30.0, 80.0]]);
        mount(&mut plot, &mut state, bounds());
        plot.update(pending);
        assert!(plot.cursor_ui.is_none());
        let entered = moved(&plot, &mut state, inside).unwrap();
        let stale_clear = moved(&plot, &mut state, outside).unwrap();
        plot.set_x_lim(100.0, 200.0);
        let current = moved(&plot, &mut state, inside).unwrap();
        plot.update(current);
        assert_eq!(plot.cursor_ui.as_ref().unwrap().x, 150.0);
        plot.update(stale_clear);
        plot.update(entered.clone());
        assert_eq!(plot.cursor_ui.as_ref().unwrap().x, 150.0);
        let (mut replacement, _) = fixture();
        replacement.set_cursor_overlay(true);
        mount(&mut replacement, &mut state, bounds());
        replacement.update(entered);
        assert!(replacement.cursor_ui.is_none());
    }

    #[test]
    fn dragging_outside_clears_caption_once_and_keeps_camera_and_drag_messages() {
        let (mut plot, _) = fixture();
        plot.set_cursor_overlay(true);
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        let inside = iced::Point::new(320.0, 180.0);
        update(&mut plot, &mut state, &iced::Event::Mouse(mouse::Event::CursorMoved { position: inside }),
            bounds(), mouse::Cursor::Available(inside));
        update(&mut plot, &mut state, &iced::Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
            bounds(), mouse::Cursor::Available(inside));
        let camera = state.camera;
        for (index, point) in [iced::Point::new(700.0, 400.0), iced::Point::new(750.0, 450.0)].into_iter().enumerate() {
            let message = publish(&plot, &mut state,
                &iced::Event::Mouse(mouse::Event::CursorMoved { position: point }), bounds(),
                mouse::Cursor::Available(point)).unwrap();
            let PlotUiMessage::RenderUpdate(payload) = &message else { panic!("render publication"); };
            assert_eq!(payload.clear_cursor_position, index == 0);
            assert!(payload.cursor_position_ui.is_none());
            assert_ne!(payload.camera_bounds.0, camera);
            plot.update(message);
        }
        assert!(plot.cursor_ui.is_none());
        assert!(state.pan.active);
        update(&mut plot, &mut state, &iced::Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
            bounds(), mouse::Cursor::Available(iced::Point::new(750.0, 450.0)));
        assert!(!state.pan.active);
        // Unbound drag messages remain independent from cursor-caption effects.
        let start = publish(&plot, &mut state, &iced::Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Middle)),
            bounds(), mouse::Cursor::Available(inside)).unwrap();
        assert!(matches!(start.get_drag_event(), Some(crate::DragEvent::Start { .. })));
        plot.update(start);
        let outside = iced::Point::new(900.0, 500.0);
        let drag = publish(&plot, &mut state, &iced::Event::Mouse(mouse::Event::CursorMoved { position: outside }),
            bounds(), mouse::Cursor::Available(outside)).unwrap();
        assert!(matches!(drag.get_drag_event(), Some(crate::DragEvent::Update { .. })));
        let PlotUiMessage::RenderUpdate(payload) = &drag else { panic!("render publication"); };
        assert!(!payload.clear_cursor_position);
        plot.update(drag);
    }

    #[test]
    fn newer_cursor_publication_contains_its_complete_camera_before_first_reduction() {
        let (mut plot, _) = fixture();
        plot.set_cursor_overlay(true);
        let mut state = PlotState::default();
        let initial = publish(&plot, &mut state, &redraw(), bounds(), mouse::Cursor::Unavailable).unwrap();
        let point = iced::Point::new(320.0, 180.0);
        let cursor = publish(&plot, &mut state,
            &iced::Event::Mouse(mouse::Event::CursorMoved { position: point }),
            bounds(), mouse::Cursor::Available(point)).unwrap();
        plot.update(cursor);
        assert!(Arc::ptr_eq(&plot.x_ticks, &state.x_ticks));
        assert!(Arc::ptr_eq(&plot.y_ticks, &state.y_ticks));
        assert!(!plot.x_ticks.is_empty());
        let expected = state.camera;
        plot.update(initial);
        mount(&mut plot, &mut PlotState::default(), bounds());
        assert_eq!(plot.camera_bounds.unwrap().0, expected);
    }

    #[test]
    fn box_zoom_without_tick_or_cursor_overlays_is_retained() {
        let (mut plot, id) = fixture();
        plot.x_tick_producer = None;
        plot.y_tick_producer = None;
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        let initial = state.camera;
        for (event, position) in [
            (mouse::Event::ButtonPressed(mouse::Button::Right), iced::Point::new(150.0, 90.0)),
            (mouse::Event::CursorMoved { position: iced::Point::new(450.0, 270.0) }, iced::Point::new(450.0, 270.0)),
            (mouse::Event::ButtonReleased(mouse::Button::Right), iced::Point::new(450.0, 270.0)),
        ] {
            update(&mut plot, &mut state, &iced::Event::Mouse(event), bounds(), mouse::Cursor::Available(position));
        }
        let zoomed = state.camera;
        assert!(zoomed.half_extents.x < initial.half_extents.x);
        assert!(zoomed.half_extents.y < initial.half_extents.y);
        let mut remount = PlotState::default();
        mount(&mut plot, &mut remount, Rectangle::with_size(iced::Size::new(900.0, 500.0)));
        assert_eq!(remount.camera, zoomed);
        assert_eq!(remount.series[0].id, id);
    }

    #[test]
    fn remounted_follow_modes_and_explicit_autoscale_retain_their_policy() {
        let (mut plot, id) = fixture();
        plot.autoscale_on_updates(false);
        plot.set_follow_right_edge(true);
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, bounds());
        pan(&mut plot, &mut state);
        let camera = state.camera;
        plot.set_series_positions(&id, &[[2.0, 4.0], [4.0, 10.0]]);
        let mut remount = PlotState::default();
        mount(&mut plot, &mut remount, bounds());
        assert_eq!(remount.camera.position, camera.position + DVec2::new(1.0, 2.0));
        assert_eq!(remount.camera.half_extents, camera.half_extents);
        plot.set_follow_right_edge(false);
        plot.set_autoscale_y_on_updates(true);
        let x = remount.camera.position.x;
        plot.set_series_positions(&id, &[[3.0, 10.0], [5.0, 30.0]]);
        mount(&mut plot, &mut PlotState::default(), bounds());
        assert_eq!(plot.camera_bounds.unwrap().0.position, DVec2::new(x, 20.0));
        plot.get_controls_mut().bind_key(keyboard::Key::Named(keyboard::key::Named::Home), KeyAction::Autoscale);
        mount(&mut plot, &mut remount, bounds());
        let event = iced::Event::Keyboard(keyboard::Event::KeyPressed {
            key: keyboard::Key::Named(keyboard::key::Named::Home),
            modified_key: keyboard::Key::Named(keyboard::key::Named::Home),
            physical_key: keyboard::key::Physical::Code(keyboard::key::Code::Home),
            location: keyboard::Location::Standard, modifiers: keyboard::Modifiers::NONE,
            text: None, repeat: false,
        });
        update(&mut plot, &mut remount, &event, bounds(), mouse::Cursor::Available(iced::Point::new(300.0, 150.0)));
        assert_eq!(remount.camera.position, DVec2::new(4.0, 20.0));
        let link = AxisLink::new();
        plot.set_x_axis_link(link.clone());
        mount(&mut plot, &mut PlotState::default(), bounds());
        link.set(77.0, 5.0);
        mount(&mut plot, &mut PlotState::default(), bounds());
        assert_eq!(plot.camera_bounds.unwrap().0.position.x, 77.0);
    }

    #[test]
    fn shader_draw_shares_tree_projection_origin_but_remount_does_not() {
        use iced::widget::shader::Program;

        let mut plot = crate::PlotWidgetBuilder::new().build().unwrap();
        plot.add_series(Series::line_only(
            vec![[0.0, 0.0], [1.0, 0.25], [2.0, 1.0]],
            crate::LineStyle::solid(),
        )).unwrap();
        let bounds = Rectangle::with_size(iced::Size::new(640.0, 360.0));
        let event = iced::Event::Window(iced::window::Event::RedrawRequested(iced::time::Instant::now()));
        let mut state = PlotState::default();
        let _ = Program::update(&plot, &mut state, &event, bounds, mouse::Cursor::Unavailable);
        let first = Program::draw(&plot, &state, mouse::Cursor::Unavailable, bounds);
        let _ = Program::update(&plot, &mut state, &event, bounds, mouse::Cursor::Unavailable);
        let redraw = Program::draw(&plot, &state, mouse::Cursor::Unavailable, bounds);
        assert!(first.plot_widget.origin().same_as(redraw.plot_widget.origin()));
        assert!(Arc::ptr_eq(&first.plot_widget.points, &redraw.plot_widget.points));
        assert_eq!(first.plot_widget.lines_version, redraw.plot_widget.lines_version);
        let mut remounted = PlotState::default();
        let _ = Program::update(&plot, &mut remounted, &event, bounds, mouse::Cursor::Unavailable);
        let replacement = Program::draw(&plot, &remounted, mouse::Cursor::Unavailable, bounds);
        assert_eq!(first.instance_id, replacement.instance_id);
        assert_eq!(first.plot_widget.lines_version, replacement.plot_widget.lines_version);
        assert!(!first.plot_widget.origin().same_as(replacement.plot_widget.origin()));
    }

    #[test]
    fn replacement_points_reuse_storage_and_the_plot_instance() {
        let mut plot = crate::PlotWidgetBuilder::new().build().unwrap();
        let series = Series::line_only(vec![[0.0, 1.0]; 128], crate::LineStyle::solid());
        let id = series.id;
        plot.add_series(series).unwrap();
        let instance = plot.instance_id;
        let allocation = plot.series[&id].positions.as_ptr();
        plot.set_series_positions(&id, &[[1.0, 2.0], [2.0, 3.0]]);
        assert_eq!(plot.series[&id].positions.as_ptr(), allocation);
        plot.set_series_positions(&id, &[]);
        assert_eq!(plot.series[&id].positions.capacity(), 128);
        assert_eq!(plot.instance_id, instance);
    }
    #[test]
    fn reference_projection_survives_series_updates_and_tracks_real_mutations() {
        let mut plot = crate::PlotWidgetBuilder::new().build().unwrap();
        let series = Series::line_only(vec![[0.0, 1.0]], crate::LineStyle::solid());
        let series_id = series.id;
        plot.add_series(series).unwrap();
        let mut vertical = VLine::new(2.0);
        let horizontal = HLine::new(3.0);
        plot.add_vline(vertical.clone()); plot.add_hline(horizontal.clone());
        let mut state = PlotState::default(); state.rebuild_from_widget(&plot);
        let original = state.clone();
        plot.set_series_positions(&series_id, &[[1.0, 4.0]]);
        state.rebuild_from_widget(&plot);
        assert_eq!(state.reference_version, original.reference_version);
        assert!(Arc::ptr_eq(&state.vlines, &original.vlines));
        assert!(Arc::ptr_eq(&state.hlines, &original.hlines));
        plot.add_vline(vertical.clone()); state.rebuild_from_widget(&plot);
        assert_eq!(state.reference_version, original.reference_version);
        vertical.x = 5.0; plot.add_vline(vertical.clone()); state.rebuild_from_widget(&plot);
        assert_eq!(state.reference_version, original.reference_version + 1);
        assert_eq!(state.vlines[0].x, 5.0);
        plot.toggle_visibility(&series_id); state.rebuild_from_widget(&plot);
        assert_eq!(state.reference_version, original.reference_version + 1);
        plot.toggle_visibility(&vertical.id); state.rebuild_from_widget(&plot);
        assert!(state.vlines.is_empty());
        assert_eq!(state.reference_version, original.reference_version + 2);
        plot.toggle_visibility(&horizontal.id); state.rebuild_from_widget(&plot);
        assert!(state.hlines.is_empty());
        let hidden = state.clone(); state.rebuild_from_widget(&plot);
        assert_eq!(state.reference_version, hidden.reference_version);
        assert!(Arc::ptr_eq(&state.hlines, &hidden.hlines));
        plot.toggle_visibility(&vertical.id); state.rebuild_from_widget(&plot);
        assert_eq!(state.vlines.len(), 1);
        let version = state.reference_version;
        vertical = vertical.with_axes_transform().with_width(4.0).with_color(Color::BLACK);
        plot.add_vline(vertical.clone()); state.rebuild_from_widget(&plot);
        assert_eq!(state.reference_version, version + 1);
        assert_eq!(state.vlines[0], vertical);
        let mut horizontal = horizontal; horizontal.y = 7.0;
        plot.add_hline(horizontal.clone()); plot.toggle_visibility(&horizontal.id);
        state.rebuild_from_widget(&plot);
        assert_eq!(state.hlines[0], horizontal);
        plot.toggle_visibility(&series_id);
        plot.set_series_positions(&series_id, &[]); state.rebuild_from_widget(&plot);
        assert!(state.points.is_empty()); assert!(state.series.is_empty());
    }

    #[test]
    fn reference_labels_update_legend_without_geometry_or_fill_invalidation() {
        let mut plot = crate::PlotWidgetBuilder::new().build().unwrap();
        plot.set_x_lim(-1.0, 1.0);
        let mut vertical = VLine::new(0.0).with_label("old vertical");
        let mut horizontal = HLine::new(0.0).with_label("old horizontal");
        let upper = HLine::new(0.5);
        plot.add_vline(vertical.clone()); plot.add_hline(horizontal.clone()); plot.add_hline(upper.clone());
        plot.add_fill(crate::Fill::new(horizontal.id, upper.id)).unwrap();
        let mut state = PlotState::default(); state.rebuild_from_widget(&plot);
        let before = state.clone(); let data_version = plot.data_version;
        let reference_version = plot.reference_version;
        vertical.label = Some("new vertical".into()); horizontal.label = Some("new horizontal".into());
        plot.add_vline(vertical.clone()); plot.add_hline(horizontal.clone());
        assert!(plot.legend_entries().any(|entry| entry.id == vertical.id && entry.label == "new vertical"));
        assert!(plot.legend_entries().any(|entry| entry.id == horizontal.id && entry.label == "new horizontal"));
        assert_eq!(plot.data_version, data_version);
        assert_eq!(plot.reference_version, reference_version);
        // Even a later unrelated data projection retains reference geometry.
        state.rebuild_from_widget(&plot);
        assert_eq!(state.reference_version, before.reference_version);
        assert!(Arc::ptr_eq(&state.vlines, &before.vlines));
        assert!(Arc::ptr_eq(&state.hlines, &before.hlines));
        assert!(!state.fills.is_empty());
        let fill_vertices = state.fills[0].vertices.clone();
        horizontal.y = 0.25; plot.add_hline(horizontal.clone());
        assert_ne!(plot.data_version, data_version);
        state.rebuild_from_widget(&plot);
        assert_ne!(state.reference_version, before.reference_version);
        assert_ne!(state.fills[0].vertices.as_ref(), fill_vertices.as_ref());
        plot.toggle_visibility(&horizontal.id); state.rebuild_from_widget(&plot);
        assert!(state.fills.is_empty());
    }

    #[test]
    fn unchanged_tick_and_primitive_facts_share_allocations() {
        let plot = crate::PlotWidgetBuilder::new().build().unwrap();
        let mut state = PlotState::default();
        state.bounds = Rectangle { x: 0.0, y: 0.0, width: 640.0, height: 360.0 };
        state.camera = Camera::new(640, 360);
        state.update_ticks(&plot);
        let first = state.clone();
        state.update_ticks(&plot);
        assert!(Arc::ptr_eq(&first.x_ticks, &state.x_ticks));
        assert!(Arc::ptr_eq(&first.y_ticks, &state.y_ticks));
        assert!(Arc::ptr_eq(&first.points, &state.points));
        assert!(!state.sync_highlighted_points_from_widget(&plot));
        state.bounds.width = 800.0;
        state.update_ticks(&plot);
        assert!(!Arc::ptr_eq(&first.x_ticks, &state.x_ticks));

        let mut plot = crate::PlotWidgetBuilder::new().with_tick_label_size(11.0)
            .with_style(crate::flat_style).build().unwrap();
        plot.set_compact_axes(false);
        let theme = Theme::dark(None);
        let style = plot.update_style(&theme);
        assert!(style.frame.background.is_none() && style.plot_area.background.is_none());
        assert!(style.grid.horizontal_only && style.controls_panel.background.is_some());
        assert_eq!(style.tick_label_color, theme.tokens().neutral_foreground2);
        assert_eq!(style.grid.major, theme.tokens().neutral_stroke1);
        plot.set_x_lim(0., 100.);
        plot.set_y_lim(0.00001, 0.00005);
        let mut state = PlotState::default();
        for (width, expected) in [(259., 3), (260., 5), (499., 5), (500., 9)] {
            let area = Rectangle::with_size(iced::Size::new(width, 150.));
            mount(&mut plot, &mut state, area);
            assert_eq!(state.x_ticks.len(), expected);
            assert_eq!(state.y_ticks.len(), 5);
            assert!(state.y_ticks.iter().all(|tick| tick.label.as_ref().unwrap().contains('e')));
            let mut end = 0.0;
            for tick in state.x_ticks.iter() {
                let start = (tick.screen_pos - 0.5 * tick.extent).clamp(0., width - tick.extent);
                assert!(start >= end);
                end = start + tick.extent;
                assert!(end <= width);
            }
            let ticks = state.x_ticks.clone();
            mount(&mut plot, &mut state, area);
            assert!(Arc::ptr_eq(&ticks, &state.x_ticks));
        }
        let narrow = ticks::compact([0.062, 0.123], AxisScale::Linear, 110., 11., true, false);
        assert!(narrow.len() < 3 && narrow.iter().all(|tick| tick.tick.value.fract() != 0.));
        let steps = ticks::compact([10., 12.], AxisScale::Linear, 600., 11., true, true);
        assert!(steps.iter().map(|tick| tick.tick.value).eq([10., 11., 12.]));
        let log = ticks::compact([-3., 2.], AxisScale::Log { base: 10. }, 150., 11., false, false);
        assert_eq!(log.len(), 5);
        for tick in log {
            let position = (2.0 - tick.tick.value.log10()) * 30.;
            assert!((f64::from(tick.screen_pos) - position).abs() < 0.001);
        }

        let short = Rectangle::with_size(iced::Size::new(120., 84.));
        let sparse = Series::new(
            vec![[0., 0.], [f64::NAN; 2], [0.6, 0.4], [1., 1.]],
            MarkerStyle::circle(3.), crate::LineStyle::solid().with_pixel_width(2.2),
        ).with_marker_placement(crate::MarkerPlacement::LastAndIsolated { radius: 3.3 });
        let mut plot = crate::PlotWidgetBuilder::new().add_series(sparse).build().unwrap();
        plot.set_compact_axes(false);
        let mut state = PlotState::default();
        mount(&mut plot, &mut state, short);
        let camera = state.camera;
        let mut dots = Vec::new();
        plot.visit_ink(|_, [x, y], _, radius| {
            assert!(x.min(short.width - x) >= radius);
            assert!(y.min(short.height - y) >= radius);
            if radius >= 3.0 { dots.push(radius); }
        });
        assert_eq!(dots, [3., 3.3]);
        state = PlotState::default();
        mount(&mut plot, &mut state, short);
        assert_eq!(state.camera, camera);
        plot.set_y_lim(0., 1.);
        mount(&mut plot, &mut state, short);
        assert_eq!(state.camera.half_extents.x, camera.half_extents.x);
        assert_eq!(state.camera.half_extents.y, 0.525);
    }
}
