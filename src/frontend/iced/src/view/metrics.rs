//! Bounded visual summaries; native records remain authoritative history.
mod catalog;
/// Maintains plot widgets and maps retained observations to interactive series.
mod chart;
/// Bounds the visual history retained for each metric curve.
mod history;
/// Separates live and saved run histories and reconciles incoming records.
mod sources;
use crate::fluent_theme::Element;
use crate::studio::layout::{Number, number};
mod controls;
use catalog::Metric;
pub use catalog::{Chart, Group};
use chart::RetainedChart;
pub(crate) use controls::ChartControls;

/// Borrows one metrics component for consistent inspector and workspace rendering.
pub(crate) struct Dashboard<'a> {
    /// Owner of the retained histories and interactive plot state.
    component: &'a Component,
    /// Menu and reading projections for the same prepared page.
    controls: ChartControls<'a>,
    /// Current selection and layout shared across dashboard views.
    page: ChartPage,
}

/// Chooses an optional panel in the metrics toolbar.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Selector {
    /// Offer recorded sources and the selected output summary.
    Sources,
    /// Choose which charts are included in the dashboard.
    Charts,
    /// Adjust plot axes, sampling and outlier handling.
    Display,
}

/// Carries dashboard choices, viewport measurements and per-chart input.
#[derive(Debug, Clone)]
pub enum Message {
    /// Change whether a chart participates in the paginated selection.
    Visible(
        /// Chart whose selection is being changed.
        Chart,
        /// Whether the chart should appear in the selection.
        bool,
    ),
    /// Switch to a recorded metric stream in the current run.
    Source(
        /// Native identity of the requested stream.
        crate::generated::TrainingMetricSource,
    ),
    /// Switch between plots and the selected output summary.
    SelectedOutput(
        /// Whether to present the selected output when available.
        bool,
    ),
    /// Restore the main chart selection and return to the first page.
    Reset,
    /// Toggle a toolbar panel, closing it if already open.
    Selector(
        /// Panel to toggle independently of chart selection.
        Selector,
    ),
    /// Navigate to another page of selected plots.
    Page(
        /// Zero-based page request clamped when preparing the dashboard.
        usize,
    ),
    /// Report the measured plot area for a responsive grid.
    PlotSize(
        /// Available logical width and height inside the mounted frame.
        iced::Size,
    ),
    /// Filter chart choices by visual category.
    Group(
        /// Category to display in the chart selector.
        catalog::Group,
    ),
    /// Show a single chart or return to the grid.
    Expand(
        /// Chart to enlarge, with absence restoring the grid.
        Option<Chart>,
    ),
    /// Change the coordinate used on the horizontal axis.
    Epoch(
        /// Use epochs when true and optimizer steps otherwise.
        bool,
    ),
    /// Change the scale of loss curves.
    Log(
        /// Whether loss uses a base-ten logarithmic axis.
        bool,
    ),
    /// Change the spacing of sampled observations.
    StepFrequency(
        /// Minimum optimizer step distance, clamped to at least one.
        u64,
    ),
    /// Adjust how automatic vertical ranges treat extreme values.
    IgnoreOutliers(
        /// Whether to exclude vertical outliers during range fitting.
        bool,
    ),
    /// Forward interaction to a retained plot widget.
    Plot(
        /// Target chart whose interaction state should change.
        Chart,
        /// Plot library event delivered to the indicated chart.
        iced_plot::PlotUiMessage,
    ),
}
/// Read-only rendered-view facts, collected only by enabled acceptance workflows.
#[derive(Debug, Clone)]
pub(crate) struct ChartView {
    /// Rendered horizontal and vertical axis ranges.
    pub ranges: [[f64; 2]; 2],
    /// Measured plot rectangle in logical pixels.
    pub plot_bounds: iced::Rectangle,
    /// Whether the rendered legend is folded.
    pub legend_collapsed: bool,
    /// Control identity for interacting with the rendered legend.
    pub legend_control: String,
    /// Control identity of the plot's interactive area.
    pub plot_area_control: String,
    /// Whether the prepared page includes this chart.
    pub visible: bool,
}
/// Records grid constraints derived from the measured plot viewport.
#[derive(Clone, Copy, PartialEq)]
struct GridSize {
    /// Column count chosen to favor tiles close to four by three.
    columns: usize,
    /// Available rows after accounting for minimum height and orientation.
    rows: usize,
    /// Horizontal tracks that fit before applying the design column cap.
    width_tracks: usize,
    /// Spacing between plots in logical pixels.
    gap: f32,
    /// Measured vertical extent in logical pixels, at least one.
    height: f32,
    /// Preferred lower bound on row height in logical pixels.
    minimum: f32,
    /// Fraction reserved by the layout for a single leading plot.
    share: f32,
    /// Whether width reaches one and a half times height.
    wide: bool,
}
impl GridSize {
    /// Choose the closest four-by-three tile proportions, favoring more columns on ties and
    /// allowing extra rows in portrait.
    fn measured(size: iced::Size) -> Self {
        let width = size.width.max(1.0);
        let height = size.height.max(1.0);
        let gap = number(Number::PlotGap).min(height / 2.0);
        let tracks = |extent: f32, minimum: f32| {
            ((extent + gap) / (minimum + gap)).floor().max(1.0) as usize
        };
        let width_tracks = tracks(width, number(Number::PlotMinWidth).max(1.0));
        let limit = width_tracks.min(number(Number::PlotColumns).clamp(1.0, 8.0) as usize);
        // Pick the closest full-page tile to 4:3. Two rows suit landscapes,
        // three suit square and portrait frames. Favor more columns on a tie.
        let rows = if width > height { 2 } else { 3 };
        let aspect = width / height;
        let error = |columns: &usize| (aspect * rows as f32 / *columns as f32 - 4.0 / 3.0).abs();
        let columns = (1..=limit)
            .rev()
            .min_by(|a, b| error(a).total_cmp(&error(b)))
            .unwrap();
        let mut minimum = number(Number::PlotMinHeight).max(1.0);
        if limit == 1 {
            minimum = minimum.min(140.0);
        }
        let rows = tracks(height, minimum).min(if columns == 1 { 3 } else { rows });
        Self {
            columns,
            rows,
            width_tracks,
            gap,
            height,
            minimum,
            share: number(Number::LeadPlot).clamp(0.0, 1.0),
            wide: width >= 1.5 * height,
        }
    }

    /// Limit a narrow three-by-two grid to four tiles when five charts are selected.
    fn capacity(self, selected: usize) -> usize {
        // Keep the first four main charts in pairs at ordinary desktop widths.
        // A spare track gives the denser row of a 2+3 split room to grow.
        if selected == 5 && self.columns == 3 && self.rows == 2 && self.width_tracks < 4 {
            return 4;
        }
        self.columns * self.rows
    }

    /// Balance shorter rows above longer ones with no empty tiles, honoring the lead share for
    /// three plots.
    fn layout(self, count: usize) -> [PlotRows; 2] {
        if count == 0 {
            return Default::default();
        }
        let rows = match count {
            2 if !self.wide && self.rows >= 2 => 2,
            3 | 4 if self.columns >= 2 && self.rows >= 2 => 2,
            _ => count.div_ceil(self.columns),
        };
        let height = self.height - self.gap * (rows - 1) as f32;
        let columns = count.div_ceil(rows);
        let shorter = columns * rows - count;
        if shorter == 0 {
            return [
                PlotRows::default(),
                PlotRows::new(rows, columns, height / rows as f32),
            ];
        }
        // Taller rows compensate for wider tiles. Keep the authored lead
        // share for one-over-two and reserve the minimum for every other row.
        let full = rows - shorter;
        let share = if count == 3 && self.share > 0.0 {
            self.share
        } else {
            (shorter * columns) as f32 / (shorter * columns + full * (columns - 1)) as f32
        };
        let minimum = self.minimum.min(height / rows as f32);
        let upper =
            (height * share).clamp(minimum * shorter as f32, height - minimum * full as f32);
        [
            PlotRows::new(shorter, columns - 1, upper / shorter as f32),
            PlotRows::new(full, columns, (height - upper) / full as f32),
        ]
    }
}

/// Represents consecutive rows sharing one tile width and height.
#[derive(Debug, Clone, Copy, Default)]
struct PlotRows {
    /// Number of identical rows in this part of the grid.
    rows: usize,
    /// Number of plots in each row of this group.
    columns: usize,
    /// Logical pixel height assigned to every plot in these rows.
    tile_height: f32,
}
impl PlotRows {
    /// Record uniform row geometry for a calculated grid section.
    fn new(rows: usize, columns: usize, tile_height: f32) -> Self {
        Self {
            rows,
            columns,
            tile_height,
        }
    }
    /// Return the total number of tiles in these rows.
    fn count(self) -> usize {
        self.rows * self.columns
    }
    /// Add tile heights and internal gaps in logical pixels.
    fn height(self, gap: f32) -> f32 {
        self.rows as f32 * self.tile_height + self.rows.saturating_sub(1) as f32 * gap
    }
}

/// Describes the selected subset of plots and its measured arrangement.
#[derive(Debug, Clone, Copy)]
pub(crate) struct ChartPage {
    /// Number of charts selected across every page.
    selected_count: usize,
    /// Zero-based page currently assigned to the grid.
    pub(crate) index: usize,
    /// Number of pages for the current selection and capacity.
    pub(crate) pages: usize,
    /// Bit mask of charts mounted on this page.
    visible: u16,
    /// Logical pixel spacing used between adjacent chart tiles.
    pub(crate) gap: f32,
    /// Up to two uniform row groups in display order.
    grids: [PlotRows; 2],
}
impl ChartPage {
    /// Report whether the chart participates in this page's layout.
    pub(crate) fn contains(&self, kind: Chart) -> bool {
        self.visible & kind.bit() != 0
    }
    /// Yield the tile count and logical tile height of each displayed row.
    pub(crate) fn rows(&self) -> impl Iterator<Item = (usize, f32)> {
        self.grids
            .into_iter()
            .flat_map(|grid| std::iter::repeat_n((grid.columns, grid.tile_height), grid.rows))
    }
}
/// Owns bounded metric histories and reusable plots for Train.
pub struct Component {
    /// Interactive widgets indexed by catalog chart identity.
    charts: Vec<RetainedChart>,
    /// Ordered definitions linking native observations to visual series.
    metrics: Vec<Metric>,
    /// Whether to plot epochs instead of optimizer steps.
    epoch: bool,
    /// Whether loss charts use logarithmic vertical coordinates.
    log: bool,
    /// Minimum optimizer step separation between ordinary plotted samples.
    step_frequency: u64,
    /// Whether automatic vertical range fitting discounts outliers.
    ignore_outliers: bool,
    /// Open toolbar menu, absent when all menus are closed.
    selector: Option<Selector>,
    /// Grid page retained while a single chart is expanded.
    page: usize,
    /// Last measured layout or initial capacity for the whole selection.
    grid_size: GridSize,
    /// Visual category used by the filtered chart menu.
    group: catalog::Group,
    /// Single chart occupying the plot area, if any.
    expanded: Option<Chart>,
    /// Retained histories for the running training source.
    live: sources::SourceHistories,
    /// Separate histories for the selected output directory.
    saved: sources::SourceHistories,
    /// Whether the saved history pool supplies the current view.
    saved_selected: bool,
    /// Whether plots are withheld pending native admission of a run.
    awaiting_admission: bool,
}
impl Default for Component {
    /// Initialize both history pools and prepare room for all selected charts until the viewport is
    /// measured.
    fn default() -> Self {
        let metrics = catalog::catalog();
        Self {
            charts: RetainedChart::from_catalog(&metrics),
            live: sources::SourceHistories::new(&metrics),
            saved: sources::SourceHistories::new(&metrics),
            saved_selected: false,
            awaiting_admission: false,
            metrics,
            epoch: true,
            log: false,
            step_frequency: 3,
            ignore_outliers: false,
            selector: None,
            page: 0,
            // Prepare the whole selection until the mounted grid reports its size.
            grid_size: GridSize {
                columns: 1,
                rows: Chart::ALL.len(),
                width_tracks: 1,
                gap: 0.0,
                height: 0.0,
                minimum: 0.0,
                share: 0.0,
                wide: false,
            },
            group: catalog::Group::Training,
            expanded: None,
        }
    }
}
impl Component {
    /// Borrow the requested visible plot with data, or the first eligible plot without a request.
    pub(crate) fn visible_plot(&self, selected: Option<Chart>) -> Option<&iced_plot::PlotWidget> {
        let page = self.prepared_page();
        let eligible =
            |chart: &&RetainedChart| page.contains(chart.kind) && chart.has_data(self.history());
        let chart = match selected {
            Some(kind) => Some(&self.charts[kind as usize]).filter(eligible),
            None => self.charts.iter().find(eligible),
        }?;
        Some(&chart.plot)
    }

