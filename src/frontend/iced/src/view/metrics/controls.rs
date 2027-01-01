//! Read-only menu projection. Plot lifetimes and history stay with the component.
use super::{
    Chart, ChartPage, Component, Group, Selector,
    chart::{RetainedChart, RetainedSeries},
    history::History,
};
use crate::generated::{FeatureId, TrainingMetricSource};

/// Borrows dashboard data for menus, paging and the current readings panel.
pub(crate) struct ChartControls<'a> {
    /// Currently open toolbar panel, if any.
    pub(crate) selector: Option<Selector>,
    /// Whether the recorded source menu is open.
    pub(crate) sources_open: bool,
    /// Whether chart selection is expanded.
    pub(crate) charts_open: bool,
    /// Whether axis and sampling controls are exposed.
    pub(crate) display_open: bool,
    /// Whether the admitted view uses the saved run.
    pub(crate) saved: bool,
    /// Selected output caption, recorded stream description or missing-source message.
    pub(crate) source_label: String,
    /// Total selected plots before pagination.
    pub(crate) count: usize,
    /// Whether an expanded plot offers a return to the grid.
    pub(crate) back: bool,
    /// Recorded streams materialized only while their menu is open.
    pub(crate) sources: Vec<SourceChoice<'a>>,
    /// Whether neither recorded sources nor an output summary are available.
    pub(crate) empty: bool,
    /// Whether the current run has a selected output summary to show.
    pub(crate) output: bool,
    /// Whether the selected output summary is currently displayed.
    pub(crate) selected: bool,
    /// Ordered categories with the active chart group marked.
    pub(crate) groups: [GroupChoice; Group::ALL.len()],
    /// Chart toggles restricted to the current category.
    pub(crate) available: ChartChoices<'a>,
    /// Unfiltered chart toggles for the full selector.
    pub(crate) all: ChartChoices<'a>,
    /// Borrowed run identifier or an empty string before admission.
    pub(crate) run: &'a str,
    /// Most recent recorded position across segments when viewing a source.
    pub(crate) latest: Option<ChartPosition>,
    /// Whether the default chart selection action is offered.
    pub(crate) reset: bool,
    /// Whether the horizontal coordinate is epoch progress.
    pub(crate) epoch: bool,
    /// Whether loss values are plotted on a logarithmic scale.
    pub(crate) log: bool,
    /// Whether automatic vertical fitting ignores outliers.
    pub(crate) ignore_outliers: bool,
    /// Minimum optimizer step interval between displayed samples.
    pub(crate) frequency: u64,
    /// Maximum accepted sampling interval in optimizer steps.
    pub(crate) limit: u64,
    /// Whether multiple pages and an admitted record sequence warrant navigation.
    pub(crate) paging: bool,
    /// Navigation choices populated only while paging is available.
    pub(crate) pages: Vec<PageChoice>,
    /// Per-curve observations for charts on the prepared page.
    pub(crate) readings: Readings<'a>,
}

impl crate::studio::Page for crate::generated::TrainingSelection {
    /// Display selected training output within the Train workspace.
    const FEATURE: FeatureId = FeatureId::Train;
}

impl crate::studio::Page for ChartControls<'_> {
    /// Route dashboard menu actions through Train.
    const FEATURE: FeatureId = FeatureId::Train;
}

/// Describes one recorded training stream in the source selector.
pub(crate) struct SourceChoice<'a> {
    /// Control ID derived from scope, model and evaluated weights.
    pub(crate) id: String,
    /// Native source identity borrowed from the current run.
    pub(crate) value: &'a TrainingMetricSource,
    /// Human-readable scope and weight description.
    pub(crate) label: String,
    /// Whether this stream is current while viewing plots.
    pub(crate) selected: bool,
}
/// Presents a chart category in the menu.
pub(crate) struct GroupChoice {
    /// Category passed back on activation.
    pub(crate) group: Group,
    /// Static title for the category button.
    pub(crate) label: &'static str,
    /// Whether chart choices are filtered to this category.
    pub(crate) active: bool,
}
/// Reports training progress at one retained observation.
pub(crate) struct ChartPosition {
    /// Epoch coordinate recorded for the observation.
    pub(crate) epoch: f64,
    /// Optimizer step at the recorded position.
    pub(crate) step: i64,
}

/// Provides borrowed plot choices with an optional category filter.
pub(crate) struct ChartChoices<'a> {
    /// Retained charts in dashboard order.
    charts: &'a [RetainedChart],
    /// Category restriction, absent for the full list.
    group: Option<Group>,
}

impl ChartChoices<'_> {
    /// Yield toggle choices matching the requested category in chart order.
    pub(crate) fn iter(&self) -> impl Iterator<Item = ChartChoice> {
        self.charts
            .iter()
            .filter(|chart| match self.group {
                Some(group) => chart.kind.group() == group,
                None => true,
            })
            .map(|chart| ChartChoice {
                kind: chart.kind,
                label: chart.kind.label(),
                visible: chart.visible,
            })
    }
}

/// Presents a chart visibility option independent of pagination.
pub(crate) struct ChartChoice {
    /// Plot identity returned when its toggle changes.
    pub(crate) kind: Chart,
    /// Static chart title for the selector.
    pub(crate) label: &'static str,
    /// Whether the user has included this chart in the dashboard.
    pub(crate) visible: bool,
}
/// Pairs an internal page index with its navigation caption.
pub(crate) struct PageChoice {
    /// Zero-based destination used by the page message.
    pub(crate) index: usize,
    /// One-based page number shown to the user.
    pub(crate) number: usize,
    /// Whether this page contains the displayed grid.
    pub(crate) active: bool,
}

