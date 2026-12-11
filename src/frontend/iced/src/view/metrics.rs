//! Bounded visual summaries; native records remain authoritative history.
mod catalog;
mod chart;
mod history;
mod sources;
use crate::fluent_theme::Element;
use crate::view::shared::controls;
use crate::view::shared::controls::button;
pub use catalog::Chart;
use catalog::Metric;
use chart::RetainedChart;
use iced::widget::{column, container, row, text};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Selector {
    Sources,
    Charts,
    Display,
}

#[derive(Debug, Clone)]
pub enum Message {
    Visible(Chart, bool),
    Source(crate::generated::TrainingMetricSource),
    SelectedOutput(bool),
    Reset,
    Selector(Selector),
    Page(usize),
    PlotSize(iced::Size),
    Group(catalog::Group),
    Expand(Option<Chart>),
    Epoch(bool),
    Log(bool),
    StepFrequency(u64),
    IgnoreOutliers(bool),
    Plot(Chart, iced_plot::PlotUiMessage),
}
/// Read-only rendered-view facts, collected only by enabled acceptance workflows.
#[derive(Debug, Clone)]
pub(crate) struct ChartView {
    pub ranges: [[f64; 2]; 2],
    pub plot_bounds: iced::Rectangle,
    pub legend_collapsed: bool,
    pub legend_control: String,
    pub plot_area_control: String,
    pub visible: bool,
}
#[derive(Clone, Copy, PartialEq, Eq)]
struct GridSize {
    columns: usize,
    capacity: usize,
}
impl GridSize {
    fn measured(width: f32, height: f32) -> Self {
        // Leave room for the title, axis labels and legend in each cell.
        let gap = Component::GAP;
        let columns = if width >= 2.0 * 280.0 + gap { 2 } else { 1 };
        let rows = ((height + gap) / (140.0 + gap)).floor().max(1.0) as usize;
        Self {
            columns,
            capacity: rows * columns,
        }
    }
}