    /// Inspect a chart's rendered ranges and controls once both ranges and bounds exist.
    pub(crate) fn chart_view(&self, kind: Chart) -> Option<ChartView> {
        let chart = &self.charts[kind as usize];
        Some(ChartView {
            ranges: chart.plot.view_ranges()?,
            plot_bounds: chart.plot.view_bounds()?,
            legend_collapsed: chart.plot.legend_collapsed(),
            legend_control: chart.plot.legend_control_id(),
            plot_area_control: chart.plot.plot_area_control_id(),
            visible: self.prepared_page().contains(kind),
        })
    }
    /// Return selected source, sequence, drop count and latest retained evaluation order when
    /// available after admission.
    pub(crate) fn retained_source_facts(
        &self,
    ) -> Option<(&crate::generated::TrainingMetricSource, u64, u64, u64)> {
        if self.awaiting_admission {
            return None;
        }
        let history = self.history();
        let observation = history
            .curves
            .iter()
            .zip(&self.metrics)
            .filter(|(_, metric)| matches!(metric.source, catalog::Source::Evaluation { .. }))
            .filter_map(|(curve, _)| curve.buckets.back().map(|bucket| bucket.last.order))
            .max()?;
        Some((
            history.source.as_ref()?,
            self.sources().run.sequence?,
            self.sources().run.dropped,
            observation,
        ))
    }
    /// Report saved selection, generation and page, returning neutral values during admission.
    pub(crate) fn retained_run_facts(&self) -> (bool, u64, Option<u64>) {
        if self.awaiting_admission {
            return (false, 0, None);
        }
        (
            self.saved_selected,
            self.sources().generation,
            self.sources().page,
        )
    }
    /// First and last plotted validation steps and segments for the mounted
    /// scratch workflow. Inspect the same buckets used to prepare the AP tile.
    pub(crate) fn evaluation_span(&self) -> Option<[(i64, u64); 2]> {
        if self.awaiting_admission {
            return None;
        }
        let index = self
            .metrics
            .iter()
            .position(|metric| metric.chart == Chart::Ap && metric.source.preference() > 0)?;
        let buckets = &self.history().curves[index].buckets;
        let first = buckets.front()?;
        let last = buckets.back()?;
        Some([
            (first.first.step, first.segment),
            (last.last.step, last.segment),
        ])
    }
    /// Mark all plots for projection from their current histories.
    fn invalidate(&mut self) {
        for chart in &mut self.charts {
            chart.dirty = true;
        }
    }
    /// Replace plot point identities on a source change and invalidate affected charts.
    fn apply_history_changes(&mut self, changes: sources::Changes) {
        for chart in &mut self.charts {
            if changes.source_replaced {
                chart.plot.replace_point_source();
            }
            chart.dirty |= changes.charts & chart.kind.bit() != 0;
        }
    }
    /// Borrow the history pool selected for display.
    fn sources(&self) -> &sources::SourceHistories {
        if self.saved_selected {
            &self.saved
        } else {
            &self.live
        }
    }
    /// Access the selected pool for source or output changes.
    fn sources_mut(&mut self) -> &mut sources::SourceHistories {
        if self.saved_selected {
            &mut self.saved
        } else {
            &mut self.live
        }
    }
    /// Borrow the active run's selected curve history.
    fn history(&self) -> &history::History {
        self.sources().run.history()
    }
    #[cfg(test)]
    fn clear(&mut self) {
        self.live.clear(&self.metrics);
        self.saved.clear(&self.metrics);
        self.apply_history_changes(sources::Changes::REPLACED);
    }
    /// Refresh visible plots on reconnect while preserving runs for authoritative reconciliation.
    pub fn reset(&mut self, visible: bool) {
        // Transport reconnection retires no run. Bootstrap/rebase decides whether
        // the authoritative run or selected directory actually changed.
        if visible {
            self.prepare();
        }
    }
    /// Reconcile live and saved histories with the model, preserving both pools and plots until
    /// native admission.
    pub fn rebase(&mut self, model: &crate::view_model::ApplicationModel, visible: bool) {
        let output = &model.workflow.output;
        let saved = output.saved();
        let selected = saved.is_some();
        // Keep both pools and the current plot identities intact until native admission.
        self.awaiting_admission = !selected
            && model.workflow.training.as_ref().is_some_and(|training| {
                output.pending_generation() == Some(training.local.generationfrontier)
            });
        if self.awaiting_admission {
            return;
        }
        let live_changed =
            model
                .workflow
                .training
                .as_ref()
                .map_or_else(sources::Changes::default, |training| {
                    self.live.rebase_live(
                        training,
                        (!selected).then_some(&mut self.saved.run),
                        self.saved_selected,
                        |run| output.can_continue(run),
                        &self.metrics,
                    )
                });
        let saved_changed = saved.map_or_else(sources::Changes::default, |saved| {
            self.saved.rebase_saved(
                &saved.directory,
                saved.run.as_ref(),
                saved.page.as_ref(),
                &self.metrics,
            )
        });
        let changed = if selected != self.saved_selected {
            sources::Changes::REPLACED
        } else if selected {
            saved_changed
        } else {
            live_changed
        };
        self.apply_history_changes(changed);
        self.saved_selected = selected;
        if visible {
            self.prepare();
        }
    }
    /// Apply dashboard input and prepare affected visible plots, ignoring source changes during
    /// admission.
    pub fn update(&mut self, message: Message) {
        match message {
            Message::Source(_) | Message::SelectedOutput(_) if self.awaiting_admission => return,
            Message::Source(source) => {
                if self.sources_mut().select(&source) {
                    self.apply_history_changes(sources::Changes::REPLACED);
                }
            }
            Message::SelectedOutput(value) => self.sources_mut().show_selected_output(value),
            Message::Group(group) => self.group = group,
            Message::Page(page) => self.page = page,
            Message::PlotSize(size) => {
                let grid_size = GridSize::measured(size);
                if self.grid_size == grid_size {
                    return;
                }
                self.grid_size = grid_size;
            }
            Message::Visible(kind, visible) => self.charts[kind as usize].visible = visible,
            Message::Reset => {
                self.page = 0;
                for chart in &mut self.charts {
                    chart.visible = chart.kind.main();
                }
                self.expanded = None;
            }
            Message::Selector(panel) => {
                self.selector = (self.selector != Some(panel)).then_some(panel)
            }
            Message::Expand(chart) => self.expanded = chart,
            Message::Epoch(epoch) => {
                self.epoch = epoch;
                self.invalidate();
            }
            Message::Log(log) => {
                if self.log != log {
                    self.log = log;
                    for chart in &mut self.charts {
                        chart.dirty |= chart.kind.loss();
                    }
                }
            }
            Message::StepFrequency(value) => {
                let value = value.max(1);
                if self.step_frequency != value {
                    self.step_frequency = value;
                    self.invalidate();
                }
            }
            Message::IgnoreOutliers(value) => {
                self.ignore_outliers = value;
                for chart in &mut self.charts {
                    chart.plot.set_ignore_y_outliers(value);
                }
            }
            Message::Plot(kind, message) => self.charts[kind as usize].update(message),
        }
        self.prepare();
    }
    /// Compute the clamped grid or expanded tile, omitting plots during admission and selected
    /// output display.
    pub(crate) fn prepared_page(&self) -> ChartPage {
        let grid = self.grid_size;
        let selected = self.charts.iter().filter(|chart| chart.visible);
        let selected_count = selected.clone().count();
        let mut page = ChartPage {
            selected_count,
            index: 0,
            pages: 1,
            visible: 0,
            gap: grid.gap,
            grids: Default::default(),
        };
        if self.awaiting_admission || self.sources().selected_output() {
            return page;
        }
        if let Some(kind) = self.expanded {
            page.visible = kind.bit();
        } else {
            let capacity = grid.capacity(selected_count);
            page.pages = selected_count.div_ceil(capacity);
            page.index = self.page.min(page.pages.saturating_sub(1));
            page.visible = selected
                .skip(page.index * capacity)
                .take(capacity)
                .fold(0, |mask, chart| mask | chart.kind.bit());
        }
        page.grids = grid.layout(page.visible.count_ones() as usize);
        page
    }
    /// Update expansion and refresh plotted points only for the prepared page.
    fn prepare(&mut self) {
        if self.awaiting_admission {
            return;
        }
        let page = self.prepared_page();
        if self.expanded.is_none() && !self.sources().selected_output() {
            self.page = page.index;
        }
        let histories = if self.saved_selected {
            &self.saved
        } else {
            &self.live
        };
        let expanded = self.expanded.filter(|_| !histories.selected_output());
        let history = histories.run.history();
        for chart in &mut self.charts {
            chart.set_expanded(expanded == Some(chart.kind));
            if page.contains(chart.kind) {
                chart.prepare(history, self.epoch, self.log, self.step_frequency);
            }
        }
    }
    /// Describe a recorded stream by scope, model where relevant and weight choice.
    pub(crate) fn source_label(source: &crate::generated::TrainingMetricSource) -> String {
        use crate::generated::{EvaluatedWeights, TrainingRecordScope};
        let weights = match source.weights {
            EvaluatedWeights::Ordinary => "Ordinary",
            EvaluatedWeights::Ema => "EMA",
            EvaluatedWeights::Soup => "Soup",
        };
        match source.scope {
            TrainingRecordScope::SynchronizedSession => format!("Synchronized · {weights}"),
            TrainingRecordScope::Session => format!("Session · {weights}"),
            TrainingRecordScope::Model => format!("Model {} · {weights}", source.modelid),
            TrainingRecordScope::SelectedOutput => {
                format!("Selected model {} · {weights}", source.modelid)
            }
        }
    }
    /// Project controls and layout together for a consistent render.
    pub(crate) fn dashboard(&self) -> Dashboard<'_> {
        let page = self.prepared_page();
        Dashboard {
            component: self,
            controls: ChartControls::new(self, &page),
            page,
        }
    }
}

impl<'a> Dashboard<'a> {
    /// Render chart selection controls that emit visibility changes.
    pub(crate) fn inspector(&self) -> Element<'a, Message> {
        use crate::studio::metric_inspector::{self, Action};
        metric_inspector::view(&metric_inspector::State::default(), &self.controls)
            .map(|Action::ChartsVisible(kind, visible)| Message::Visible(kind, visible))
    }

    /// Mount prepared tiles until a new measurement arrives, or show the output summary or empty
    /// state.
    pub(crate) fn workspace(&self, width: f32, height: f32) -> Element<'a, Message> {
        use crate::studio::{
            chart_viewport, metric_blank,
            metric_page::{self, Action},
            metric_selection,
        };
        let component = self.component;
        let histories = component.sources();
        let page = self.page;
        let plots = page.visible != 0 && histories.run.sequence.is_some();
        let workspace = if plots {
            // Studio owns the frame. Measure its filling slot and keep the
            // prepared tiles mounted until the new measurement is reduced.
            iced::widget::sensor(component.plots(&page))
                .key(crate::studio::layout::active().key.as_str())
                // Both corners can be outside the viewport midway through a tall plot.
                .anticipate(height)
                .on_show(Message::PlotSize)
                .on_resize(Message::PlotSize)
                .into()
        } else if let Some(selection) = histories
            .selection()
            .filter(|_| !component.awaiting_admission && histories.selected_output())
        {
            metric_selection::view(&metric_selection::State::default(), selection)
                .map(|event| match event {})
        } else {
            metric_blank::view(!component.awaiting_admission && page.visible == 0)
        };
        metric_page::view(
            &metric_page::State::default(),
            &self.controls,
            width,
            chart_viewport::view(width, height, plots, workspace),
        )
        .map(|action| match action {
            Action::ChartsToggle(panel) => Message::Selector(panel),
            Action::ChartsBack => Message::Expand(None),
            Action::ChartsSource(source) => Message::Source(source),
            Action::ChartsOutput => Message::SelectedOutput(true),
            Action::ChartsGroup(group) => Message::Group(group),
            Action::ChartsReset => Message::Reset,
            Action::ChartsVisible(kind, enabled) => Message::Visible(kind, enabled),
            Action::ChartsAxis(value) => Message::Epoch(value),
            Action::ChartsLogarithmic(value) => Message::Log(value),
            Action::ChartsOutliers(value) => Message::IgnoreOutliers(value),
            Action::ChartsStepFrequency(value) => Message::StepFrequency(value),
            Action::ChartsPage(index) => Message::Page(index),
            Action::ChartsForward(message) => message,
        })
    }
}

impl Component {
    /// Populate measured rows with interactive plots or waiting indicators for missing data.
    fn plots(&self, page: &ChartPage) -> Element<'_, Message> {
        use crate::studio::{metric_plots, metric_title, plot_frame, waiting_plot};
        let history = self.sources().run.history();
        let [upper, lower] = page.grids;
        let mut tiles = page.grids.map(|grid| Vec::with_capacity(grid.count()));
        let visible = self.charts.iter().filter(|chart| page.contains(chart.kind));
        for (index, chart) in visible.enumerate() {
            let kind = chart.kind;
            let reading = chart.reading();
            let header = metric_title::view(
                format!("train.metrics.expand.{kind:?}"),
                kind.label().to_owned(),
                reading
                    .as_ref()
                    .map(|r| iced_plot::compact_reading(r.value))
                    .unwrap_or_default(),
                reading
                    .as_ref()
                    .map(|r| r.label.to_owned())
                    .unwrap_or_default(),
                reading.as_ref().map(|r| r.color),
                Some(Message::Expand(self.expanded.is_none().then_some(kind))),
            );
            let grid = usize::from(index >= upper.count());
            let chart_height = page.grids[grid].tile_height;
            let body = if chart.has_data(history) {
                chart.plot.view_with_header(
                    header,
                    reading.map(|r| r.shape),
                    (chart_height * 0.3).min(128.0),
                    crate::view::shared::tooltip::passive,
                    move |message| Message::Plot(kind, message),
                )
            } else {
                waiting_plot::view(kind.group() == Group::Evaluation, header)
            };
            tiles[grid].push(plot_frame::view(kind, chart_height < 180.0, body));
        }
        let [first, rest] = tiles;
        metric_plots::view(
            page.gap,
            upper.columns,
            upper.height(page.gap),
            lower.columns,
            lower.height(page.gap),
            first,
            rest,
        )
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use crate::generated::*;
    use crate::view_model::test_support::source_catalog;
    use iced::advanced::widget;
    use iced::widget::shader::Program;
    use iced::{Event, Point, Rectangle, Size, mouse};
    use iced_plot::{PlotUiMessage, PlotWidget};
    const BOX_AP50: catalog::Source = catalog::Source::Evaluation {
        kind: EvaluationMetricKind::Box,
        field: MetricSummaryField::Ap50,
    };

    fn metric_model() -> crate::view_model::ApplicationModel {
        let mut model = crate::view_model::test_support::bootstrapped();
        model.workflow.training.as_mut().unwrap().sources.catalog = source_catalog();
        model
    }
    fn begin_fresh_start(
        component: &mut Component,
        model: &mut crate::view_model::ApplicationModel,
    ) -> u64 {
        let generation = model
            .workflow
            .training
            .as_ref()
            .unwrap()
            .local
            .generationfrontier;
        let train = &model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .train;
        model.workflow.output.start(train, None, generation, None);
        component.rebase(model, true);
        generation
    }
    pub(super) fn histories(metrics: &[Metric]) -> sources::SourceHistories {
        let mut histories = sources::SourceHistories::new(metrics);
        histories.run.id = "run".into();
        histories.run.reconcile(&source_catalog(), metrics);
        histories
    }
    pub(crate) fn record() -> TrainingRecord {
        use crate::generated::*;
        TrainingRecord {
            formatversion: 3,
            runid: "run".into(),
            attemptid: "attempt".into(),
            sequence: 1,
            droppedbefore: 0,
            role: TrainingRecordRole::Live,
            evaluatedweights: EvaluatedWeights::Ordinary,
            attemptconfiguration: None,
            progress: TrainingMetricProgress {
                evaluationpurpose: None,
                phase: TrainingPhase::Train,
                scope: TrainingRecordScope::Model,
                sessionid: "session".into(),
                modelid: 0,
                round: 0,
                merge: 0,
                mergeboundary: None,
                artifact: Some(TrainingArtifact {
                    sessionid: "session".into(),
                    modelid: 0,
                    initialization: "init".into(),
                    configuration: "configuration".into(),
                    content: "content".into(),
                    sha256: "digest".into(),
                    path: "scheduled.pt".into(),
                    epoch: 0,
                    attempt: 0,
                    merge: 0,
                    weights: EvaluatedWeights::Ordinary,
                    selectionmetric: Some(0.42),
                    evaluation: Some(evaluation()),
                    validation: "validation".into(),
                }),
                failure: None,
                distribution: None,
                epoch: 1,
                totalepochs: 3,
                completedbatches: 1,
                totalbatches: 10,
                completedimages: 4,
                totalimages: 40,
                completedwaves: 1,
                optimizersteps: 1,
                globaloptimizerstep: 1,
                stepsperepoch: 10,
                trainlanes: 1,
                ranklocal: false,
                trainloss: 1.0,
                classloss: 0.0,
                boxloss: 0.0,
                steploss: 1.0,
                stepclassloss: 0.0,
                stepboxloss: 0.0,
                batchespersecond: 0.0,
                imagespersecond: 0.0,
                elapsedseconds: 1.0,
                scalars: TrainingScalars {
                    gpuutilizationpercent: None,
                    gpumemoryusedbytes: None,
                    gpumemorytotalbytes: None,
                    gputemperaturecelsius: None,
                    total: Some(1.0),
                    classification: None,
                    l1: None,
                    giou: None,
                    maskce: None,
                    maskdice: None,
                    keypointl1: None,
                    keypointfindable: None,
                    keypointvisible: None,
                    keypointnll: None,
                    auxiliaryweighted: None,
                    denoisingweighted: None,
                    correspondenceweighted: None,
                    classerror: None,
                    cardinalityerror: None,
                    learningrate: None,
                    learningratemin: None,
                    learningratemax: None,
                    imagespersecond: None,
                },
                epochgloballoss: None,
                valloss: None,
                val: None,
                test: None,
                checkpointpath: String::new(),
                fullcheckpointpath: String::new(),
            },
        }
    }

