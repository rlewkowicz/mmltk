//! Read-only menu projection. Plot lifetimes and history stay with the component.
use super::{Chart, ChartPage, Component, Group, Selector};
use crate::generated::{FeatureId, TrainingMetricSource};

pub(crate) struct ChartControls<'a> {
    pub(crate) selector: Option<Selector>,
    pub(crate) sources_open: bool,
    pub(crate) charts_open: bool,
    pub(crate) display_open: bool,
    pub(crate) saved: bool,
    pub(crate) source_label: String,
    pub(crate) count: usize,
    pub(crate) back: bool,
    pub(crate) sources: Vec<SourceChoice<'a>>,
    pub(crate) empty: bool,
    pub(crate) output: bool,
    pub(crate) selected: bool,
    pub(crate) groups: [GroupChoice; Group::ALL.len()],
    pub(crate) available: ChartChoices<'a>,
    pub(crate) all: ChartChoices<'a>,
    pub(crate) run: &'a str,
    pub(crate) latest: Option<ChartPosition>,
    pub(crate) reset: bool,
    pub(crate) epoch: bool,
    pub(crate) log: bool,
    pub(crate) ignore_outliers: bool,
    pub(crate) frequency: u64,
    pub(crate) limit: u64,
    pub(crate) paging: bool,
    pub(crate) pages: Vec<PageChoice>,
    pub(crate) readings: Readings<'a>,
}

impl crate::studio::Page for crate::generated::TrainingSelection {
    const FEATURE: FeatureId = FeatureId::Train;
}

impl crate::studio::Page for ChartControls<'_> {
    const FEATURE: FeatureId = FeatureId::Train;
}

pub(crate) struct SourceChoice<'a> {
    pub(crate) id: String,
    pub(crate) value: &'a TrainingMetricSource,
    pub(crate) label: String,
    pub(crate) selected: bool,
}
pub(crate) struct GroupChoice {
    pub(crate) group: Group,
    pub(crate) label: &'static str,
    pub(crate) active: bool,
}
pub(crate) struct ChartPosition {
    pub(crate) epoch: f64,
    pub(crate) step: i64,
}

pub(crate) struct ChartChoices<'a> {
    charts: &'a [super::chart::RetainedChart],
    group: Option<Group>,
}

impl ChartChoices<'_> {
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

pub(crate) struct ChartChoice {
    pub(crate) kind: Chart,
    pub(crate) label: &'static str,
    pub(crate) visible: bool,
}
pub(crate) struct PageChoice {
    pub(crate) index: usize,
    pub(crate) number: usize,
    pub(crate) active: bool,
}

pub(crate) struct Readings<'a> {
    charts: &'a [super::chart::RetainedChart],
    history: &'a super::history::History,
    page: ChartPage,
}

pub(crate) struct Reading<'a> {
    pub(crate) index: usize,
    pub(crate) chart: &'static str,
    pub(crate) series: &'a str,
    pub(crate) epoch: f64,
    pub(crate) step: i64,
    pub(crate) value: f64,
}

impl Readings<'_> {
    // Use only the last recorded point for each displayed series. Its epoch
    // and step belong to that series, even when evaluation runs sparsely.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Reading<'_>> {
        self.charts
            .iter()
            .filter(|chart| self.page.contains(chart.kind))
            .flat_map(move |chart| {
                chart.series.iter().filter_map(move |series| {
                    let index = series.catalog_index;
                    let curve = &self.history.curves[index];
                    let point = curve.buckets.back()?.last;
                    Some(Reading {
                        index,
                        chart: chart.kind.label(),
                        series: &curve.name,
                        epoch: point.epoch,
                        step: point.step,
                        value: point.value,
                    })
                })
            })
    }

    pub(crate) fn is_empty(&self) -> bool {
        self.iter().next().is_none()
    }
}

impl<'a> ChartControls<'a> {
    pub(super) fn new(component: &'a Component, page: &ChartPage) -> Self {
        let histories = component.sources();
        let selected = histories.selected_output();
        let current = histories.selected_source();
        let output = histories.selection().is_some();
        let source_label = if selected {
            "Selected output".into()
        } else {
            current.map_or_else(|| "No recorded source".into(), Component::source_label)
        };
        let sources_open = component.selector == Some(Selector::Sources);
        let charts_open = component.selector == Some(Selector::Charts);
        let paging = page.pages > 1 && histories.sequence.is_some();
        let sources = if sources_open {
            histories
                .sources()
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
        // Compare the last samples by native sequence, independent of which
        // plots are enabled. Selected output is an artifact, not a curve.
        let latest = if current.is_some() && !selected {
            histories
                .history()
                .curves
                .iter()
                .filter_map(|curve| curve.buckets.back().map(|bucket| bucket.last))
                .max_by_key(|point| point.order)
                .map(|point| ChartPosition {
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
            saved: component.saved_selected,
            source_label,
            count: page.selected_count,
            back: component.expanded.is_some(),
            sources,
            empty: histories.sources().is_empty() && !output,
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
            run: &histories.run,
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
                history: component.history(),
                page: *page,
            },
        }
    }
}