struct ChartPage {
    selected_count: usize,
    index: usize,
    pages: usize,
    visible: u16,
    columns: usize,
}
impl ChartPage {
    fn contains(&self, kind: Chart) -> bool {
        self.visible & (1 << kind as usize) != 0
    }
    fn rows(&self) -> usize {
        (self.visible.count_ones() as usize).div_ceil(self.columns)
    }
}
pub struct Component {
    charts: Vec<RetainedChart>,
    metrics: Vec<Metric>,
    epoch: bool,
    log: bool,
    step_frequency: u64,
    ignore_outliers: bool,
    selector: Option<Selector>,
    page: usize,
    grid_size: GridSize,
    group: catalog::Group,
    expanded: Option<Chart>,
    live: sources::SourceHistories,
    saved: sources::SourceHistories,
    saved_selected: bool,
}
impl Default for Component {
    fn default() -> Self {
        let metrics = catalog::catalog();
        Self {
            charts: RetainedChart::from_catalog(&metrics),
            live: sources::SourceHistories::new(&metrics),
            saved: sources::SourceHistories::new(&metrics),
            saved_selected: false,
            metrics,
            epoch: true,
            log: false,
            step_frequency: 3,
            ignore_outliers: false,
            selector: None,
            page: 0,
            grid_size: GridSize {
                columns: 1,
                capacity: Chart::ALL.len(),
            },
            group: catalog::Group::Training,
            expanded: None,
        }
    }
}
impl Component {
    pub(crate) fn chart_view(&self, kind: Chart) -> Option<ChartView> {
        let chart = self.charts.iter().find(|chart| chart.kind == kind)?;
        Some(ChartView {
            ranges: chart.plot.view_ranges()?,
            plot_bounds: chart.plot.view_bounds()?,
            legend_collapsed: chart.plot.legend_collapsed(),
            legend_control: chart.plot.legend_control_id(),
            plot_area_control: chart.plot.plot_area_control_id(),
            visible: self.chart_page(self.grid_size).contains(kind),
        })
    }
    pub(crate) fn retained_source_facts(
        &self,
    ) -> Option<(&crate::generated::TrainingMetricSource, u64, u64, u64)> {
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
            self.sources().sequence?,
            self.sources().dropped,
            observation,
        ))
    }
    pub(crate) fn retained_run_facts(&self) -> (bool, u64, Option<u64>) {
        (
            self.saved_selected,
            self.sources().generation,
            self.sources().page,
        )
    }
    fn invalidate(&mut self) {
        for chart in &mut self.charts {
            chart.dirty = true;
        }
    }
    fn apply_history_changes(&mut self, changes: sources::Changes) {
        for chart in &mut self.charts {
            if changes.source_replaced {
                chart.plot.replace_point_source();
            }
            chart.dirty |= changes.charts & (1 << chart.kind as usize) != 0;
        }
    }
    fn sources(&self) -> &sources::SourceHistories {
        if self.saved_selected {
            &self.saved
        } else {
            &self.live
        }
    }
    fn sources_mut(&mut self) -> &mut sources::SourceHistories {
        if self.saved_selected {
            &mut self.saved
        } else {
            &mut self.live
        }
    }
    fn history(&self) -> &history::History {
        self.sources().history()
    }
    #[cfg(test)]
    fn clear(&mut self) {
        self.live.clear(&self.metrics);
        self.saved.clear(&self.metrics);
        self.apply_history_changes(sources::Changes::REPLACED);
    }
    pub fn reset(&mut self, visible: bool) {
        // Transport reconnection retires no run. Bootstrap/rebase decides whether
        // the authoritative run or selected directory actually changed.
        if visible {
            self.prepare();
        }
    }
    pub fn rebase(&mut self, model: &crate::view_model::ApplicationModel, visible: bool) {
        let live_changed = model
            .workflow
            .training
            .as_ref()
            .map_or_else(sources::Changes::default, |training| {
                self.live.rebase_live(training, &self.metrics)
            });
        let selected = model.workflow.output.saved().is_some();
        let saved_changed =
            model
                .workflow
                .output
                .saved()
                .map_or_else(sources::Changes::default, |saved| {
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
    pub fn update(&mut self, message: Message) {
        match message {
            Message::Source(source) => {
                if self.sources_mut().select(&source) {
                    self.apply_history_changes(sources::Changes::REPLACED);
                }
            }
            Message::SelectedOutput(value) => self.sources_mut().show_selected_output(value),
            Message::Group(group) => self.group = group,
            Message::Page(page) => self.page = page,
            Message::PlotSize(size) => {
                let grid_size = GridSize::measured(size.width, size.height);
                if self.grid_size == grid_size {
                    return;
                }
                self.grid_size = grid_size;
            }
            Message::Visible(kind, visible) => {
                if let Some(chart) = self.charts.iter_mut().find(|c| c.kind == kind) {
                    chart.visible = visible;
                }
            }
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
            Message::Plot(kind, message) => {
                if let Some(chart) = self.charts.iter_mut().find(|c| c.kind == kind) {
                    chart.plot.update(message);
                }
            }
        }
        self.prepare();
    }
    fn chart_page(&self, grid: GridSize) -> ChartPage {
        let selected = self.charts.iter().filter(|chart| chart.visible);
        let selected_count = selected.clone().count();
        let mut page = ChartPage {
            selected_count,
            index: 0,
            pages: 1,
            visible: 0,
            columns: grid.columns,
        };
        if self.sources().selected_output() {
            return page;
        }
        if let Some(kind) = self.expanded {
            page.columns = 1;
            page.visible = 1 << kind as usize;
        } else {
            page.pages = selected_count.div_ceil(grid.capacity);
            page.index = self.page.min(page.pages.saturating_sub(1));
            page.visible = selected
                .skip(page.index * grid.capacity)
                .take(grid.capacity)
                .fold(0, |mask, chart| mask | (1 << chart.kind as usize));
        }
        page
    }
    fn prepare(&mut self) {
        let page = self.chart_page(self.grid_size);
        let histories = if self.saved_selected {
            &self.saved
        } else {
            &self.live
        };
        let expanded = self.expanded.filter(|_| !histories.selected_output());
        let history = histories.history();
        for chart in &mut self.charts {
            chart.set_expanded(expanded == Some(chart.kind));
            if page.contains(chart.kind) {
                chart.prepare(history, self.epoch, self.log, self.step_frequency);
            }
        }
    }
    const GAP: f32 = crate::fluent_theme::CONTROL_GAP;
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
    fn selector_body(&self, panel: Selector) -> Element<'_, Message> {
        let histories = self.sources();
        match panel {
            Selector::Sources => {
                let mut choices = controls::grid(156.0, 4);
                for source in histories.sources() {
                    choices = choices.push(controls::choice(
                        format!(
                            "train.metrics.source.{:?}.{}.{:?}",
                            source.scope, source.modelid, source.weights
                        ),
                        Self::source_label(source),
                        !histories.selected_output() && histories.selected_source() == Some(source),
                        Some(Message::Source(source.clone())),
                    ));
                }
                if histories.selection().is_some() {
                    choices = choices.push(controls::choice(
                        "train.metrics.selected_output".into(),
                        "Selected output",
                        histories.selected_output(),
                        Some(Message::SelectedOutput(true)),
                    ));
                }
                if histories.sources().is_empty() && histories.selection().is_none() {
                    text("No recorded sources").size(12).into()
                } else {
                    choices.into()
                }
            }
            Selector::Charts => {
                let mut groups = controls::grid(114.0, 4);
                for group in catalog::Group::ALL {
                    groups = groups.push(controls::selected_cell(
                        format!("train.metrics.group.{group:?}"),
                        group.label(),
                        self.group == group,
                        Some(Message::Group(group)),
                    ));
                }
                groups = groups.push(
                    controls::action_cell("Reset to main charts", Some(Message::Reset))
                        .id("train.metrics.reset"),
                );
                let mut choices = controls::grid(145.0, 4);
                for chart in self
                    .charts
                    .iter()
                    .filter(|chart| chart.kind.group() == self.group)
                {
                    let kind = chart.kind;
                    choices = choices.push(
                        controls::toggle_cell(kind.label(), chart.visible, true, move |value| {
                            Message::Visible(kind, value)
                        })
                        .id(format!("train.metrics.visible.{kind:?}")),
                    );
                }
                column![groups, choices].spacing(Self::GAP).into()
            }
            Selector::Display => {
                let frequency = iced_aw::number_input(
                    &self.step_frequency,
                    1..=u64::MAX,
                    Message::StepFrequency,
                )
                .id("train.metrics.step_frequency")
                .ignore_scroll(true)
                .ignore_buttons(true)
                .width(crate::view::workflow::fields::NUMBER_WIDTH);
                let field = crate::view::workflow::fields::labeled_field(
                    "Step frequency",
                    frequency.into(),
                );
                let help = container(text(
                    "Minimum recorded optimizer steps between plotted observations. Losses remain epoch-to-date means."
                ).size(12)).width(280);
                controls::grid(178.0, 4)
                    .push(
                        controls::toggle_cell("Epoch axis", self.epoch, true, Message::Epoch)
                            .id("train.metrics.epoch"),
                    )
                    .push(
                        controls::toggle_cell("Log loss scale", self.log, true, Message::Log)
                            .id("train.metrics.log"),
                    )
                    .push(
                        controls::toggle_cell(
                            "Ignore scale outliers",
                            self.ignore_outliers,
                            true,
                            Message::IgnoreOutliers,
                        )
                        .id("train.metrics.ignore_outliers"),
                    )
                    .push(crate::view::shared::tooltip::passive(field, help).show_on_focus())
                    .into()
            }
        }
    }
    pub fn view(&self, width: f32, plot_width: f32, height: f32) -> Element<'_, Message> {
        let histories = self.sources();
        let selection = histories.selection();
        let history_name = if self.saved_selected {
            "Saved history"
        } else {
            "Current run"
        };
        let source = if histories.selected_output() {
            "Selected output".to_owned()
        } else {
            histories
                .selected_source()
                .map_or_else(|| "No recorded source".into(), Self::source_label)
        };
        let page = self.chart_page(GridSize::measured(plot_width, height));
        let selector = |panel, id: &'static str, label: String| {
            controls::disclosure_button(
                id,
                label,
                self.selector == Some(panel),
                Message::Selector(panel),
            )
        };
        let toolbar = row![
            selector(
                Selector::Sources,
                "train.metrics.sources",
                format!("{history_name} · {source}")
            )
            .width(iced::Fill),
            selector(
                Selector::Charts,
                "train.metrics.charts",
                format!("Charts ({})", page.selected_count)
            ),
            selector(
                Selector::Display,
                "train.metrics.display",
                "Plot settings".into()
            ),
        ]
        .push(self.expanded.map(|_| {
            button("Back to charts")
                .focusable()
                .id("train.metrics.back")
                .on_press(Message::Expand(None))
        }))
        .spacing(Self::GAP);
        let paging = (page.pages > 1 && histories.sequence.is_some()).then(|| {
            let mut navigation = row![text("Chart pages").size(12)]
                .align_y(iced::Center)
                .spacing(Self::GAP);
            for index in 0..page.pages {
                navigation = navigation.push(
                    controls::selected_cell(
                        format!("train.metrics.page.{index}"),
                        text((index + 1).to_string()),
                        index == page.index,
                        Some(Message::Page(index)),
                    )
                    .width(iced::Shrink),
                );
            }
            navigation.wrap().vertical_spacing(Self::GAP)
        });
        let workspace: Element<'_, Message> = if histories.selected_output() && selection.is_some()
        {
            let selection = selection.unwrap();
            let mut facts = column![
                text(format!(
                    "Selected output · {:?} · {:?}",
                    selection.method, selection.artifact.weights
                )),
                text(selection.artifact.path.clone()),
                text(format!(
                    "Validation box AP: {:.4}",
                    selection.validation.bbox.ap
                ))
            ]
            .spacing(6);
            if let Some(mask) = &selection.validation.mask {
                facts = facts.push(text(format!("Validation mask AP: {:.4}", mask.ap)));
            }
            for ingredient in &selection.ingredients {
                facts = facts.push(text(format!(
                    "Model {} · coefficient {:.4} · {}",
                    ingredient.modelid, ingredient.coefficient, ingredient.sha256
                )));
            }
            container(facts).center(iced::Fill).into()
        } else if page.visible == 0 {
            container(text("No charts selected"))
                .center(iced::Fill)
                .into()
        } else if histories.sequence.is_none() {
            container(text("No training data yet"))
                .center(iced::Fill)
                .into()
        } else {
            let rows = page.rows();
            let gap = Self::GAP.min(height / (rows * 2) as f32);
            let tile_height = (height - gap * (rows - 1) as f32) / rows as f32;
            let mut grid = iced::widget::Grid::new()
                .columns(page.columns)
                .height(iced::Fill)
                .spacing(gap);
            let history = histories.history();
            for chart in self.charts.iter().filter(|chart| page.contains(chart.kind)) {
                let kind = chart.kind;
                let header = crate::view::shared::header_frame(
                    container(
                        button(text(kind.label()).size(12))
                            .focusable()
                            .id(format!("train.metrics.expand.{kind:?}"))
                            .on_press(Message::Expand(if self.expanded.is_some() {
                                None
                            } else {
                                Some(kind)
                            })),
                    )
                    .center_x(iced::Fill),
                    crate::fluent_theme::container_workspace,
                );
                let body: Element<'_, Message> = if chart.has_data(history) {
                    chart.plot.view_with_header(
                        header,
                        (tile_height * 0.3).min(128.0),
                        crate::view::shared::tooltip::passive,
                        move |message| Message::Plot(kind, message),
                    )
                } else {
                    column![
                        header,
                        container(
                            text(match kind.group() {
                                catalog::Group::Evaluation => "Waiting for validation",
                                catalog::Group::Training | catalog::Group::Performance =>
                                    "No recorded measurements",
                            })
                            .size(12),
                        )
                        .center(iced::Fill)
                    ]
                    .spacing(2)
                    .height(iced::Fill)
                    .into()
                };
                grid = grid.push(
                    container(iced::widget::keyed_column([(kind, body)]).height(iced::Fill))
                        .clip(true)
                        .id(format!("train.metrics.chart.{kind:?}"))
                        .width(iced::Fill)
                        .height(iced::Fill)
                        .style(crate::fluent_theme::container_workspace),
                );
            }
            grid.into()
        };
        let panel = self.selector.map(|panel| {
            container(iced::widget::scrollable(self.selector_body(panel)).height(iced::Shrink))
                .height(iced::Shrink.max(224.0))
                .padding(6)
                .style(crate::fluent_theme::container_card)
                .id("train.metrics.selector")
        });
        // The toolbar and its optional choices share one fixed position in the
        // tree. Opening a selector leaves the plot tree and its aspect intact.
        column![
            column![toolbar].push(panel).spacing(Self::GAP),
            iced::widget::sensor(
                container(workspace)
                    .id("train.metrics.plot")
                    .width(plot_width)
                    .height(height)
            )
            .on_show(Message::PlotSize)
            .on_resize(Message::PlotSize),
        ]
        .push(paging)
        .spacing(Self::GAP)
        .align_x(iced::Center)
        .width(width)
        .into()
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use crate::generated::*;
    use iced::widget::shader::Program;
    use iced::{Event, Point, Rectangle, Size, mouse};
    use iced_plot::{PlotUiMessage, PlotWidget};
    const BOX_AP50: catalog::Source = catalog::Source::Evaluation {
        kind: EvaluationMetricKind::Box,
        field: MetricSummaryField::Ap50,
    };
    pub(super) fn source_catalog() -> TrainingSourceCatalog {
        let source = TrainingMetricSource {
            scope: TrainingRecordScope::Model,
            modelid: 0,
            weights: EvaluatedWeights::Ordinary,
        };
        TrainingSourceCatalog {
            defaultsource: Some(source.clone()),
            available: vec![source],
        }
    }
    fn metric_model() -> crate::view_model::ApplicationModel {
        let mut model = crate::view_model::test_support::bootstrapped();
        model.workflow.training.as_mut().unwrap().sources.catalog = source_catalog();
        model
    }
    pub(super) fn histories(metrics: &[Metric]) -> sources::SourceHistories {
        let mut histories = sources::SourceHistories::new(metrics);
        histories.run = "run".into();
        histories.reconcile(&source_catalog(), metrics);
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
        &history.history().curves[metrics.iter().position(|m| m.chart == chart).unwrap()]
    }
    fn field_curve<'a>(
        history: &'a sources::SourceHistories,
        metrics: &[Metric],
        source: catalog::Source,
    ) -> &'a history::Curve {
        &history.history().curves[metrics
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
        assert_eq!(component.live.sequence, Some(10));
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
            assert_eq!(component.live.sequence, Some(12));
            assert_eq!(component.live.dropped, 3);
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
            assert_eq!(component.live.sequence, Some(12));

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
            assert_eq!(component.live.sequence, Some(1));
            assert_eq!(component.live.dropped, 0);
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
        model.workflow.output.saved_mut().unwrap().page = Some(TrainingHistoryPage {
            generation: 3,
            nextcursor: 100,
            more: false,
            records: vec![ordinary, ema, session],
        });
        let mut component = Component::default();
        component.rebase(&model, false);
        component.rebase(&model, false);
        let ap = field_curve(&component.saved, &component.metrics, BOX_AP50);
        assert_eq!(ap.buckets.len(), 1);
        assert_eq!(ap.buckets[0].first.value, 0.9);
        let loss = curve(&component.saved, &component.metrics, Chart::Loss);
        assert_eq!(loss.buckets.len(), 1);
        assert!(!loss.missing);
        assert_eq!(component.saved.sequence, Some(2));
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
    fn gaps_invalid_evaluations_and_resumed_attempts_never_join() {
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
            .zip(&history.history().curves)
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
        }
        sample.sequence += 1;
        sample.progress.elapsedseconds += 1.0;
        sample.progress.scalars.gpuutilizationpercent = None;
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
        assert_eq!(
            component.live.history().curves[0].buckets[0].first.epoch,
            1.1
        );
        sample.sequence += 1;
        sample.progress.elapsedseconds += 0.2;
        assert_ne!(component.live.ingest(&sample, &component.metrics), 0);
        sample.sequence += 1;
        sample.progress.phase = TrainingPhase::Validate;
        assert_eq!(component.live.ingest(&sample, &component.metrics), 0);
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
        for (width, columns, capacity) in [(450.0, 1, 3), (910.0, 2, 6)] {
            component.update(Message::PlotSize(Size::new(width, 511.875)));
            component.update(Message::Page(0));
            let page = component.chart_page(component.grid_size);
            assert_eq!(page.columns, columns);
            assert_eq!(page.visible.count_ones(), capacity);
            component.update(Message::Page(usize::MAX));
            let page = component.chart_page(component.grid_size);
            assert_eq!(page.index, page.pages - 1);
            assert!(page.contains(Chart::Gpu));
            assert_eq!(page.visible.count_ones(), 3);
        }
        component.update(Message::Reset);
        component.clear();
        component.prepare();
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

    fn redraw(component: &mut Component, kind: Chart, state: &mut PlotState) -> bool {
        plot_event(
            component,
            kind,
            state,
            Event::Window(iced::window::Event::RedrawRequested(
                iced::time::Instant::now(),
            )),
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
                let mut summary = evaluation();
                summary.bbox.ap50 = if index == 0 { 0.2 } else { 0.8 };
                summary.mask = Some(summary.bbox.clone());
                sample.progress.val = Some(summary);
                if saved {
                    sample.runid = "saved".into();
                    sample.attemptid = "saved-attempt".into();
                    sample.progress.epoch += 10;
                    sample.progress.globaloptimizerstep += 100;
                }
                sample
            })
            .collect()
    }

    pub(crate) fn dashboard(saved: bool) -> (Component, crate::view_model::ApplicationModel) {
        let mut component = Component::default();
        let mut model = metric_model();
        for sample in dashboard_records(false) {
            model.workflow.training.as_mut().unwrap().metrics = Some(sample);
            component.rebase(&model, true);
        }
        if saved {
            select_saved_run(&mut model);
            model.workflow.output.saved_mut().unwrap().page = Some(TrainingHistoryPage {
                generation: 3,
                nextcursor: 100,
                more: false,
                records: dashboard_records(true),
            });
            component.rebase(&model, true);
        }
        assert_eq!(component.saved_selected, saved);
        for kind in Chart::ALL {
            component.update(Message::Visible(kind, true));
        }
        assert!(component.charts.iter().all(|chart| !chart.dirty));
        (component, model)
    }

    struct DashboardInput {
        appearance: UiSettingsState,
        renderer: iced::Renderer,
        cache: iced_runtime::user_interface::Cache,
    }

    impl DashboardInput {
        fn new() -> Self {
            use iced::advanced::renderer::Headless;
            let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
                Default::default(),
                Some("wgpu"),
            ))
            .expect("Train point picking requires the container renderer");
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

        fn send(
            &mut self,
            component: &mut Component,
            enabled: bool,
            event: Event,
            cursor: mouse::Cursor,
        ) -> Vec<String> {
            use iced::advanced::widget;
            #[derive(Default)]
            struct Labels(Vec<String>);
            impl widget::Operation for Labels {
                fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
                    visit(self);
                }
                fn text(&mut self, _: Option<&widget::Id>, _: Rectangle, value: &str) {
                    if value.contains("\nx: ") {
                        self.0.push(value.to_owned());
                    }
                }
            }
            self.appearance.showtooltips = enabled;
            let _scope = crate::view::shared::tooltip::appearance(Some(&self.appearance));
            let mut ui = iced_runtime::UserInterface::build(
                component.view(900.0, 840.0, 500.0),
                Size::new(900.0, 700.0),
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
            let mut labels = Labels::default();
            ui.operate(&self.renderer, &mut labels);
            self.cache = ui.into_cache();
            for message in messages {
                component.update(message);
            }
            labels.0
        }

        fn frame(
            &mut self,
            component: &mut Component,
            enabled: bool,
            cursor: mouse::Cursor,
        ) -> Vec<String> {
            self.send(
                component,
                enabled,
                Event::Window(iced::window::Event::RedrawRequested(
                    iced::time::Instant::now(),
                )),
                cursor,
            )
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
        input.frame(&mut component, true, away);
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

        component.rebase(&model, true);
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
        assert_eq!(
            component.charts[kind as usize]
                .plot
                .point_position(iced_plot::PointId {
                    series_id,
                    point_index: 0
                }),
            Some([1.0, 0.001])
        );
        assert!(input.frame(&mut component, true, away).is_empty());
        input.click(&mut component, first);
        assert_eq!(input.frame(&mut component, true, away), picked);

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
        model.workflow.output.saved_mut().unwrap().page = Some(TrainingHistoryPage {
            generation: 3,
            nextcursor: 100,
            more: false,
            records: replay,
        });
        assert!(input.frame(&mut component, false, away).is_empty());
        component.rebase(&model, false);
        component.rebase(&model, true);
        assert_eq!(
            component.charts[kind as usize]
                .plot
                .point_position(iced_plot::PointId {
                    series_id,
                    point_index: 0
                }),
            Some([1.0, 0.001])
        );
        assert!(input.frame(&mut component, true, away).is_empty());
        input.click(&mut component, first);
        assert_eq!(input.frame(&mut component, true, away), picked);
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
            input.frame(&mut component, true, away);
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
        model.workflow.output.saved_mut().unwrap().page = Some(TrainingHistoryPage {
            generation: 3,
            nextcursor: 100,
            more: false,
            records: vec![saved.clone()],
        });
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
        model.workflow.output.saved_mut().unwrap().page = Some(TrainingHistoryPage {
            generation: 3,
            nextcursor: 100,
            more: false,
            records: vec![saved],
        });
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
        model.workflow.output.saved_mut().unwrap().page = Some(TrainingHistoryPage {
            generation: 3,
            nextcursor: 100,
            more: false,
            records: vec![saved],
        });
        component.rebase(&model, true);
        assert!(component.saved_selected);
        assert_eq!(component.history().curves[0].buckets[0].first.value, 77.0);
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
        assert_eq!(component.live.history().curves[0].buckets.len(), 2);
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
        assert!(component.live.sequence.is_none());
        assert_eq!(
            component.saved.history().curves[0].buckets[0].first.value,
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
        assert_eq!(component.live.sources().len(), TRAINING_MODEL_CAPACITY + 1);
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
            assert_eq!(component.live.selected_source(), Some(source));
        }
        assert_eq!(
            model.workflow.training.as_ref().unwrap().metrics.as_ref(),
            Some(&current)
        );
        assert_eq!(component.live.sources().len(), catalog.available.len());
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
                selected.page = Some(TrainingHistoryPage {
                    generation: 3,
                    nextcursor: 100,
                    more: false,
                    records: records.clone(),
                });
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
                assert_eq!(history.sequence, Some(TRAINING_MODEL_CAPACITY as u64 + 2));
                assert_eq!(history.dropped, 7);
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
    fn source_page(catalog: &TrainingSourceCatalog, epoch: u64) -> TrainingHistoryPage {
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
                assert_eq!(component.saved.selected_source(), Some(source));
                assert_eq!(component.saved.run, "saved");
                assert_eq!(component.retained_run_facts(), (true, 3, Some(cursor)));
                assert_eq!(component.saved.sequence, Some(sequence));
                assert_eq!(component.saved.dropped, 7);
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
        assert_eq!(component.live.selected_source(), Some(&live_source));
        assert!(component.live.selected_output());
        let page = component.chart_page(component.grid_size);
        assert_eq!(page.visible, 0);
        assert!(page.pages <= 1);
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
        assert_eq!(component.saved.selected_source(), Some(&source));
        // A stale or duplicated page cannot replay an older attempt or move the frontier.
        model.workflow.output.saved_mut().unwrap().page = Some(first);
        component.rebase(&model, true);
        assert_eq!(component.saved.page, Some(2000));
        assert_eq!(component.saved.sequence, Some(count * 2));
        assert_eq!(
            curve(&component.saved, &component.metrics, Chart::Ap)
                .buckets
                .len(),
            2
        );
        model.workflow.output.saved_mut().unwrap().page = Some(second);
        component.reset(true);
        component.rebase(&model, true);
        assert_eq!(component.saved.selected_source(), Some(&source));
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
            assert!(component.saved.sources().is_empty());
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
        assert_eq!(component.saved.selected_source(), Some(&source));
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
            assert!(component.saved.sources().is_empty());
            assert!(component.saved.selection().is_none());
            assert!(component.saved.sequence.is_none());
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
            component.saved.selected_source(),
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
        // A compatible next attempt appends with a truthful disconnected segment.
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
        assert_eq!(component.live.selected_source(), Some(&source));
        let ap = curve(&component.live, &component.metrics, Chart::Ap);
        assert_eq!(ap.buckets.len(), 2);
        assert_ne!(ap.buckets.back().unwrap().segment, old_segment);
        // The native pending-admission state hides old sources; a confirmed
        // continuation of the same run restores only its compatible source choice.
        let training = model.workflow.training.as_mut().unwrap();
        training.local.generationfrontier += 1;
        training.local.active = true;
        training.local.progress.sequence = 0;
        component.rebase(&model, true);
        assert!(component.live.sources().is_empty());
        let training = model.workflow.training.as_mut().unwrap();
        training.local.progress.sequence = 1;
        training.metrics.as_mut().unwrap().sequence = 1;
        component.rebase(&model, true);
        assert_eq!(component.live.selected_source(), Some(&source));
        component.update(Message::SelectedOutput(true));
        let training = model.workflow.training.as_mut().unwrap();
        training.local.generationfrontier += 1;
        training.local.active = true;
        training.local.progress.sequence = 0;
        component.rebase(&model, true);
        assert!(component.live.sources().is_empty());
        assert!(component.live.selection().is_none());
        assert!(!component.live.selected_output());
        assert!(component.live.sequence.is_none());
        // A failed admission with no progress must not resurrect the old snapshot.
        model.workflow.training.as_mut().unwrap().local.active = false;
        component.rebase(&model, true);
        assert!(component.live.sources().is_empty());
        let training = model.workflow.training.as_mut().unwrap();
        training.local.progress.sequence = 1;
        training.sources.catalog = source_catalog();
        training.sources.selected = None;
        let mut sample = record();
        sample.runid = "new-live".into();
        training.metrics = Some(sample);
        component.rebase(&model, true);
        assert_eq!(component.live.run, "new-live");
        assert_eq!(
            component.live.selected_source(),
            source_catalog().defaultsource.as_ref()
        );
        assert_eq!(component.live.sources().len(), 1);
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
            let mut page = source_page(&catalog, epoch);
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
            assert_eq!(component.saved.sources().len(), catalog.available.len());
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
    pub(crate) fn publish_conditions(
        &mut self,
        notices: &mut crate::view_model::notices::NoticeStore,
    ) {
        self.live.publish_conditions(notices, false);
        self.saved.publish_conditions(notices, true);
    }
}