    pub(crate) fn evaluation() -> EvalSummary {
        EvalSummary {
            bbox: MetricSummary {
                ap: 0.42,
                ap50: 0.65,
                ap75: 0.37,
                available: true,
                averagerecall: [Some(0.2), Some(0.4), Some(0.6)],
                detectionlimits: [1, 10, 300],
                areaap: [Some(0.1), None, Some(0.7)],
                areaar: [Some(0.2), None, Some(0.8)],
                confidence: ConfidenceMetrics {
                    precision: 0.8,
                    recall: 0.5,
                    f1: 0.615,
                },
                confidencethreshold: 0.5,
            },
            mask: None,
            keypoint: None,
            modeldetectionbudget: 300,
        }
    }
    fn curve<'a>(
        history: &'a sources::SourceHistories,
        metrics: &[Metric],
        chart: Chart,
    ) -> &'a history::Curve {
        &history.run.history().curves[metrics.iter().position(|m| m.chart == chart).unwrap()]
    }
    fn field_curve<'a>(
        history: &'a sources::SourceHistories,
        metrics: &[Metric],
        source: catalog::Source,
    ) -> &'a history::Curve {
        &history.run.history().curves[metrics
            .iter()
            .position(|m| match (m.source, source) {
                (catalog::Source::Scalar(a), catalog::Source::Scalar(b)) => a == b,
                (
                    catalog::Source::Evaluation { kind: a, field: af },
                    catalog::Source::Evaluation { kind: b, field: bf },
                ) => a == b && af == bf,
                _ => false,
            })
            .unwrap()]
    }
    fn install_live_observation(
        model: &mut crate::view_model::ApplicationModel,
        current: TrainingRecord,
        observation: TrainingRecord,
    ) {
        let training = model.workflow.training.as_mut().unwrap();
        training.metrics = Some(current);
        let source = observation.metric_source();
        training.sources.catalog.defaultsource = Some(source.clone());
        training.sources.catalog.available = vec![source];
        training.sources.observations = vec![observation];
    }
    #[test]
    fn coalesced_live_projection_keeps_current_progress_and_original_ema_observation() {
        let mut model = metric_model();
        let mut observation = record();
        observation.sequence = 3;
        observation.role = TrainingRecordRole::Epoch;
        observation.evaluatedweights = EvaluatedWeights::Ema;
        observation.progress.phase = TrainingPhase::EpochComplete;
        observation.progress.modelid = 4;
        observation.progress.artifact.as_mut().unwrap().modelid = 4;
        observation.progress.artifact.as_mut().unwrap().weights = EvaluatedWeights::Ema;
        observation.progress.val = Some(evaluation());
        let mut current = record();
        current.sequence = 10;
        current.role = TrainingRecordRole::Epoch;
        current.progress.scope = TrainingRecordScope::Session;
        current.progress.artifact = None;
        current.progress.val = None;
        current.progress.scalars.total = None;
        current.progress.fullcheckpointpath = "session.json".into();
        install_live_observation(&mut model, current.clone(), observation);
        let mut component = Component::default();
        component.rebase(&model, false);
        component.rebase(&model, false);
        assert_eq!(component.live.run.sequence, Some(10));
        let ap = field_curve(&component.live, &component.metrics, BOX_AP50);
        assert_eq!(ap.buckets.len(), 1);
        assert_eq!(ap.buckets[0].first.order, 3);
        assert!(
            curve(&component.live, &component.metrics, Chart::Loss)
                .buckets
                .is_empty()
        );
        assert_eq!(
            model.workflow.training.as_ref().unwrap().metrics.as_ref(),
            Some(&current)
        );
    }
    #[test]
    fn late_native_observation_reconciles_provisional_live_source_once() {
        for synchronized in [false, true] {
            let mut model = metric_model();
            model
                .settings_snapshot
                .as_mut()
                .unwrap()
                .settingsstate
                .workflows
                .train
                .request
                .useema = synchronized;
            let mut current = record();
            current.sequence = 10;
            current.droppedbefore = 2;
            current.progress.artifact = None;
            model.workflow.training.as_mut().unwrap().metrics = Some(current.clone());
            let mut component = Component::default();
            component.rebase(&model, false);
            assert_eq!(
                curve(&component.live, &component.metrics, Chart::Loss)
                    .buckets
                    .len(),
                1
            );

            let mut observation = record();
            observation.sequence = 11;
            observation.droppedbefore = 2;
            observation.role = TrainingRecordRole::Epoch;
            observation.progress.phase = TrainingPhase::EpochComplete;
            observation.progress.scope = if synchronized {
                TrainingRecordScope::SynchronizedSession
            } else {
                TrainingRecordScope::Model
            };
            observation.progress.modelid = if synchronized { 0 } else { 4 };
            observation.evaluatedweights = if synchronized {
                EvaluatedWeights::Ordinary
            } else {
                EvaluatedWeights::Ema
            };
            let artifact = observation.progress.artifact.as_mut().unwrap();
            artifact.modelid = observation.progress.modelid;
            artifact.weights = observation.evaluatedweights;
            observation.progress.val = Some(evaluation());
            current.sequence = 12;
            current.droppedbefore = 3;
            current.progress.elapsedseconds = 3.0;
            current.progress.modelid = artifact.modelid;
            current.progress.scalars.total = Some(7.0);
            install_live_observation(&mut model, current.clone(), observation);
            component.rebase(&model, false);
            component.rebase(&model, false);
            assert_eq!(component.live.run.sequence, Some(12));
            assert_eq!(component.live.run.dropped, 3);
            let ap = field_curve(&component.live, &component.metrics, BOX_AP50);
            assert_eq!(ap.buckets.len(), 1);
            assert_eq!(ap.buckets[0].first.order, 11);
            let loss = curve(&component.live, &component.metrics, Chart::Loss);
            // Weight-kind correction leaves the same model's truthful losses;
            // a model correction discards the provisional model's points.
            assert_eq!(loss.buckets.len(), if synchronized { 0 } else { 1 });
            if !synchronized {
                assert_eq!(loss.buckets.back().unwrap().last.value, 7.0);
            }
            assert_eq!(
                model.workflow.training.as_ref().unwrap().metrics.as_ref(),
                Some(&current)
            );

            // Mutable settings and plot-storage reset cannot supersede the
            // native source already established for this attempt.
            component.clear();
            component.rebase(&model, false);
            assert_eq!(
                field_curve(&component.live, &component.metrics, BOX_AP50)
                    .buckets
                    .len(),
                1
            );
            assert_eq!(component.live.run.sequence, Some(12));

            let training = model.workflow.training.as_mut().unwrap();
            let observation = training.sources.observations.first_mut().unwrap();
            observation.attemptid = "next-attempt".into();
            observation.sequence = 0;
            observation.progress.scope = TrainingRecordScope::Model;
            observation.progress.modelid = 5;
            observation.progress.artifact.as_mut().unwrap().modelid = 5;
            let source = observation.metric_source();
            training.sources.catalog.defaultsource = Some(source.clone());
            training.sources.catalog.available = vec![source];
            let current = training.metrics.as_mut().unwrap();
            current.attemptid = "next-attempt".into();
            current.sequence = 1;
            current.droppedbefore = 0;
            current.progress.modelid = 5;
            component.rebase(&model, false);
            assert_eq!(component.live.run.sequence, Some(1));
            assert_eq!(component.live.run.dropped, 0);
            assert_eq!(
                curve(&component.live, &component.metrics, Chart::Loss)
                    .buckets
                    .len(),
                1
            );
            assert_eq!(
                field_curve(&component.live, &component.metrics, BOX_AP50)
                    .buckets
                    .len(),
                1
            );
        }
    }
    #[test]
    fn saved_page_replay_selects_ema_without_session_gaps() {
        let mut model = metric_model();
        let run = select_saved_run(&mut model);
        run.configuration.useema = true;
        run.sources.defaultsource.as_mut().unwrap().weights = EvaluatedWeights::Ema;
        run.sources.available[0].weights = EvaluatedWeights::Ema;
        let mut ordinary = record();
        ordinary.runid = "saved".into();
        ordinary.sequence = 0;
        ordinary.role = TrainingRecordRole::Epoch;
        ordinary.progress.scope = TrainingRecordScope::SynchronizedSession;
        ordinary.progress.val = Some(evaluation());
        let mut ema = ordinary.clone();
        ema.sequence = 1;
        ema.progress.scope = TrainingRecordScope::Model;
        ema.evaluatedweights = EvaluatedWeights::Ema;
        ema.progress.artifact.as_mut().unwrap().weights = EvaluatedWeights::Ema;
        ema.progress.val.as_mut().unwrap().bbox.ap50 = 0.9;
        let mut session = ema.clone();
        session.sequence = 2;
        session.progress.scope = TrainingRecordScope::Session;
        session.progress.artifact = None;
        session.progress.val = None;
        session.progress.scalars.total = None;
        model.workflow.output.saved_mut().unwrap().page =
            Some(completed_page(vec![ordinary, ema, session]));
        let mut component = Component::default();
        component.rebase(&model, false);
        component.rebase(&model, false);
        let ap = field_curve(&component.saved, &component.metrics, BOX_AP50);
        assert_eq!(ap.buckets.len(), 1);
        assert_eq!(ap.buckets[0].first.value, 0.9);
        let loss = curve(&component.saved, &component.metrics, Chart::Loss);
        assert_eq!(loss.buckets.len(), 1);
        assert!(!loss.missing);
        assert_eq!(component.saved.run.sequence, Some(2));
    }
    #[test]
    fn sparse_validation_uses_completed_epochs_without_live_or_terminal_duplicates() {
        let metrics = catalog::catalog();
        let mut history = histories(&metrics);
        let mut sample = record();
        history.ingest(&sample, &metrics);
        assert!(field_curve(&history, &metrics, BOX_AP50).buckets.is_empty());
        for epoch in 0..2 {
            sample.sequence += 1;
            sample.role = TrainingRecordRole::Epoch;
            sample.progress.epoch = epoch;
            sample.progress.val = Some(evaluation());
            history.ingest(&sample, &metrics);
            sample.sequence += 1;
            sample.role = TrainingRecordRole::Live;
            sample.progress.val = None;
            history.ingest(&sample, &metrics);
        }
        let ap = field_curve(&history, &metrics, BOX_AP50);
        assert_eq!(ap.buckets.len(), 2);
        assert_eq!(ap.buckets[0].first.value, 0.65);
        assert_eq!(ap.buckets[0].first.epoch, 1.0);
        assert_eq!(ap.buckets[1].first.epoch, 2.0);
        assert_eq!(ap.buckets[0].segment, ap.buckets[1].segment);
        sample.sequence += 1;
        sample.role = TrainingRecordRole::Terminal;
        sample.progress.val = Some(evaluation());
        sample.progress.test = Some(evaluation());
        history.ingest(&sample, &metrics);
        assert_eq!(field_curve(&history, &metrics, BOX_AP50).buckets.len(), 2);
    }
    #[test]
    fn validation_connects_consecutive_epochs_across_live_drops_and_resume() {
        let metrics = catalog::catalog();
        let mut history = histories(&metrics);
        let mut sample = record();
        sample.role = TrainingRecordRole::Epoch;
        sample.progress.val = Some(evaluation());
        for (epoch, sequence, attempt) in [(0, 7, "a"), (1, 42, "a"), (2, 7, "b"), (4, 8, "b")] {
            sample.attemptid = attempt.into();
            sample.sequence = sequence;
            sample.droppedbefore = sequence;
            sample.progress.epoch = epoch;
            sample.progress.globaloptimizerstep = i64::from(epoch) * 10;
            history.ingest(&sample, &metrics);
        }
        let ap = &field_curve(&history, &metrics, BOX_AP50).buckets;
        assert_eq!(ap.len(), 4);
        assert_eq!(ap[0].segment, ap[1].segment);
        assert_eq!(ap[1].segment, ap[2].segment);
        assert_ne!(ap[2].segment, ap[3].segment);
    }

    #[test]
    fn gaps_invalid_evaluations_and_repeated_epochs_never_join() {
        let metrics = catalog::catalog();
        let mut history = histories(&metrics);
        let mut sample = record();
        sample.role = TrainingRecordRole::Epoch;
        sample.progress.val = Some(evaluation());
        history.ingest(&sample, &metrics);
        for missing in [true, false] {
            sample.sequence += if missing { 1 } else { 2 };
            sample.progress.epoch += 1;
            sample.progress.val.as_mut().unwrap().bbox.ap50 = f64::NAN;
            history.ingest(&sample, &metrics);
            sample.sequence += 1;
            sample.progress.epoch += 1;
            sample.progress.val = Some(evaluation());
            history.ingest(&sample, &metrics);
        }
        sample.attemptid = "resume".into();
        sample.sequence = 0;
        history.ingest(&sample, &metrics);
        let ap = field_curve(&history, &metrics, BOX_AP50);
        assert_eq!(ap.buckets.len(), 4);
        assert!(
            ap.buckets
                .iter()
                .zip(ap.buckets.iter().skip(1))
                .all(|(a, b)| a.segment != b.segment)
        );

        for (minimum, lost) in [(0., 0.), (-2., -1.)] {
            let mut component = Component::default();
            component.live = histories(&component.metrics);
            let mut sample = record();
            // Ingest offscreen. The second merge retains steps 1, 2 and 4,
            // discarding the nonpositive observation between the two positives.
            for step in 1..=193 {
                sample.sequence = step;
                sample.progress.globaloptimizerstep = step as i64;
                sample.progress.scalars.total = Some(match step {
                    1 => minimum,
                    2 => 3.,
                    3 => lost,
                    4 => 2.,
                    _ => 1.,
                });
                component.live.ingest(&sample, &component.metrics);
            }
            assert!(component.history().curves[0].buckets.len() <= history::BUCKETS);
            assert!(component.charts[0].series[0].shape.is_none());
            component.update(Message::Epoch(false));
            for frequency in [1, 3] {
                component.update(Message::StepFrequency(frequency));
                for log in [false, true, false] {
                    component.update(Message::Log(log));
                    let chart = &component.charts[0];
                    let reading = chart.reading().unwrap();
                    assert_eq!(reading.value, 1.);
                    let positions = &chart.plot.visible_series(reading.shape).unwrap().positions;
                    assert_eq!(positions[0], [1., minimum]);
                    if log {
                        assert_eq!(positions[1], [2., 3.]);
                        assert!(positions[2].iter().all(|v| v.is_nan()));
                        assert_eq!(positions[3], [4., 2.]);
                    } else {
                        assert_eq!(positions[if frequency == 1 { 2 } else { 1 }], [4., 2.]);
                        assert!(positions.iter().all(|point| point[1].is_finite()));
                    }
                }
            }
        }
    }
    #[test]
    fn evaluation_availability_caps_and_nonfinite_leaves_are_honest() {
        let metrics = catalog::catalog();
        let mut history = histories(&metrics);
        let mut sample = record();
        sample.role = TrainingRecordRole::Epoch;
        sample.progress.val = Some(evaluation());
        sample.progress.val.as_mut().unwrap().bbox.available = false;
        history.ingest(&sample, &metrics);
        assert!(curve(&history, &metrics, Chart::Ap).buckets.is_empty());
        sample.sequence += 1;
        sample.progress.epoch += 1;
        let bbox = &mut sample.progress.val.as_mut().unwrap().bbox;
        bbox.available = true;
        bbox.detectionlimits = [2, 23, 456];
        bbox.confidence.precision = f64::INFINITY;
        bbox.areaap[0] = Some(f64::NEG_INFINITY);
        history.ingest(&sample, &metrics);
        assert_eq!(
            curve(&history, &metrics, Chart::Ap).buckets[0].first.value,
            0.42
        );
        assert!(
            curve(&history, &metrics, Chart::Confidence)
                .buckets
                .is_empty()
        );
        assert!(curve(&history, &metrics, Chart::Area).buckets.is_empty());
        let recalls = metrics
            .iter()
            .zip(&history.run.history().curves)
            .filter(|(m, _)| {
                matches!(
                    m.source,
                    catalog::Source::Evaluation {
                        kind: EvaluationMetricKind::Box,
                        field: MetricSummaryField::AverageRecall(_)
                    }
                )
            })
            .map(|(_, c)| c.name.as_str())
            .collect::<Vec<_>>();
        assert_eq!(recalls, ["Box AR@2", "Box AR@23", "Box AR@456"]);
        let mut charts = RetainedChart::from_catalog(&metrics);
        let recall = &mut charts[Chart::AverageRecall as usize];
        recall.prepare(history.run.history(), true, false, 1);
        let reading = recall.reading().unwrap();
        assert_eq!((reading.label, reading.value), ("Box AR@456", 0.6));
        assert_eq!(reading.color, Chart::AverageRecall.color(0));
        let shape = reading.shape;
        recall.update(PlotUiMessage::ToggleSeriesVisibility(shape));
        assert_eq!(recall.reading().unwrap().label, "Box AR@2");
        recall.update(PlotUiMessage::ToggleSeriesVisibility(shape));
        assert_eq!(recall.reading().unwrap().shape, shape);

        let ap = &mut charts[Chart::Ap as usize];
        ap.prepare(history.run.history(), true, false, 1);
        let first = ap.reading().unwrap();
        assert_eq!((first.label, first.value), ("Box AP50:95", 0.42));
        let shape = first.shape;
        let color = first.color;
        let alternate = ap.series[1].shape.unwrap();
        let companion = ap.plot.visible_series(alternate).unwrap().display_color();
        sample.sequence += 1;
        sample.progress.epoch += 1;
        let evaluation = sample.progress.val.as_mut().unwrap();
        evaluation.mask = Some(evaluation.bbox.clone());
        history.ingest(&sample, &metrics);
        ap.dirty = true;
        ap.prepare(history.run.history(), true, false, 1);
        assert_eq!(ap.reading().unwrap().color, color);
        ap.update(PlotUiMessage::ToggleSeriesVisibility(shape));
        let reading = ap.reading().unwrap();
        assert_eq!((reading.shape, reading.color), (alternate, companion));
        let mut colors = Vec::new();
        for id in ap.plot.series_ids() {
            if let Some(series) = ap.plot.visible_series(id) {
                let paint = series.display_color();
                assert!(!colors.contains(&paint));
                assert_ne!(color, paint);
                colors.push(paint);
            }
        }
        assert_eq!(colors.len(), 5);

        // AR labels follow the sampled cap. Another observation under that
        // cap can still advance Latest readings independently of the plot.
        let recall = &mut charts[Chart::AverageRecall as usize];
        for (cap, value, expected) in [
            (500, Some(0.7), ("Box AR@500", 0.7)),
            (500, Some(0.8), ("Box AR@500", 0.7)),
            (700, None, ("Box AR@500", 0.7)),
        ] {
            sample.sequence += 1;
            sample.progress.epoch += 1;
            sample.progress.globaloptimizerstep += 1;
            let bbox = &mut sample.progress.val.as_mut().unwrap().bbox;
            bbox.detectionlimits[2] = cap;
            bbox.averagerecall[2] = value;
            history.ingest(&sample, &metrics);
            recall.dirty = true;
            recall.prepare(history.run.history(), true, false, 3);
            let reading = recall.reading().unwrap();
            assert_eq!((reading.label, reading.value), expected);
        }
        let latest = &history.run.history().curves[recall.series[2].catalog_index];
        assert_eq!(latest.name, "Box AR@500");
        assert_eq!(latest.buckets.back().unwrap().last.value, 0.8);
    }
    #[test]
    fn performance_charts_retain_units_missing_samples_and_visible_geometry() {
        let mut component = Component::default();
        component.live = histories(&component.metrics);
        let mut sample = record();
        sample.progress.scalars.imagespersecond = Some(107.0);
        sample.progress.scalars.gpuutilizationpercent = Some(95.0);
        sample.progress.scalars.gpumemoryusedbytes = Some(20.0 * 1024.0_f64.powi(3));
        sample.progress.scalars.gpumemorytotalbytes = Some(24.0 * 1024.0_f64.powi(3));
        sample.progress.scalars.gputemperaturecelsius = Some(72.0);
        component.live.ingest(&sample, &component.metrics);
        component.prepare();
        for (field, expected) in [
            (TrainingScalarsField::ImagesPerSecond, 107.0),
            (TrainingScalarsField::GpuUtilizationPercent, 95.0),
            (TrainingScalarsField::GpuMemoryUsedBytes, 20.0),
            (TrainingScalarsField::GpuMemoryTotalBytes, 24.0),
            (TrainingScalarsField::GpuTemperatureCelsius, 72.0),
        ] {
            assert_eq!(
                field_curve(
                    &component.live,
                    &component.metrics,
                    catalog::Source::Scalar(field)
                )
                .buckets
                .back()
                .unwrap()
                .last
                .value,
                expected
            );
        }
        for kind in Chart::ALL
            .into_iter()
            .filter(|chart| chart.group() == catalog::Group::Performance)
        {
            let chart = &component.charts[kind as usize];
            assert!(chart.has_data(component.history()));
            assert!(chart.series.iter().all(|series| series.shape.is_none()));
            component.update(Message::Visible(kind, true));
            let chart = &component.charts[kind as usize];
            let shapes: Vec<_> = chart
                .series
                .iter()
                .map(|series| series.shape.unwrap())
                .collect();
            assert_eq!(chart.plot.series_ids(), shapes);
            let reading = chart.reading().unwrap();
            let (label, value) = if kind == Chart::Gpu {
                ("GPU utilization (%)", 95.)
            } else {
                ("Epoch average images / second", 107.)
            };
            assert_eq!((reading.label, reading.value), (label, value));
        }
        sample.sequence += 1;
        sample.progress.elapsedseconds += 1.0;
        sample.progress.epoch += 1;
        sample.progress.globaloptimizerstep += 10;
        sample.progress.scalars.gpuutilizationpercent = None;
        sample.progress.scalars.gputemperaturecelsius = None;
        component.live.ingest(&sample, &component.metrics);
        sample.sequence += 1;
        sample.progress.elapsedseconds += 1.0;
        sample.progress.scalars.gpuutilizationpercent = Some(0.0);
        component.live.ingest(&sample, &component.metrics);
        let utilization = field_curve(
            &component.live,
            &component.metrics,
            catalog::Source::Scalar(TrainingScalarsField::GpuUtilizationPercent),
        );
        assert_eq!(utilization.buckets.len(), 2);
        assert_ne!(
            utilization.buckets[0].segment,
            utilization.buckets[1].segment
        );
        assert_eq!(utilization.buckets[1].last.value, 0.0);
        let gpu = &mut component.charts[Chart::Gpu as usize];
        for (label, value) in [
            ("GPU memory used (GiB)", 20.),
            ("GPU memory total (GiB)", 24.),
            ("GPU temperature (°C)", 72.),
        ] {
            let active = gpu.reading().unwrap().shape;
            gpu.update(PlotUiMessage::ToggleSeriesVisibility(active));
            let reading = gpu.reading().unwrap();
            assert_eq!((reading.label, reading.value), (label, value));
        }
        let last = gpu.reading().unwrap().shape;
        gpu.update(PlotUiMessage::ToggleSeriesVisibility(last));
        assert!(gpu.reading().is_none());
        component.update(Message::Expand(Some(Chart::Gpu)));
        let controls = ChartControls::new(&component, &component.prepared_page());
        assert_eq!(controls.readings.len(), 1);
        let group = controls.readings.iter().next().unwrap();
        assert_eq!(group.kind, Chart::Gpu);
        assert!(
            group
                .iter()
                .map(|row| (row.epoch, row.step, row.value))
                .eq([(2.1, 11, 0.), (2.1, 11, 20.), (2.1, 11, 24.), (1.1, 1, 72.),])
        );
    }
    #[test]
    fn main_charts_retention_controls_and_live_epoch_coordinates() {
        let mut component = Component::default();
        let mut assigned = Vec::new();
        for chart in &component.charts {
            assert!(chart.series.is_sorted_by_key(|series| series.catalog_index));
            for series in &chart.series {
                assert_eq!(component.metrics[series.catalog_index].chart, chart.kind);
                assigned.push(series.catalog_index);
            }
            assert!(!chart.has_data(component.history()));
        }
        assigned.sort_unstable();
        assert!(assigned.into_iter().eq(0..component.metrics.len()));
        assert_eq!(component.charts.iter().filter(|c| c.visible).count(), 5);
        assert!(component.epoch);
        let mut sample = record();
        component.live = histories(&component.metrics);
        component.live.ingest(&sample, &component.metrics);
        component.prepare();
        let shape = component.charts[0].series[0].shape.unwrap();
        assert_eq!(component.charts[0].reading().unwrap().value, 1.);
        assert_eq!(
            component.live.run.history().curves[0].buckets[0]
                .first
                .epoch,
            1.1
        );
        sample.sequence += 1;
        sample.progress.elapsedseconds += 0.2;
        assert_ne!(component.live.ingest(&sample, &component.metrics), 0);
        sample.sequence += 1;
        sample.progress.phase = TrainingPhase::Validate;
        assert_eq!(component.live.ingest(&sample, &component.metrics), 0);
        // The title follows the sampled curve. Latest readings continues
        // to report even the most recent point skipped by step sampling.
        sample.progress.phase = TrainingPhase::Train;
        sample.sequence += 1;
        sample.progress.globaloptimizerstep += 1;
        sample.progress.scalars.total = Some(4.0);
        component.live.ingest(&sample, &component.metrics);
        component.invalidate();
        component.prepare();
        assert_eq!(component.charts[0].reading().unwrap().value, 1.);
        let controls = ChartControls::new(&component, &component.prepared_page());
        assert_eq!(controls.readings.len(), 1);
        let loss = controls.readings.iter().next().unwrap();
        assert_eq!(loss.kind, Chart::Loss);
        let latest = loss.iter().next().unwrap();
        assert_eq!((latest.epoch, latest.step, latest.value), (1.1, 2, 4.));
        component.update(Message::StepFrequency(1));
        assert_eq!(component.charts[0].reading().unwrap().value, 4.);
        for value in [0., -1.] {
            sample.sequence += 1;
            sample.progress.globaloptimizerstep += 1;
            sample.progress.scalars.total = Some(value);
            component.live.ingest(&sample, &component.metrics);
        }
        component.update(Message::Log(true));
        assert_eq!(component.charts[0].reading().unwrap().value, 4.);
        component.update(Message::Log(false));
        assert_eq!(component.charts[0].reading().unwrap().value, -1.);
        component.update(Message::Expand(Some(Chart::Loss)));
        component.update(Message::Expand(None));
        assert_eq!(component.charts[0].series[0].shape, Some(shape));
        for kind in Chart::ALL {
            component.update(Message::Visible(kind, false));
        }
        assert!(component.charts.iter().all(|c| !c.visible));
        component.update(Message::Reset);
        assert_eq!(component.charts.iter().filter(|c| c.visible).count(), 5);
        for kind in Chart::ALL {
            component.update(Message::Visible(kind, true));
        }
        let mut input = DashboardInput::new();
        for (width, columns, capacity, last) in
            [(450.0, 1, 3, 3), (750.0, 2, 4, 1), (910.0, 3, 6, 3)]
        {
            input.redraw_grid(
                &mut component,
                Size::new(width, 511.875),
                &mut Labels::default(),
            );
            component.update(Message::Page(0));
            let page = component.prepared_page();
            assert!(page.rows().all(|(width, _)| width == columns));
            assert_eq!(page.visible.count_ones(), capacity);
            component.update(Message::Page(usize::MAX));
            let page = component.prepared_page();
            assert_eq!(page.index, page.pages - 1);
            assert!(page.contains(Chart::Gpu));
            assert_eq!(page.visible.count_ones(), last);
            if columns == 3 {
                assert!(page.rows().map(|(width, _)| width).eq([1, 2]));
            } else {
                assert!(page.rows().all(|(width, _)| width == 1));
            }
            assert_eq!(component.page, page.index);
            component.update(Message::Visible(Chart::Gpu, false));
            assert!(component.page < component.prepared_page().pages);
            component.update(Message::Visible(Chart::Gpu, true));
        }
        component.update(Message::Reset);
        component.clear();
        component.prepare();
        assert!(component.charts[0].reading().is_none());
        assert_eq!(component.charts[0].series[0].shape, Some(shape));
        component.charts[0]
            .plot
            .update_series(&shape, |s| assert!(s.positions.is_empty()))
            .unwrap();
    }
    type PlotState = <PlotWidget as Program<PlotUiMessage>>::State;

    fn plot_event(
        component: &mut Component,
        kind: Chart,
        state: &mut PlotState,
        event: Event,
        cursor: mouse::Cursor,
    ) -> bool {
        let chart = component
            .charts
            .iter()
            .find(|chart| chart.kind == kind)
            .unwrap();
        let message = Program::update(
            &chart.plot,
            state,
            &event,
            Rectangle::with_size(Size::new(640.0, 360.0)),
            cursor,
        )
        .and_then(|action| action.into_inner().0);
        let published = message.is_some();
        if let Some(message) = message {
            component.update(Message::Plot(kind, message));
        }
        published
    }

    fn redraw_event() -> Event {
        Event::Window(iced::window::Event::RedrawRequested(
            iced::time::Instant::now(),
        ))
    }

    fn redraw(component: &mut Component, kind: Chart, state: &mut PlotState) -> bool {
        plot_event(
            component,
            kind,
            state,
            redraw_event(),
            mouse::Cursor::Unavailable,
        )
    }

    fn pan(component: &mut Component, kind: Chart, state: &mut PlotState) -> [[f64; 2]; 2] {
        let initial = component.chart_view(kind).unwrap().ranges;
        for (event, position) in [
            (
                mouse::Event::ButtonPressed(mouse::Button::Left),
                Point::new(320.0, 180.0),
            ),
            (
                mouse::Event::CursorMoved {
                    position: Point::new(380.0, 200.0),
                },
                Point::new(380.0, 200.0),
            ),
            (
                mouse::Event::ButtonReleased(mouse::Button::Left),
                Point::new(380.0, 200.0),
            ),
        ] {
            plot_event(
                component,
                kind,
                state,
                Event::Mouse(event),
                mouse::Cursor::Available(position),
            );
        }
        plot_event(
            component,
            kind,
            state,
            Event::Mouse(mouse::Event::CursorMoved {
                position: Point::new(-1.0, -1.0),
            }),
            mouse::Cursor::Unavailable,
        );
        redraw(component, kind, state);
        let panned = component.chart_view(kind).unwrap().ranges;
        assert_ne!(panned, initial, "{kind:?} must actually pan");
        panned
    }

    fn dashboard_records(saved: bool) -> Vec<TrainingRecord> {
        [0, 1]
            .into_iter()
            .map(|index| {
                let mut sample = record();
                sample.sequence = index + 1;
                sample.role = TrainingRecordRole::Epoch;
                sample.progress.epoch = index as i32 * 2;
                sample.progress.globaloptimizerstep = 10 + index as i64 * 20;
                sample.progress.scalars.total = Some(if index == 0 { 1.0 } else { 100.0 });
                sample.progress.scalars.classification = sample.progress.scalars.total;
                sample.progress.scalars.learningrate = Some(0.001 * (index + 1) as f64);
                sample.progress.scalars.classerror = Some((index + 1) as f64);
                sample.progress.scalars.imagespersecond = Some(54.0 + index as f64);
                sample.progress.scalars.gpuutilizationpercent = Some(80.0 + index as f64);
                sample.progress.scalars.gputemperaturecelsius = (index == 0).then_some(58.0);
                let mut summary = evaluation();
                summary.bbox.ap50 = if index == 0 { 0.2 } else { 0.8 };
                summary.bbox.areaap[0] = Some(0.15 + index as f64 * 0.1);
                summary.mask = Some(summary.bbox.clone());
                if saved {
                    sample.runid = "saved".into();
                    sample.attemptid = "saved-attempt".into();
                    sample.progress.epoch += 10;
                    sample.progress.globaloptimizerstep += 100;
                }
                sample.progress.phase = TrainingPhase::EpochComplete;
                let artifact = sample.progress.artifact.as_mut().unwrap();
                artifact.epoch = sample.progress.epoch as u64;
                artifact.path = format!("epoch-{}.pt", artifact.epoch);
                artifact.sha256 = format!("{:064x}", artifact.epoch);
                artifact.evaluation = Some(summary.clone());
                sample.progress.val = Some(summary);
                sample
            })
            .collect()
    }

    fn completed_page(records: Vec<TrainingRecord>) -> TrainingHistoryPage {
        TrainingHistoryPage {
            generation: 3,
            nextcursor: 100,
            more: false,
            records,
        }
    }

    fn saved_dashboard(
        model: &mut crate::view_model::ApplicationModel,
        records: Vec<TrainingRecord>,
    ) {
        select_saved_run(model);
        model.workflow.output.saved_mut().unwrap().page = Some(completed_page(records));
    }

    pub(crate) fn dashboard(saved: bool) -> (Component, crate::view_model::ApplicationModel) {
        let mut component = Component::default();
        let mut model = metric_model();
        for sample in dashboard_records(false) {
            model.workflow.training.as_mut().unwrap().metrics = Some(sample);
            component.rebase(&model, true);
        }
        if saved {
            saved_dashboard(&mut model, dashboard_records(true));
            component.rebase(&model, true);
        }
        assert_eq!(component.saved_selected, saved);
        for kind in Chart::ALL {
            component.update(Message::Visible(kind, true));
        }
        assert!(component.charts.iter().all(|chart| !chart.dirty));
        (component, model)
    }

    #[test]
    fn every_selection_pages_in_catalog_order_with_matching_readings() {
        let (mut component, _) = dashboard(false);
        for &aspect in WORKSPACE_ASPECT_RATIO_VALUES {
            let (width, height) = crate::view::aspect_ratio::extent_for_width(1085.0, aspect);
            let size = Size::new(width - 2.0, height - 2.0);
            component.update(Message::PlotSize(size));
            for selection in 0u16..1 << Chart::ALL.len() {
                for chart in &mut component.charts {
                    chart.visible = selection & (1 << chart.kind as usize) != 0;
                }
                let mut remaining = selection;
                let pages = component.prepared_page().pages;
                assert_eq!(pages == 0, selection == 0);
                for index in 0..pages {
                    component.update(Message::Page(index));
                    let page = component.prepared_page();
                    assert_eq!(page.index, index);
                    assert_ne!(page.visible, 0);
                    let before = remaining;
                    let mut bottom = -page.gap;
                    let mut previous = 0;
                    for (columns, height) in page.rows() {
                        assert!(columns >= previous && height >= 180.0);
                        assert!((size.width + page.gap) / columns as f32 - page.gap >= 280.0);
                        previous = columns;
                        bottom += page.gap + height;
                        for _ in 0..columns {
                            let first = remaining.trailing_zeros();
                            assert!(first < Chart::ALL.len() as u32);
                            assert!(page.contains(Chart::ALL[first as usize]));
                            remaining &= remaining - 1;
                        }
                    }
                    assert_eq!(page.visible, before ^ remaining);
                    assert!((bottom - size.height).abs() < 0.01);
                    let controls = ChartControls::new(&component, &page);
                    let groups = controls.readings.iter().map(|group| group.kind);
                    assert!(groups.eq(Chart::ALL.into_iter().filter(|kind| page.contains(*kind))));
                }
                assert_eq!(remaining, 0);
            }
        }
    }

    #[derive(Default)]
    struct Labels {
        hints_only: bool,
        texts: Vec<String>,
    }
    impl widget::Operation for Labels {
        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
            visit(self);
        }
        fn text(&mut self, _: Option<&widget::Id>, _: Rectangle, value: &str) {
            if !self.hints_only || value.contains("\nx: ") {
                self.texts.push(value.to_owned());
            }
        }
    }

    pub(crate) struct DashboardInput {
        appearance: UiSettingsState,
        renderer: iced::Renderer,
        cache: iced_runtime::user_interface::Cache,
    }

    impl DashboardInput {
        pub(crate) fn new() -> Self {
            let renderer = crate::test_support::widgets::renderer();
            let mut appearance = crate::view::settings::installed_settings_model()
                .draft
                .unwrap()
                .ui;
            appearance.tooltipdelayms = 0;
            Self {
                appearance,
                renderer,
                cache: iced_runtime::user_interface::Cache::new(),
            }
        }

        fn dispatch(
            &mut self,
            component: &mut Component,
            window: Size,
            plot: Size,
            event: Event,
            cursor: mouse::Cursor,
            operation: &mut dyn widget::Operation,
        ) {
            let _scope = crate::view::shared::tooltip::appearance(Some(&self.appearance));
            let mut ui = iced_runtime::UserInterface::build(
                component.dashboard().workspace(plot.width, plot.height),
                window,
                std::mem::take(&mut self.cache),
                &mut self.renderer,
            );
            let mut messages = Vec::new();
            ui.update(
                &iced::window::Headless,
                &iced_runtime::core::shell::Waker::noop(),
                &[(event, cursor)],
                cursor,
                &mut self.renderer,
                &mut messages,
            );
            ui.operate(&self.renderer, operation);
            self.cache = ui.into_cache();
            for message in messages {
                component.update(message);
            }
        }

        // Leave space for every reading below the plot, as in the scrolling center
        // pane. Observe the frame that generated the messages before reduction.
        pub(crate) fn redraw_grid(
            &mut self,
            component: &mut Component,
            plot: Size,
            operation: &mut dyn widget::Operation,
        ) {
            self.dispatch(
                component,
                Size::new(plot.width, 4096.0),
                plot,
                redraw_event(),
                mouse::Cursor::Unavailable,
                operation,
            );
        }

        fn send(
            &mut self,
            component: &mut Component,
            enabled: bool,
            event: Event,
            cursor: mouse::Cursor,
        ) -> Vec<String> {
            self.appearance.showtooltips = enabled;
            let mut labels = Labels {
                hints_only: true,
                ..Default::default()
            };
            self.dispatch(
                component,
                Size::new(900.0, 700.0),
                Size::new(840.0, 500.0),
                event,
                cursor,
                &mut labels,
            );
            labels.texts
        }

        fn frame(
            &mut self,
            component: &mut Component,
            enabled: bool,
            cursor: mouse::Cursor,
        ) -> Vec<String> {
            self.send(component, enabled, redraw_event(), cursor)
        }

        fn click(&mut self, component: &mut Component, position: Point) {
            let cursor = mouse::Cursor::Available(position);
            for event in [
                mouse::Event::CursorMoved { position },
                mouse::Event::ButtonPressed(mouse::Button::Left),
                mouse::Event::ButtonReleased(mouse::Button::Left),
            ] {
                self.send(component, true, Event::Mouse(event), cursor);
            }
        }

        fn settle(&mut self, component: &mut Component, kind: Chart) {
            // Publish tick extents, lay out the resulting gutter and verify
            // the next real redraw leaves the target rectangle unchanged.
            let away = mouse::Cursor::Unavailable;
            self.frame(component, true, away);
            self.frame(component, true, away);
            let bounds = component.chart_view(kind).unwrap().plot_bounds;
            self.frame(component, true, away);
            assert_eq!(component.chart_view(kind).unwrap().plot_bounds, bounds);
        }

        fn location(component: &Component, kind: Chart, point: iced_plot::PointId) -> Point {
            let chart = &component.charts[kind as usize];
            let view = component.chart_view(kind).unwrap();
            let bounds = view.plot_bounds;
            let [xr, yr] = view.ranges;
            let [x, y] = chart.plot.point_position(point).unwrap();
            Point::new(
                bounds.x + bounds.width * ((x - xr[0]) / (xr[1] - xr[0])) as f32,
                bounds.y + bounds.height * ((yr[1] - y) / (yr[1] - yr[0])) as f32,
            )
        }
    }

    #[test]
    fn layout_changes_remeasure_an_unchanged_viewport_and_keep_the_open_selector() {
        let (mut component, mut model) = dashboard(false);
        component.update(Message::Selector(Selector::Display));
        let mut input = DashboardInput::new();
        let mut frame = |component: &mut Component| {
            let mut labels = Labels::default();
            input.redraw_grid(component, Size::new(840.0, 500.0), &mut labels);
            labels.texts
        };
        let kind = Chart::AverageRecall;
        let shape = component.charts[kind as usize].reading().unwrap().shape;
        // At 840 px, three 230 px cells fit, while three 280 px cells do not.
        for (design, rows, count) in [
            ("dock", [2, 2], 4),
            ("sheet", [3, 3], 6),
            ("stage", [2, 2], 4),
        ] {
            crate::studio::layout::activate(design);
            frame(&mut component);
            let page = component.prepared_page();
            assert_eq!(component.selector, Some(Selector::Display));
            assert!(page.rows().map(|(columns, _)| columns).eq(rows));
            assert_eq!(page.visible.count_ones(), count);
            assert_eq!(page.contains(kind), count == 6);
        }

        // Stage leaves recall off-page. Its retained live geometry must stay
        // untouched while the selected history changes to the saved run.
        let mut records = dashboard_records(true);
        let progress = &mut records.last_mut().unwrap().progress;
        let summary = progress.val.as_mut().unwrap();
        *summary.bbox.averagerecall.last_mut().unwrap() = Some(0.875);
        progress.artifact.as_mut().unwrap().evaluation = Some(summary.clone());
        saved_dashboard(&mut model, records);
        component.rebase(&model, true);
        assert!(
            !frame(&mut component)
                .iter()
                .any(|text| text == kind.label())
        );
        let recall = &component.charts[kind as usize];
        assert!(recall.dirty);
        assert_eq!(
            recall.plot.visible_series(shape).unwrap().positions.last(),
            Some(&[3.0, 0.6])
        );
        assert!(component.visible_plot(Some(kind)).is_none());

        crate::studio::layout::activate("sheet");
        // The measurement frame still mounts the prepared Stage selection.
        // Reduction must prepare recall before the first frame that exposes it.
        assert!(
            !frame(&mut component)
                .iter()
                .any(|text| text == kind.label())
        );
        let page = component.prepared_page();
        assert_eq!(component.selector, Some(Selector::Display));
        assert!(page.rows().eq([(3, 248.5), (3, 248.5)]));
        assert_eq!(page.visible.count_ones(), 6);
        assert!(page.contains(kind));
        let plot = component.visible_plot(Some(kind)).unwrap();
        let series = plot.visible_series(shape).unwrap();
        assert_eq!(series.label.as_deref(), Some("Box AR@300"));
        assert_eq!(series.positions.len(), 3);
        assert_eq!(series.positions[0], [11.0, 0.6]);
        assert!(series.positions[1].iter().all(|v| v.is_nan()));
        assert_eq!(series.positions[2], [13.0, 0.875]);
        let title = component.charts[kind as usize].reading().unwrap();
        assert_eq!((title.shape, title.value), (shape, 0.875));
        let mounted = frame(&mut component);
        assert!(
            mounted
                .windows(2)
                .any(|title| title == ["Average recall", "0.875"])
        );
        let start = mounted
            .iter()
            .position(|text| text == "Latest readings")
            .unwrap();
        let readings = &mounted[start..];
        let recall = readings
            .iter()
            .position(|text| text == kind.label())
            .unwrap();
        let group = &readings[recall..];
        assert_eq!(
            &group[..5],
            ["Average recall", "Series", "Epoch", "Step", "Value"]
        );
        assert!(!group[1..].iter().any(|text| text == kind.label()));
        assert!(
            group[5..]
                .chunks_exact(4)
                .any(|row| row == ["Box AR@300", "13.00", "130", "0.875"])
        );

        // The first paint publishes tick extents. Once applied, the same
        // viewport and source must leave the plot and its camera unchanged.
        frame(&mut component);
        let settled = component.chart_view(kind).unwrap();
        frame(&mut component);
        let next = component.chart_view(kind).unwrap();
        assert_eq!(next.plot_bounds, settled.plot_bounds);
        assert_eq!(next.ranges, settled.ranges);
        crate::studio::layout::activate("");
    }

    #[test]
    fn train_point_picks_follow_the_selected_history_and_projected_sample() {
        let (mut component, mut model) = dashboard(false);
        let kind = Chart::LearningRate;
        component.update(Message::Expand(Some(kind)));
        // Leave room above the two real samples for the chart's cursor readout.
        let plot = &mut component.charts[kind as usize].plot;
        plot.set_x_lim(0.0, 60.0);
        plot.set_y_lim(0.0, 0.003);
        let mut input = DashboardInput::new();
        let away = mouse::Cursor::Unavailable;
        input.settle(&mut component, kind);
        let series_id = component.charts[kind as usize].series[0].shape.unwrap();
        let [first, second] = [0, 1].map(|point_index| {
            DashboardInput::location(
                &component,
                kind,
                iced_plot::PointId {
                    series_id,
                    point_index,
                },
            )
        });
        let moved = |position| Event::Mouse(mouse::Event::CursorMoved { position });
        let on_first = mouse::Cursor::Available(first);
        input.send(&mut component, true, moved(first), on_first);
        let picked = input.frame(&mut component, true, on_first);
        assert_eq!(picked.len(), 1);
        input.click(&mut component, first);
        let on_second = mouse::Cursor::Available(second);
        input.send(&mut component, true, moved(second), on_second);
        let both = input.frame(&mut component, true, on_second);
        assert_eq!(both.len(), 2);
        assert!(both.contains(&picked[0]));
        assert!(both.iter().any(|label| label != &picked[0]));
        input.send(
            &mut component,
            true,
            Event::Mouse(mouse::Event::CursorLeft),
            away,
        );
        assert_eq!(input.frame(&mut component, true, away), picked);
        assert!(input.frame(&mut component, false, away).is_empty());
        assert_eq!(input.frame(&mut component, true, away), picked);

        // Hiding a pending launch leaves the last chart and its pick intact.
        let generation = begin_fresh_start(&mut component, &mut model);
        let controls = ChartControls::new(&component, &component.prepared_page());
        assert!(controls.empty && !controls.output && controls.run.is_empty());
        assert!(controls.latest.is_none() && controls.readings.len() == 0);
        assert!(component.visible_plot(None).is_none());
        assert!(model.workflow.output.settle_start(generation, false, false));
        component.rebase(&model, true);
        assert_eq!(input.frame(&mut component, true, away), picked);
        let mut extension = dashboard_records(false).pop().unwrap();
        extension.sequence += 1;
        extension.progress.epoch += 2;
        extension.progress.globaloptimizerstep += 20;
        model.workflow.training.as_mut().unwrap().metrics = Some(extension.clone());
        component.rebase(&model, true);
        assert_eq!(input.frame(&mut component, true, away), picked);
        for visible in [false, true] {
            component.update(Message::Plot(
                kind,
                PlotUiMessage::ToggleSeriesVisibility(series_id),
            ));
            let labels = input.frame(&mut component, true, away);
            if visible {
                assert_eq!(labels, picked);
            } else {
                assert!(labels.is_empty());
            }
        }

        // A catalog correction keeps model scalars and their exact projection,
        // but a different weights choice is a new native metric source.
        let ema = TrainingMetricSource {
            weights: EvaluatedWeights::Ema,
            ..source_catalog().defaultsource.unwrap()
        };
        let catalog = TrainingSourceCatalog {
            available: vec![ema.clone()],
            defaultsource: Some(ema.clone()),
        };
        model.workflow.training.as_mut().unwrap().sources.catalog = catalog;
        component.rebase(&model, true);
        let assert_source_change_retires_pick =
            |component: &mut Component, input: &mut DashboardInput| {
                assert_eq!(
                    component.charts[kind as usize]
                        .plot
                        .point_position(iced_plot::PointId {
                            series_id,
                            point_index: 0,
                        }),
                    Some([1.0, 0.001]),
                );
                assert!(input.frame(component, true, away).is_empty());
                input.click(component, first);
                assert_eq!(input.frame(component, true, away), picked);
            };
        assert_source_change_retires_pick(&mut component, &mut input);

        // The selected saved run publishes exactly the live run's three points.
        let mut replay = dashboard_records(false);
        replay.push(extension);
        for sample in &mut replay {
            sample.runid = "saved".into();
            sample.attemptid = "saved-attempt".into();
        }
        let mut saved_sources = source_catalog();
        saved_sources.available.push(ema.clone());
        select_saved_run(&mut model).sources = saved_sources;
        model.workflow.output.saved_mut().unwrap().page = Some(completed_page(replay));
        assert!(input.frame(&mut component, false, away).is_empty());
        component.rebase(&model, false);
        component.rebase(&model, true);
        assert_source_change_retires_pick(&mut component, &mut input);
        // Both saved model choices received the same scalar samples.
        component.update(Message::Source(ema));
        assert!(input.frame(&mut component, true, away).is_empty());
        input.click(&mut component, first);
        assert_eq!(input.frame(&mut component, true, away), picked);
        component.update(Message::Epoch(false));
        assert_eq!(
            component.charts[kind as usize]
                .plot
                .point_position(iced_plot::PointId {
                    series_id,
                    point_index: 0
                }),
            Some([10.0, 0.001])
        );
        assert!(input.frame(&mut component, true, away).is_empty());
    }

    #[test]
    fn train_point_picks_follow_bounded_observations_through_compaction() {
        let mut input = DashboardInput::new();
        let kind = Chart::LearningRate;
        let away = mouse::Cursor::Unavailable;
        // Compaction of continuous monotone observations 1..192 keeps observation 4
        // at offset 1 and discards observation 3. With one identical reading in each
        // of 128 attempts, the next attempt replaces the oldest at the same offset.
        for (disconnected, before, old_index, new_index) in [
            (false, 192, 3, Some(1)),
            (false, 192, 2, None),
            (true, 128, 0, None),
        ] {
            let mut model = metric_model();
            let mut component = Component::default();
            component.update(Message::Expand(Some(kind)));
            component.update(Message::Epoch(false));
            component.update(Message::StepFrequency(1));
            let plot = &mut component.charts[kind as usize].plot;
            plot.set_x_lim(0.0, 10.0);
            plot.set_y_lim(0.0, 10.0);
            let mut append = |component: &mut Component, n: u64, visible| {
                let mut sample = record();
                let step = if disconnected { 4 } else { n as i64 };
                sample.sequence = if disconnected { 1 } else { n };
                if disconnected {
                    sample.attemptid = format!("attempt-{n}");
                }
                sample.progress.globaloptimizerstep = step;
                sample.progress.scalars.learningrate = Some(step as f64);
                model.workflow.training.as_mut().unwrap().metrics = Some(sample);
                component.rebase(&model, visible);
            };
            for n in 1..=before {
                append(&mut component, n, n == before);
            }
            input.settle(&mut component, kind);
            let series_id = component.charts[kind as usize].series[0].shape.unwrap();
            let id = |point_index| iced_plot::PointId {
                series_id,
                point_index,
            };
            let location = DashboardInput::location(&component, kind, id(old_index));
            input.click(&mut component, location);
            let labels = input.frame(&mut component, true, away);
            assert_eq!(labels.len(), 1);
            let plot = &component.charts[kind as usize].plot;
            let sample = plot.point_position(id(old_index)).unwrap();
            let marker = plot.picked_marker(id(old_index)).unwrap();
            assert_eq!([marker.x, marker.y], sample);
            append(&mut component, before + 1, true);
            let current = input.frame(&mut component, true, away);
            let plot = &component.charts[kind as usize].plot;
            assert!(plot.picked_marker(id(old_index)).is_none());
            if let Some(index) = new_index {
                assert_eq!(current, labels);
                let marker = plot.picked_marker(id(index)).unwrap();
                assert_eq!([marker.x, marker.y], sample);
                input.settle(&mut component, kind);
                let position = DashboardInput::location(&component, kind, id(index));
                input.click(&mut component, position);
                assert!(input.frame(&mut component, true, away).is_empty());
            } else {
                assert!(current.is_empty());
                if disconnected {
                    assert_eq!(plot.point_position(id(old_index)), Some(sample));
                }
            }
        }
    }

    #[test]
    fn loss_scale_preserves_non_loss_camera_and_legend_through_remount() {
        for saved in [false, true] {
            for hidden in [false, true] {
                for kind in Chart::ALL.into_iter().filter(|kind| !kind.loss()) {
                    let (mut component, _) = dashboard(saved);
                    let mut state = PlotState::default();
                    assert!(redraw(&mut component, kind, &mut state));
                    let camera = pan(&mut component, kind, &mut state);
                    component.update(Message::Plot(kind, PlotUiMessage::ToggleLegend));
                    let legend = component.chart_view(kind).unwrap().legend_collapsed;
                    assert!(!legend);
                    if hidden {
                        component.update(Message::Visible(kind, false));
                    }
                    component.update(Message::Log(true));
                    if hidden {
                        component.update(Message::Visible(kind, true));
                    }
                    let mut remount = PlotState::default();
                    assert!(redraw(&mut component, kind, &mut remount));
                    let view = component.chart_view(kind).unwrap();
                    assert_eq!(
                        view.ranges, camera,
                        "{kind:?}, saved={saved}, hidden={hidden}"
                    );
                    assert_eq!(view.legend_collapsed, legend);
                }
            }
        }
    }

    #[test]
    fn loss_scale_does_not_prepare_unrelated_visible_or_hidden_charts() {
        for saved in [false, true] {
            let (mut component, _) = dashboard(saved);
            let mut state = PlotState::default();
            redraw(&mut component, Chart::Ap, &mut state);
            assert!(!redraw(&mut component, Chart::Ap, &mut state));
            component.update(Message::Visible(Chart::LearningRate, false));
            component.update(Message::Log(true));
            // A prepared data version publishes even if its numerical camera
            // happens to be unchanged. This observes the ordinary program path.
            assert!(!redraw(&mut component, Chart::Ap, &mut state));
            assert!(
                component
                    .charts
                    .iter()
                    .filter(|chart| !chart.kind.loss())
                    .all(|chart| !chart.dirty)
            );
        }
    }

    #[test]
    fn unchanged_loss_scale_selection_preserves_settled_views() {
        for saved in [false, true] {
            for log in [false, true] {
                for kind in Chart::ALL {
                    let (mut component, _) = dashboard(saved);
                    component.update(Message::Log(log));
                    let mut state = PlotState::default();
                    redraw(&mut component, kind, &mut state);
                    let camera = pan(&mut component, kind, &mut state);
                    component.update(Message::Log(log));
                    redraw(&mut component, kind, &mut PlotState::default());
                    assert_eq!(
                        component.chart_view(kind).unwrap().ranges,
                        camera,
                        "{kind:?}, saved={saved}, log={log}"
                    );
                }
            }
        }
        use crate::studio::layout::{self, ColorToken};
        let (mut component, _) = dashboard(false);
        let kind = Chart::Loss;
        let mut state = PlotState::default();
        redraw(&mut component, kind, &mut state);
        let ranges = pan(&mut component, kind, &mut state);
        for (key, dark, color) in [
            ("dock", false, [32, 85, 208]),
            ("sheet", true, [168, 160, 255]),
            ("stage", true, [255, 191, 97]),
            ("stage", false, [164, 72, 11]),
        ] {
            layout::activate_appearance(key, dark);
            let paint = iced::Color::from_rgb8(color[0], color[1], color[2]);
            assert_eq!(layout::active_color(ColorToken::PlotLoss), paint);
            let reading = component.charts[kind as usize].reading().unwrap();
            assert_eq!(reading.color, paint);
            assert_eq!(reading.value, 100.);
            assert!(!redraw(&mut component, kind, &mut state));
            component.update(Message::Visible(kind, false));
            component.update(Message::Visible(kind, true));
            state = PlotState::default();
            assert!(redraw(&mut component, kind, &mut state));
            assert_eq!(component.chart_view(kind).unwrap().ranges, ranges);
            let plot = &component.charts[kind as usize].plot;
            let mut dot = None;
            plot.visit_ink(|id, _, color, radius| {
                if radius == 3.3 {
                    dot = Some((id, color));
                }
            });
            assert_eq!(
                dot,
                Some((
                    component.charts[kind as usize].reading().unwrap().shape,
                    paint
                ))
            );
        }
        layout::activate_appearance("", true);
    }

    fn assert_center(component: &Component, kind: Chart, expected: [f64; 2]) {
        let ranges = component.chart_view(kind).unwrap().ranges;
        for (range, expected) in ranges.into_iter().zip(expected) {
            assert!(
                ((range[0] + range[1]) / 2.0 - expected).abs() < 1e-9,
                "{kind:?}: {ranges:?}, expected center {expected}"
            );
        }
    }

    #[test]
    fn grouped_loss_changes_effective_scale_for_live_and_saved_histories() {
        for saved in [false, true] {
            let kind = Chart::Loss;
            let (mut component, _) = dashboard(saved);
            let mut state = PlotState::default();
            redraw(&mut component, kind, &mut state);
            let x = if saved { 12.0 } else { 2.0 };
            assert_center(&component, kind, [x, 50.5]);
            pan(&mut component, kind, &mut state);
            component.update(Message::Log(true));
            redraw(&mut component, kind, &mut PlotState::default());
            assert_center(&component, kind, [x, 1.0]);
            component.update(Message::Log(false));
            redraw(&mut component, kind, &mut PlotState::default());
            assert_center(&component, kind, [x, 50.5]);
        }
    }

    #[test]
    fn epoch_data_and_explicit_history_changes_still_autoscale_retained_charts() {
        let (mut component, mut model) = dashboard(true);
        let kind = Chart::Ap;
        let mut state = PlotState::default();
        redraw(&mut component, kind, &mut state);
        assert_center(&component, kind, [12.0, 0.5]);
        pan(&mut component, kind, &mut state);
        component.update(Message::Epoch(false));
        let mut state = PlotState::default();
        redraw(&mut component, kind, &mut state);
        assert_center(&component, kind, [120.0, 0.5]);
        pan(&mut component, kind, &mut state);
        // Current live run is an explicit source transition with its own bounds.
        model.workflow.output.live();
        component.rebase(&model, true);
        let mut state = PlotState::default();
        redraw(&mut component, kind, &mut state);
        assert_center(&component, kind, [20.0, 0.5]);
        pan(&mut component, kind, &mut state);
        let recall = Chart::AverageRecall as usize;
        let recall_shape = component.charts[recall].series[0].shape.unwrap();
        let sample = model
            .workflow
            .training
            .as_mut()
            .unwrap()
            .metrics
            .as_mut()
            .unwrap();
        sample.sequence += 1;
        sample.progress.epoch = 9;
        sample.progress.globaloptimizerstep = 80;
        let bbox = &mut sample.progress.val.as_mut().unwrap().bbox;
        bbox.ap50 = 0.95;
        bbox.detectionlimits[0] = 5;
        component.rebase(&model, false);
        component.rebase(&model, true);
        redraw(&mut component, kind, &mut PlotState::default());
        assert_center(&component, kind, [45.0, 0.575]);
        let chart = &mut component.charts[recall];
        assert_eq!(chart.series[0].shape, Some(recall_shape));
        chart
            .plot
            .update_series(&recall_shape, |series| {
                assert_eq!(series.label.as_deref(), Some("Box AR@5"));
            })
            .unwrap();
    }

    fn select_saved_run(
        model: &mut crate::view_model::ApplicationModel,
    ) -> &mut crate::generated::TrainingRun {
        // CLEANUP-IGNORE: One selected-request field access supplies this chart fixture, independent of the output-view fixture.
        let configuration = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .train
            .request
            .clone();
        model.workflow.output.select_saved("saved-output".into());
        let saved = model.workflow.output.saved_mut().unwrap();
        saved.run = Some(crate::view_model::test_support::saved_training_run(
            configuration,
        ));
        saved.run.as_mut().unwrap().run.as_mut().unwrap()
    }
    fn publish(component: &mut Component, model: &mut crate::view_model::ApplicationModel) {
        component.rebase(model, false);
        component.publish_conditions(&mut model.notices);
    }

    fn install_history_bootstrap(
        model: &mut crate::view_model::ApplicationModel,
        sample: &TrainingRecord,
    ) {
        let mut snapshots: Vec<_> = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .map(|fact| fact.value)
            .collect();
        for snapshot in &mut snapshots {
            if let crate::generated::ApplicationSnapshot::Training(state) = snapshot {
                state.metrics = Some(sample.clone());
                state.sources.catalog = source_catalog();
            }
        }
        model
            .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, snapshots)
            .unwrap();
    }

    #[test]
    fn history_conditions_preserve_bootstrap_and_independent_acknowledgements_across_cache_reset() {
        use crate::view_model::notices::Origin;
        let mut component = Component::default();
        let mut model = crate::view_model::ApplicationModel::default();
        let mut sample = record();
        sample.droppedbefore = 4;
        install_history_bootstrap(&mut model, &sample);
        publish(&mut component, &mut model);
        assert!(
            model.notices.is_empty(),
            "first bootstrap seeds an active drop episode"
        );
        sample.sequence += 1;
        sample.droppedbefore = 0;
        model.workflow.training.as_mut().unwrap().metrics = Some(sample.clone());
        publish(&mut component, &mut model);
        sample.sequence += 1;
        sample.droppedbefore = 7;
        model.workflow.training.as_mut().unwrap().metrics = Some(sample.clone());
        publish(&mut component, &mut model);
        let live_id = model.notices.latest().unwrap().id;
        assert_eq!(
            model.notices.latest().unwrap().origin,
            Origin::HistoryDropped
        );
        model.notices.dismiss(live_id);

        select_saved_run(&mut model);
        let mut saved = sample.clone();
        saved.runid = "saved".into();
        saved.droppedbefore = 11;
        model.workflow.output.saved_mut().unwrap().page = Some(completed_page(vec![saved.clone()]));
        publish(&mut component, &mut model);
        let saved_id = model.notices.latest().unwrap().id;
        assert_eq!(
            model.notices.latest().unwrap().origin,
            Origin::HistoryDroppedSaved
        );
        model.notices.dismiss(saved_id);
        component.reset(false);
        component.publish_conditions(&mut model.notices);
        publish(&mut component, &mut model);
        assert!(
            model.notices.is_empty(),
            "visual clear and restored same histories cannot recover native drops"
        );

        model.peer_disconnected(crate::view_model::UiError::transport("offline"));
        model.notices.dismiss_all();
        component.reset(false);
        install_history_bootstrap(&mut model, &sample);
        publish(&mut component, &mut model);
        assert!(
            model.notices.is_empty(),
            "reconnect keeps the live acknowledgement"
        );
        select_saved_run(&mut model);
        model.workflow.output.saved_mut().unwrap().page = Some(completed_page(vec![saved]));
        publish(&mut component, &mut model);
        assert!(
            model.notices.is_empty(),
            "reselection keeps the independent saved acknowledgement"
        );

        sample.runid = "new native run".into();
        model.workflow.training.as_mut().unwrap().metrics = Some(sample);
        publish(&mut component, &mut model);
        assert_eq!(model.notices.len(), 1);
        assert_eq!(
            model.notices.latest().unwrap().origin,
            Origin::HistoryDropped
        );
        assert_ne!(model.notices.latest().unwrap().id, live_id);
    }

    #[test]
    fn reconnect_observes_same_run_drops_and_seeds_replacement_run_history() {
        use crate::view_model::notices::Origin;
        let mut component = Component::default();
        let mut model = crate::view_model::ApplicationModel::default();
        let mut sample = record();
        install_history_bootstrap(&mut model, &sample);
        publish(&mut component, &mut model);
        component.reset(false);
        sample.sequence += 1;
        sample.droppedbefore = 5;
        install_history_bootstrap(&mut model, &sample);
        publish(&mut component, &mut model);
        assert_eq!(
            model.notices.len(),
            1,
            "same-run drops completed while offline are new"
        );
        assert_eq!(
            model.notices.latest().unwrap().origin,
            Origin::HistoryDropped
        );
        model.notices.dismiss_all();
        component.reset(false);
        sample.runid = "replacement retained run".into();
        sample.sequence = 1;
        sample.droppedbefore = 2;
        install_history_bootstrap(&mut model, &sample);
        publish(&mut component, &mut model);
        assert!(
            model.notices.is_empty(),
            "replacement bootstrap seeds its retained condition"
        );
        for dropped in [0, 4] {
            sample.sequence += 1;
            sample.droppedbefore = dropped;
            model.workflow.training.as_mut().unwrap().metrics = Some(sample.clone());
            publish(&mut component, &mut model);
        }
        assert_eq!(
            model.notices.len(),
            1,
            "a real recovery rearms the replacement run"
        );
        assert!(
            model
                .notices
                .latest()
                .unwrap()
                .detail
                .starts_with("4 training records")
        );
    }

    #[test]
    fn metrics_publish_only_changed_conditions_and_preserve_retained_notice_identity() {
        use crate::view_model::notices::Origin;
        let mut component = Component::default();
        let mut model = metric_model();
        let mut sample = record();
        sample.droppedbefore = 2;
        model.workflow.training.as_mut().unwrap().metrics = Some(sample.clone());
        publish(&mut component, &mut model);
        let id = model.notices.latest().unwrap().id;
        let stable = model.notices.presentation().clone();
        for _ in 0..3 {
            publish(&mut component, &mut model);
        }
        sample.sequence += 1;
        sample.progress.elapsedseconds += 0.1; // Every delivered live record observes native drops.
        model.workflow.training.as_mut().unwrap().metrics = Some(sample.clone());
        publish(&mut component, &mut model);
        assert_eq!(model.notices.presentation(), &stable);
        sample.sequence += 1;
        sample.droppedbefore = 3;
        model.workflow.training.as_mut().unwrap().metrics = Some(sample.clone());
        publish(&mut component, &mut model);
        assert_eq!(model.notices.latest().unwrap().id, id);
        assert_eq!(model.notices.latest().unwrap().content_version, 2);
        assert_ne!(model.notices.presentation(), &stable);

        model.notices.dismiss(id);
        for index in 0..=history::BUCKETS {
            sample.sequence += 1;
            sample.attemptid = format!("attempt {index}");
            component.live.ingest(&sample, &component.metrics);
        }
        component.publish_conditions(&mut model.notices);
        let chart = model.notices.latest().unwrap();
        assert_eq!(chart.origin, Origin::Chart);
        assert!(chart.detail.contains("older disconnected summaries"));
        let chart_id = chart.id;
        let unchanged = model.notices.presentation().clone();
        component.publish_conditions(&mut model.notices);
        assert_eq!(model.notices.presentation(), &unchanged);
        model.notices.dismiss(chart_id);
        component.reset(false);
        component.publish_conditions(&mut model.notices);
        assert!(model.notices.is_empty());
        model.workflow.training.as_mut().unwrap().metrics = Some(sample);
        publish(&mut component, &mut model);
        assert!(
            model.notices.is_empty(),
            "cache reset did not rearm the dismissed drop"
        );
    }

    #[test]
    fn hidden_navigation_saved_selection_and_preparation_preserve_independent_live_history() {
        let mut component = Component::default();
        let mut model = metric_model();
        let mut sample = record();
        model.workflow.training.as_mut().unwrap().metrics = Some(sample.clone());
        component.rebase(&model, false);
        assert!(
            component
                .charts
                .iter()
                .flat_map(|chart| &chart.series)
                .all(|series| series.shape.is_none())
        );
        assert!(component.charts[Chart::Loss as usize].has_data(component.history()));
        component.rebase(&model, true);
        let shape = component.charts[0].series[0].shape.unwrap();
        component.charts[0]
            .plot
            .update_series(&shape, |series| {
                assert_eq!(series.positions, vec![[1.1, 1.0]]);
            })
            .unwrap();

        select_saved_run(&mut model);
        let mut saved = record();
        saved.runid = "saved".into();
        saved.attemptid = "saved-attempt".into();
        saved.progress.epoch = 9;
        saved.progress.scalars.total = Some(77.0);
        saved.progress.scalars.gputemperaturecelsius = Some(72.0);
        model.workflow.output.saved_mut().unwrap().page = Some(completed_page(vec![saved]));
        component.rebase(&model, true);
        assert!(component.saved_selected);
        assert_eq!(component.history().curves[0].buckets[0].first.value, 77.0);
        assert_eq!(component.charts[0].reading().unwrap().value, 77.);
        assert_eq!(component.charts[0].series[0].shape, Some(shape));
        assert!(component.charts[Chart::Gpu as usize].has_data(component.history()));
        component.charts[0]
            .plot
            .update_series(&shape, |series| {
                assert_eq!(series.positions, vec![[9.1, 77.0]]);
            })
            .unwrap();

        // Live delivery continues while saved charts are selected and hidden.
        sample.sequence += 1;
        sample.progress.elapsedseconds += 1.0;
        sample.progress.completedbatches = 2;
        sample.progress.globaloptimizerstep += 3;
        sample.progress.scalars.total = Some(2.0);
        model.workflow.training.as_mut().unwrap().metrics = Some(sample);
        component.rebase(&model, false);
        assert!(component.saved_selected);
        assert_eq!(component.live.run.history().curves[0].buckets.len(), 2);
        assert_eq!(component.history().curves[0].buckets[0].first.value, 77.0);
        component.rebase(&model, true);
        component.charts[0]
            .plot
            .update_series(&shape, |series| {
                assert_eq!(series.positions, vec![[9.1, 77.0]]);
            })
            .unwrap();

        // This is the same explicit selection clearing used by Current live run.
        model.workflow.output.live();
        component.rebase(&model, true);
        assert!(!component.saved_selected);
        assert_eq!(component.charts[0].reading().unwrap().value, 2.);
        assert_eq!(component.charts[0].series[0].shape, Some(shape));
        assert!(!component.charts[Chart::Gpu as usize].has_data(component.history()));
        component.charts[0]
            .plot
            .update_series(&shape, |series| {
                assert_eq!(series.positions, vec![[1.1, 1.0], [1.2, 2.0]]);
            })
            .unwrap();

        // Old metric storage can still be present during new-run inspection.
        let snapshot = model.workflow.training.as_mut().unwrap();
        snapshot.local.active = true;
        snapshot.local.progress.sequence = 0;
        component.rebase(&model, false);
        assert!(!component.charts[Chart::Loss as usize].has_data(component.history()));
        component.rebase(&model, true);
        assert!(component.live.run.sequence.is_none());
        assert_eq!(
            component.saved.run.history().curves[0].buckets[0]
                .first
                .value,
            77.0
        );
        assert_eq!(component.charts[0].series[0].shape, Some(shape));
        component.charts[0]
            .plot
            .update_series(&shape, |series| {
                assert!(series.positions.is_empty());
            })
            .unwrap();
    }
    #[test]
    fn every_admitted_source_retains_original_observations_across_switches_and_late_snapshots() {
        let mut model = metric_model();
        let training = model.workflow.training.as_mut().unwrap();
        training.sources.catalog.available.clear();
        let mut current = record();
        current.sequence = 100;
        current.droppedbefore = 9;
        current.progress.scope = TrainingRecordScope::Session;
        current.progress.val = None;
        current.progress.artifact = None;
        training.metrics = Some(current.clone());
        for modelid in 0..=TRAINING_MODEL_CAPACITY as u64 {
            let source = crate::integration_control::training_fixture::metric_source(modelid);
            let mut observation = record();
            observation.sequence = modelid + 1;
            observation.role = TrainingRecordRole::Epoch;
            observation.progress.phase = TrainingPhase::EpochComplete;
            observation.progress.scope = source.scope;
            observation.progress.modelid = modelid;
            observation.evaluatedweights = source.weights;
            observation.progress.val = Some(evaluation());
            let artifact = observation.progress.artifact.as_mut().unwrap();
            artifact.modelid = modelid;
            artifact.weights = source.weights;
            artifact.epoch = observation.progress.epoch as u64;
            training.sources.catalog.available.push(source);
            training.sources.observations.push(observation);
        }
        training.sources.catalog.defaultsource =
            Some(training.sources.catalog.available[1].clone());
        let catalog = training.sources.catalog.clone();
        let mut component = Component::default();
        component.rebase(&model, true);
        assert_eq!(
            component.live.run.sources().len(),
            TRAINING_MODEL_CAPACITY + 1
        );
        for source in catalog.available.iter().rev() {
            component.update(Message::Source(source.clone()));
            component.rebase(&model, true);
            let (actual, sequence, dropped, observation) =
                component.retained_source_facts().unwrap();
            assert_eq!(actual, source);
            assert_eq!(
                (sequence, dropped, observation),
                (100, 9, source.modelid + 1)
            );
            assert_eq!(
                curve(&component.live, &component.metrics, Chart::Ap)
                    .buckets
                    .len(),
                1
            );
            assert!(
                curve(&component.live, &component.metrics, Chart::Loss)
                    .buckets
                    .is_empty()
            );
            component.update(Message::SelectedOutput(true));
            component.update(Message::Source(source.clone()));
            assert!(!component.sources().selected_output());
            component.rebase(&model, true);
            assert_eq!(component.live.run.selected_source(), Some(source));
        }
        assert_eq!(
            model.workflow.training.as_ref().unwrap().metrics.as_ref(),
            Some(&current)
        );
        assert_eq!(component.live.run.sources().len(), catalog.available.len());
    }

    #[test]
    fn periodic_ordinary_epoch_records_replay_separate_losses_without_model_evaluations() {
        let catalog = TrainingSourceCatalog {
            defaultsource: Some(TrainingMetricSource {
                scope: TrainingRecordScope::SynchronizedSession,
                modelid: 0,
                weights: EvaluatedWeights::Ordinary,
            }),
            available: (0..=TRAINING_MODEL_CAPACITY as u64)
                .map(|modelid| TrainingMetricSource {
                    scope: if modelid == 0 {
                        TrainingRecordScope::SynchronizedSession
                    } else {
                        TrainingRecordScope::Model
                    },
                    modelid,
                    weights: EvaluatedWeights::Ordinary,
                })
                .collect(),
        };
        let mut records = Vec::new();
        for modelid in 1..=TRAINING_MODEL_CAPACITY as u64 {
            let mut sample = record();
            sample.runid = "saved".into();
            sample.attemptid = "saved-attempt".into();
            sample.sequence = modelid;
            sample.droppedbefore = 7;
            sample.role = TrainingRecordRole::Epoch;
            sample.progress.phase = TrainingPhase::EpochComplete;
            sample.progress.modelid = modelid;
            sample.progress.scalars.total = Some(modelid as f64);
            sample.progress.val = None;
            sample.progress.artifact = None;
            records.push(sample);
        }
        let mut evaluated = records[0].clone();
        evaluated.sequence = TRAINING_MODEL_CAPACITY as u64 + 1;
        evaluated.progress.scope = TrainingRecordScope::SynchronizedSession;
        evaluated.progress.modelid = 0;
        evaluated.progress.val = Some(evaluation());
        evaluated.progress.artifact = record().progress.artifact;
        records.push(evaluated);
        let mut terminal = records[0].clone();
        terminal.sequence = TRAINING_MODEL_CAPACITY as u64 + 2;
        terminal.role = TrainingRecordRole::Terminal;
        terminal.progress.phase = TrainingPhase::Completed;
        terminal.progress.scope = TrainingRecordScope::Session;
        records.push(terminal);
        for saved in [false, true] {
            let mut model = metric_model();
            let mut component = Component::default();
            if saved {
                select_saved_run(&mut model);
                let selected = model.workflow.output.saved_mut().unwrap();
                selected.run.as_mut().unwrap().run.as_mut().unwrap().sources = catalog.clone();
                selected.page = Some(completed_page(records.clone()));
                component.rebase(&model, false);
            } else {
                model.workflow.training.as_mut().unwrap().sources.catalog = catalog.clone();
                for sample in &records {
                    model.workflow.training.as_mut().unwrap().metrics = Some(sample.clone());
                    component.rebase(&model, false);
                }
            }
            for source in catalog.available.iter().rev() {
                component.update(Message::Source(source.clone()));
                component.rebase(&model, false);
                let history = component.sources();
                assert_eq!(
                    history.run.sequence,
                    Some(TRAINING_MODEL_CAPACITY as u64 + 2)
                );
                assert_eq!(history.run.dropped, 7);
                let loss = curve(history, &component.metrics, Chart::Loss);
                let ap = curve(history, &component.metrics, Chart::Ap);
                if source.modelid == 0 {
                    assert!(loss.buckets.is_empty());
                    assert_eq!(ap.buckets.len(), 1);
                } else {
                    assert_eq!(loss.buckets.len(), 1);
                    assert_eq!(loss.buckets[0].first.value, source.modelid as f64);
                    assert_eq!(loss.buckets[0].first.order, source.modelid);
                    assert!(ap.buckets.is_empty());
                }
            }
        }
    }
    pub(super) fn all_sources() -> TrainingSourceCatalog {
        let available: Vec<_> = (0..=TRAINING_MODEL_CAPACITY as u64)
            .map(crate::integration_control::training_fixture::metric_source)
            .collect();
        TrainingSourceCatalog {
            defaultsource: Some(available[3].clone()),
            available,
        }
    }
    pub(crate) fn source_page(catalog: &TrainingSourceCatalog, epoch: u64) -> TrainingHistoryPage {
        let count = catalog.available.len() as u64;
        let records = catalog
            .available
            .iter()
            .enumerate()
            .map(|(index, source)| {
                let mut sample = record();
                sample.runid = "saved".into();
                sample.attemptid = "saved-attempt".into();
                sample.sequence = epoch * count + index as u64 + 1;
                sample.droppedbefore = 7;
                sample.role = TrainingRecordRole::Epoch;
                sample.evaluatedweights = source.weights;
                sample.progress.phase = TrainingPhase::EpochComplete;
                sample.progress.epoch = epoch as i32;
                sample.progress.globaloptimizerstep = epoch as i64 * 10;
                sample.progress.scope = source.scope;
                sample.progress.modelid = source.modelid;
                sample.progress.scalars.total = Some(source.modelid as f64 + epoch as f64);
                sample.progress.val = Some(evaluation());
                sample.progress.val.as_mut().unwrap().bbox.ap =
                    0.1 + index as f64 * 0.02 + epoch as f64 * 0.01;
                let artifact = sample.progress.artifact.as_mut().unwrap();
                artifact.epoch = epoch;
                artifact.modelid = source.modelid;
                artifact.weights = source.weights;
                artifact.path = format!("source-{}-epoch-{epoch}.pt", source.modelid);
                sample
            })
            .collect();
        TrainingHistoryPage {
            generation: 3,
            nextcursor: (epoch + 1) * 1000,
            more: epoch == 0,
            records,
        }
    }
    fn selection(path: &str) -> TrainingSelection {
        let mut artifact = record().progress.artifact.unwrap();
        artifact.path = path.into();
        TrainingSelection {
            formatversion: 1,
            method: TrainFinalPolicy::Off,
            artifact,
            ingredients: vec![TrainingIngredient {
                modelid: 0,
                sha256: "digest".into(),
                coefficient: 1.0,
            }],
            validation: evaluation(),
            bestindividualmetric: 0.42,
        }
    }

    #[test]
    fn saved_pages_and_every_source_keep_run_frontiers_selection_and_geometry() {
        let catalog = all_sources();
        let count = catalog.available.len() as u64;
        let mut model = metric_model();
        let mut component = Component::default();
        // Independent live observations remain available while browsing saved data.
        let training = model.workflow.training.as_mut().unwrap();
        training.sources.catalog = catalog.clone();
        training.sources.selected = Some(selection("live-selected.pt"));
        training.sources.observations = source_page(&catalog, 0)
            .records
            .into_iter()
            .map(|mut sample| {
                sample.runid = "run".into();
                sample.attemptid = "attempt".into();
                sample
            })
            .collect();
        let mut current = record();
        current.sequence = 100;
        current.progress.scope = TrainingRecordScope::Session;
        training.metrics = Some(current);
        component.rebase(&model, true);
        let live_source = catalog.available[1].clone();
        component.update(Message::Source(live_source.clone()));
        component.update(Message::SelectedOutput(true));
        select_saved_run(&mut model).sources = catalog.clone();
        let first = source_page(&catalog, 0);
        let second = source_page(&catalog, 1);
        for (page, points) in [(first.clone(), 1), (second.clone(), 2)] {
            let cursor = page.nextcursor;
            let sequence = page.records.last().unwrap().sequence;
            model.workflow.output.saved_mut().unwrap().page = Some(page);
            component.rebase(&model, true);
            for source in catalog.available.iter().rev() {
                component.update(Message::Source(source.clone()));
                let buckets = &curve(&component.saved, &component.metrics, Chart::Ap).buckets;
                let storage = buckets.as_slices().0.as_ptr();
                let chart = &component.charts[Chart::Ap as usize];
                let shapes: Vec<_> = chart.series.iter().map(|series| series.shape).collect();
                let mut plot = PlotState::default();
                redraw(&mut component, Chart::Ap, &mut plot);
                for _ in 0..3 {
                    component.rebase(&model, true);
                    component.update(Message::Source(source.clone()));
                    assert!(
                        !redraw(&mut component, Chart::Ap, &mut plot),
                        "unchanged rebase must not project curves"
                    );
                }
                assert_eq!(component.saved.run.selected_source(), Some(source));
                assert_eq!(component.saved.run.id, "saved");
                assert_eq!(component.retained_run_facts(), (true, 3, Some(cursor)));
                assert_eq!(component.saved.run.sequence, Some(sequence));
                assert_eq!(component.saved.run.dropped, 7);
                let ap = curve(&component.saved, &component.metrics, Chart::Ap);
                assert_eq!(ap.buckets.len(), points);
                assert_eq!(
                    ap.buckets.as_slices().0.as_ptr(),
                    storage,
                    "selection never copies history"
                );
                assert_eq!(
                    ap.buckets.back().unwrap().last.order,
                    (points as u64 - 1) * count + source.modelid + 1
                );
                assert!(
                    component.charts[Chart::Ap as usize]
                        .series
                        .iter()
                        .map(|series| series.shape)
                        .eq(shapes)
                );
                let loss = curve(&component.saved, &component.metrics, Chart::Loss);
                assert_eq!(
                    loss.buckets.len(),
                    if source.modelid == 0 { 0 } else { points }
                );
                if source.modelid != 0 {
                    assert_eq!(
                        loss.buckets.back().unwrap().last.value,
                        source.modelid as f64 + points as f64 - 1.0
                    );
                }
            }
        }
        let source = catalog.available.last().unwrap().clone();
        component.update(Message::Source(source.clone()));
        let saved_output = model.workflow.output.clone();
        model.workflow.output.live();
        component.rebase(&model, true);
        assert_eq!(component.live.run.selected_source(), Some(&live_source));
        assert!(component.live.selected_output());
        let page = component.prepared_page();
        assert_eq!(page.visible, 0);
        assert!(page.pages <= 1);
        assert_eq!(ChartControls::new(&component, &page).readings.len(), 0);
        assert!(!component.saved.selected_output());
        assert_eq!(
            component.live.selection().unwrap().artifact.path,
            "live-selected.pt"
        );
        assert_eq!(
            curve(&component.live, &component.metrics, Chart::Ap)
                .buckets
                .len(),
            1
        );
        model.workflow.output = saved_output;
        component.rebase(&model, true);
        assert_eq!(component.saved.run.selected_source(), Some(&source));
        // A stale or duplicated page cannot replay an older attempt or move the frontier.
        model.workflow.output.saved_mut().unwrap().page = Some(first);
        component.rebase(&model, true);
        assert_eq!(component.saved.page, Some(2000));
        assert_eq!(component.saved.run.sequence, Some(count * 2));
        assert_eq!(
            curve(&component.saved, &component.metrics, Chart::Ap)
                .buckets
                .len(),
            2
        );
        model.workflow.output.saved_mut().unwrap().page = Some(second);
        component.reset(true);
        component.rebase(&model, true);
        assert_eq!(component.saved.run.selected_source(), Some(&source));
        assert_eq!(
            curve(&component.saved, &component.metrics, Chart::Ap)
                .buckets
                .len(),
            2
        );
    }

    #[test]
    fn replacement_pending_empty_and_failed_owners_expose_no_old_sources_or_selection() {
        let catalog = all_sources();
        let mut model = metric_model();
        select_saved_run(&mut model);
        let saved = model.workflow.output.saved_mut().unwrap();
        saved.run.as_mut().unwrap().run.as_mut().unwrap().sources = catalog.clone();
        saved.run.as_mut().unwrap().selected = Some(selection("old-selected.pt"));
        saved.page = Some(source_page(&catalog, 0));
        let mut component = Component::default();
        component.rebase(&model, true);
        let source = catalog.available.last().unwrap().clone();
        component.update(Message::Source(source.clone()));
        component.update(Message::SelectedOutput(true));
        assert!(component.saved.selected_output());
        model
            .workflow
            .output
            .saved_mut()
            .unwrap()
            .run
            .as_mut()
            .unwrap()
            .selected = Some(selection("replaced-selected.pt"));
        component.rebase(&model, true);
        assert!(component.saved.selected_output());
        assert_eq!(
            component.saved.selection().unwrap().artifact.path,
            "replaced-selected.pt"
        );
        let original = model.workflow.output.clone();
        // The same directory's reconnect opens pending, then binds the remembered
        // source only after the authoritative run matches; no old artifact is shown.
        model.peer_disconnected(crate::view_model::UiError::transport("offline"));
        component.reset(true);
        model.workflow.output.select_saved("saved-output".into());
        for _ in 0..2 {
            component.rebase(&model, true);
            assert!(component.saved.run.sources().is_empty());
            assert!(component.saved.selection().is_none());
            assert!(!component.saved.selected_output());
            assert!(
                component
                    .history()
                    .curves
                    .iter()
                    .all(|curve| curve.buckets.is_empty())
            );
        }
        model.workflow.output = original;
        model
            .workflow
            .output
            .saved_mut()
            .unwrap()
            .run
            .as_mut()
            .unwrap()
            .generation = 4;
        model
            .workflow
            .output
            .saved_mut()
            .unwrap()
            .page
            .as_mut()
            .unwrap()
            .generation = 4;
        component.rebase(&model, true);
        assert_eq!(component.saved.run.selected_source(), Some(&source));
        assert_eq!(component.saved.generation, 4);
        assert_eq!(
            curve(&component.saved, &component.metrics, Chart::Ap)
                .buckets
                .len(),
            1
        );

        for empty_open in [false, true] {
            model
                .workflow
                .output
                .select_saved(format!("replacement-{empty_open}"));
            if empty_open {
                model.workflow.output.saved_mut().unwrap().run = Some(TrainingOpenedRun {
                    checkpointpath: None,
                    deployment: None,
                    directory: "replacement-true".into(),
                    generation: 5,
                    run: None,
                    selected: None,
                });
            } else {
                model.workflow.output.saved_mut().unwrap().load =
                    crate::view_model::HistoryLoad::Opening(9);
                assert!(model.workflow.output.fail(9));
            }
            component.rebase(&model, true);
            assert!(component.saved.run.sources().is_empty());
            assert!(component.saved.selection().is_none());
            assert!(component.saved.run.sequence.is_none());
            assert!(
                component
                    .history()
                    .curves
                    .iter()
                    .all(|curve| curve.buckets.is_empty())
            );
        }
        select_saved_run(&mut model);
        let saved = model.workflow.output.saved_mut().unwrap();
        let run = saved.run.as_mut().unwrap();
        run.generation = 6;
        run.run.as_mut().unwrap().runid = "replacement-run".into();
        saved.page = None;
        component.rebase(&model, true);
        assert_eq!(
            component.saved.run.selected_source(),
            source_catalog().defaultsource.as_ref()
        );
        assert!(component.saved.selection().is_none());
        assert!(
            component
                .history()
                .curves
                .iter()
                .all(|curve| curve.buckets.is_empty())
        );
    }

    #[test]
    fn resumed_live_record_adopts_only_the_matching_saved_curves_once() {
        let catalog = all_sources();
        let selected = &catalog.available[2];
        for (matching, current, preparation) in [
            (false, false, true),
            (true, false, true),
            (true, false, false),
            (true, true, true),
            (true, true, false),
        ] {
            let mut model = metric_model();
            select_saved_run(&mut model).sources = catalog.clone();
            let mut component = Component::default();
            let training = model.workflow.training.as_mut().unwrap();
            training.sources.catalog = catalog.clone();
            training.local.progress.sequence = 1;
            if current || !preparation {
                training.metrics = Some(source_page(&catalog, 0).records[2].clone());
            }
            let saved_epochs = if current { 1 } else { 2 };
            for epoch in 0..saved_epochs {
                model.workflow.output.saved_mut().unwrap().page =
                    Some(source_page(&catalog, epoch));
                component.rebase(&model, true);
            }
            if current {
                model.workflow.output.live();
                component.rebase(&model, true);
                let training = model.workflow.training.as_mut().unwrap();
                let mut latest = source_page(&catalog, 1).records[2].clone();
                latest.sequence = training.metrics.as_ref().unwrap().sequence + 1;
                training.metrics = Some(latest);
                component.rebase(&model, true);
            }
            component.update(Message::Source(selected.clone()));
            let storage = curve(component.sources(), &component.metrics, Chart::Ap)
                .buckets
                .as_slices()
                .0
                .as_ptr();
            let shape = component.charts[Chart::Ap as usize].series[0]
                .shape
                .unwrap();
            let before = component.evaluation_span().unwrap();
            model.workflow.output.live();
            let training = model.workflow.training.as_mut().unwrap();
            training.local.generationfrontier += 1;
            training.local.active = true;
            if preparation {
                training.local.progress.sequence = 0;
                training.metrics = None;
                component.rebase(&model, true);
                assert!(component.sources().run.sources().is_empty());
                assert!(component.evaluation_span().is_none());
                // Preparation progress may arrive before there is an admitted record.
                model
                    .workflow
                    .training
                    .as_mut()
                    .unwrap()
                    .local
                    .progress
                    .sequence = 1;
                component.rebase(&model, true);
                assert!(component.evaluation_span().is_none());
            }
            let mut next = source_page(&catalog, 2).records[2].clone();
            next.attemptid = "resume".into();
            next.sequence = 0;
            next.droppedbefore = 0;
            if !matching {
                next.runid = "fresh".into();
            }
            let mut starting = next.clone();
            starting.role = TrainingRecordRole::Boundary;
            starting.progress.phase = TrainingPhase::Starting;
            let training = model.workflow.training.as_mut().unwrap();
            training.sources.catalog = catalog.clone();
            training.metrics = Some(starting);
            component.rebase(&model, true);
            assert_eq!(component.retained_run_facts(), (false, 0, None));
            if !matching {
                assert!(component.evaluation_span().is_none());
                assert_eq!(
                    component.live.run.selected_source(),
                    catalog.defaultsource.as_ref()
                );
                continue;
            }
            assert_eq!(component.live.run.selected_source(), Some(selected));
            assert_eq!(component.evaluation_span(), Some(before));
            assert_eq!(component.live.run.dropped, 0);
            if !current || preparation {
                assert!(component.saved.run.sequence.is_none());
            }
            let mut live = next.clone();
            live.sequence = 1;
            live.role = TrainingRecordRole::Live;
            live.progress.phase = TrainingPhase::Train;
            live.progress.val = None;
            live.progress.globaloptimizerstep = 15;
            model.workflow.training.as_mut().unwrap().metrics = Some(live);
            component.rebase(&model, true);
            let controls = ChartControls::new(&component, &component.prepared_page());
            assert_eq!(controls.latest.unwrap().step, 15);
            next.sequence = 2;
            let training = model.workflow.training.as_mut().unwrap();
            training.metrics = Some(next.clone());
            training.sources.observations = vec![next];
            for _ in 0..2 {
                component.rebase(&model, true);
                let ap = curve(&component.live, &component.metrics, Chart::Ap);
                assert_eq!(ap.buckets.as_slices().0.as_ptr(), storage);
                assert_eq!(ap.buckets.len(), 3);
                assert_eq!(
                    curve(&component.live, &component.metrics, Chart::Loss)
                        .buckets
                        .len(),
                    4
                );
                let [first, (last, segment)] = component.evaluation_span().unwrap();
                assert_eq!(first, before[0]);
                assert_eq!(last, 20);
                assert_eq!(segment, before[1].1);
            }
            component.charts[Chart::Ap as usize]
                .plot
                .update_series(&shape, |series| {
                    assert_eq!(series.positions.len(), 3);
                    assert_eq!(series.positions[0][0], 1.0);
                    assert_eq!(series.positions[1][0], 2.0);
                    assert_eq!(series.positions[2][0], 3.0);
                })
                .unwrap();
        }
    }

    #[test]
    fn new_live_admission_clears_all_sources_before_records_and_continuation_preserves_them() {
        let catalog = all_sources();
        let mut model = metric_model();
        let mut component = Component::default();
        let training = model.workflow.training.as_mut().unwrap();
        training.sources.catalog = catalog.clone();
        training.sources.selected = Some(selection("old-live.pt"));
        for record in source_page(&catalog, 0).records {
            model.workflow.training.as_mut().unwrap().metrics = Some(record);
            component.rebase(&model, false);
        }
        let source = catalog.available[2].clone();
        component.update(Message::Source(source.clone()));
        // A compatible next attempt continues at the next completed epoch.
        let mut resumed = source_page(&catalog, 1).records[2].clone();
        resumed.attemptid = "continued".into();
        resumed.sequence = 0;
        let old_segment = curve(&component.live, &component.metrics, Chart::Ap)
            .buckets
            .back()
            .unwrap()
            .segment;
        model.workflow.training.as_mut().unwrap().metrics = Some(resumed);
        component.rebase(&model, true);
        assert_eq!(component.live.run.selected_source(), Some(&source));
        let ap = curve(&component.live, &component.metrics, Chart::Ap);
        assert_eq!(ap.buckets.len(), 2);
        assert_eq!(ap.buckets.back().unwrap().segment, old_segment);
        // Admission hides the prior run until its identity is confirmed.
        let storage = ap.buckets.as_slices().0.as_ptr();
        let training = model.workflow.training.as_mut().unwrap();
        training.local.generationfrontier += 1;
        training.local.active = true;
        training.local.progress.sequence = 0;
        component.rebase(&model, true);
        assert!(component.live.run.sources().is_empty());
        let training = model.workflow.training.as_mut().unwrap();
        training.local.progress.sequence = 1;
        training.metrics.as_mut().unwrap().sequence = 1;
        component.rebase(&model, true);
        assert_eq!(component.live.run.selected_source(), Some(&source));
        let ap = curve(&component.live, &component.metrics, Chart::Ap);
        assert_eq!(ap.buckets.as_slices().0.as_ptr(), storage);
        assert_eq!(
            ap.buckets.len(),
            2,
            "the retained evaluation is not replayed"
        );
        component.update(Message::SelectedOutput(true));
        let generation = begin_fresh_start(&mut component, &mut model);
        component.update(Message::Selector(Selector::Sources));
        let controls = ChartControls::new(&component, &component.prepared_page());
        assert!(controls.sources.is_empty() && !controls.selected && !controls.output);
        assert!(model.workflow.output.settle_start(generation, false, false));
        component.rebase(&model, true);
        assert!(component.live.selected_output());
        assert_eq!(component.live.run.selected_source(), Some(&source));
        begin_fresh_start(&mut component, &mut model);
        let training = model.workflow.training.as_mut().unwrap();
        training.local.generationfrontier += 1;
        training.local.active = true;
        training.local.progress.sequence = 0;
        component.rebase(&model, true);
        assert!(component.live.run.sources().is_empty());
        assert!(component.live.selection().is_none());
        assert!(!component.live.selected_output());
        assert!(component.live.run.sequence.is_none());
        // A failed admission with no progress must not resurrect the old snapshot.
        model.workflow.training.as_mut().unwrap().local.active = false;
        component.rebase(&model, true);
        assert!(component.live.run.sources().is_empty());
        let training = model.workflow.training.as_mut().unwrap();
        training.local.progress.sequence = 1;
        training.sources.catalog = source_catalog();
        training.sources.selected = None;
        let mut sample = record();
        sample.runid = "new-live".into();
        training.metrics = Some(sample);
        component.rebase(&model, true);
        assert_eq!(component.live.run.id, "new-live");
        assert_eq!(
            component.live.run.selected_source(),
            source_catalog().defaultsource.as_ref()
        );
        assert_eq!(component.live.run.sources().len(), 1);
        assert!(component.live.selection().is_none());
        assert_eq!(
            curve(&component.live, &component.metrics, Chart::Loss)
                .buckets
                .len(),
            1
        );
        assert!(
            curve(&component.live, &component.metrics, Chart::Ap)
                .buckets
                .is_empty()
        );
    }

    #[test]
    fn all_source_storage_is_bounded_and_run_condition_dismissal_survives_switches() {
        let catalog = all_sources();
        let mut model = metric_model();
        select_saved_run(&mut model).sources = catalog.clone();
        let mut component = Component::default();
        for epoch in 0..=history::BUCKETS as u64 {
            // Consecutive resumed evaluations can compact together. Leave an
            // actual missing epoch so every segment needs a separate bucket.
            let mut page = source_page(&catalog, epoch * 2);
            for record in &mut page.records {
                record.attemptid = format!("attempt-{epoch}");
            }
            model.workflow.output.saved_mut().unwrap().page = Some(page);
            publish(&mut component, &mut model);
        }
        assert!(
            model
                .notices
                .rows()
                .any(|notice| notice.origin == crate::view_model::notices::Origin::ChartSaved)
        );
        assert!(
            model
                .notices
                .rows()
                .any(|notice| notice.origin
                    == crate::view_model::notices::Origin::HistoryDroppedSaved)
        );
        model.notices.dismiss_all();
        for source in &catalog.available {
            component.update(Message::Source(source.clone()));
            publish(&mut component, &mut model);
            assert!(model.notices.is_empty());
            assert_eq!(component.saved.run.sources().len(), catalog.available.len());
            assert!(
                component
                    .history()
                    .curves
                    .iter()
                    .all(|curve| curve.buckets.len() <= history::BUCKETS)
            );
            assert!(curve(&component.saved, &component.metrics, Chart::Ap).omitted > 0);
        }
        component.reset(true);
        publish(&mut component, &mut model);
        assert!(model.notices.is_empty());
    }
}

impl Component {
    /// Publish retained history conditions from both live and saved runs.
    pub(crate) fn publish_conditions(
        &mut self,
        notices: &mut crate::view_model::notices::NoticeStore,
    ) {
        self.live.publish_conditions(notices, false);
        self.saved.publish_conditions(notices, true);
    }
}