/// Borrows curves and page membership for the readings list.
pub(crate) struct Readings<'a> {
    /// Chart definitions used to group measurements.
    charts: &'a [RetainedChart],
    /// Selected source history supplying unsampled endpoints.
    history: &'a History,
    /// Page whose chart mask restricts the list.
    page: ChartPage,
}

/// Groups the latest recorded readings for a single plotted chart.
pub(crate) struct ChartReadings<'a> {
    /// Chart identity shared by all readings in this group.
    pub(crate) kind: Chart,
    /// Heading for the group of measurements.
    pub(crate) label: &'static str,
    /// Borrowed catalog mappings for curves in the chart.
    series: &'a [RetainedSeries],
    /// Source history used to resolve each curve's latest record.
    history: &'a History,
}

/// Reports a curve's latest retained measurement independently of plot sampling.
pub(crate) struct Reading<'a> {
    /// Catalog position identifying this curve across chart groups.
    pub(crate) index: usize,
    /// Borrowed curve caption including any reported evaluation limit.
    pub(crate) series: &'a str,
    /// Epoch coordinate of this curve's last recorded point.
    pub(crate) epoch: f64,
    /// Optimizer step of this curve's last recorded point.
    pub(crate) step: i64,
    /// Recorded endpoint before plot sampling or scaling.
    pub(crate) value: f64,
}

impl Readings<'_> {
    /// Yield charts on the prepared page that have retained observations.
    pub(crate) fn iter(&self) -> impl Iterator<Item = ChartReadings<'_>> {
        self.charts
            .iter()
            .filter(|chart| self.page.contains(chart.kind) && chart.has_data(self.history))
            .map(|chart| ChartReadings {
                kind: chart.kind,
                label: chart.kind.label(),
                series: &chart.series,
                history: self.history,
            })
    }

    /// Count displayed charts with at least one recorded curve.
    pub(crate) fn len(&self) -> usize {
        self.iter().count()
    }
}

impl ChartReadings<'_> {
    /// Read each curve's own last epoch, step and value regardless of legend visibility or plot
    /// sampling.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Reading<'_>> {
        self.series.iter().filter_map(|series| {
            let index = series.catalog_index;
            let curve = &self.history.curves[index];
            let point = curve.buckets.back()?.last;
            Some(Reading {
                index,
                series: &curve.name,
                epoch: point.epoch,
                step: point.step,
                value: point.value,
            })
        })
    }
}

impl<'a> ChartControls<'a> {
    /// Project menus and readings for a page, comparing record order within each continuous
    /// segment.
    pub(super) fn new(component: &'a Component, page: &ChartPage) -> Self {
        let histories = component.sources();
        let run = (!component.awaiting_admission).then_some(&histories.run);
        let selected = run.is_some() && histories.selected_output();
        let current = run.and_then(|run| run.selected_source());
        let output = run.is_some() && histories.selection().is_some();
        let source_label = if selected {
            "Selected output".into()
        } else {
            current.map_or_else(|| "No recorded source".into(), Component::source_label)
        };
        let sources_open = component.selector == Some(Selector::Sources);
        let charts_open = component.selector == Some(Selector::Charts);
        let paging = page.pages > 1 && run.is_some_and(|run| run.sequence.is_some());
        let available = run.map_or(&[][..], |run| run.sources());
        let sources = if sources_open {
            available
                .iter()
                .map(|value| SourceChoice {
                    id: format!(
                        "train.metrics.source.{:?}.{}.{:?}",
                        value.scope, value.modelid, value.weights
                    ),
                    value,
                    label: Component::source_label(value),
                    selected: !selected && current == Some(value),
                })
                .collect()
        } else {
            Vec::new()
        };
        let groups = Group::ALL.map(|group| GroupChoice {
            group,
            label: group.label(),
            active: group == component.group,
        });
        // Native sequence is ordered within a continuous segment only.
        let latest = if current.is_some() && !selected {
            histories
                .run
                .history()
                .curves
                .iter()
                .filter_map(|curve| Some((curve.run_segment?, curve.buckets.back()?.last)))
                .max_by_key(|(segment, point)| (*segment, point.order))
                .map(|(_, point)| ChartPosition {
                    epoch: point.epoch,
                    step: point.step,
                })
        } else {
            None
        };
        let pages = (0..if paging { page.pages } else { 0 })
            .map(|index| PageChoice {
                index,
                number: index + 1,
                active: index == page.index,
            })
            .collect();
        Self {
            selector: component.selector,
            sources_open,
            charts_open,
            display_open: component.selector == Some(Selector::Display),
            saved: run.is_some() && component.saved_selected,
            source_label,
            count: page.selected_count,
            back: component.expanded.is_some(),
            sources,
            empty: available.is_empty() && !output,
            output,
            selected,
            groups,
            available: ChartChoices {
                charts: &component.charts,
                group: Some(component.group),
            },
            all: ChartChoices {
                charts: &component.charts,
                group: None,
            },
            run: run.map_or("", |run| run.id.as_str()),
            latest,
            reset: true,
            epoch: component.epoch,
            log: component.log,
            ignore_outliers: component.ignore_outliers,
            frequency: component.step_frequency,
            limit: u64::MAX,
            paging,
            pages,
            readings: Readings {
                charts: &component.charts,
                history: histories.run.history(),
                page: *page,
            },
        }
    }
}
