use crate::fluent_theme::Element;
use crate::generated::{EvaluationMetricKind, MetricSummary, MetricSummaryField};
use crate::studio::validation_results;

/// Order precision, area and recall fields for the table, showing one recall slot before results
/// arrive.
fn table_fields(populated: bool) -> impl Iterator<Item = MetricSummaryField> {
    use MetricSummaryField::*;
    let fields = MetricSummary::FIELDS.iter().map(|&(field, _)| field);
    [Ap, Ap50, Ap75]
        .into_iter()
        .chain(fields.clone().filter(|field| matches!(field, AreaAp(_))))
        .chain(
            fields.clone().filter(
                move |field| matches!(field, AverageRecall(index) if populated || *index == 0),
            ),
        )
        .chain(fields.filter(|field| matches!(field, AreaAr(_))))
}

/// Format an available metric to four decimals or a dash, appending the reported recall cap when
/// known.
fn cell_text(summary: Option<&MetricSummary>, field: MetricSummaryField) -> String {
    let value = summary
        .filter(|summary| summary.available)
        .and_then(|summary| summary.value(field))
        .map_or_else(|| "—".to_owned(), |value| format!("{value:.4}"));
    if let MetricSummaryField::AverageRecall(index) = field
        && let Some(cap) = summary.and_then(|summary| summary.detectionlimits.get(index))
    {
        return format!("{value} @ {cap}");
    }
    value
}

/// Describe a table field, listing distinct detection limits across summaries for each recall slot.
fn heading(
    field: MetricSummaryField,
    columns: &[(EvaluationMetricKind, Option<&MetricSummary>)],
) -> String {
    use MetricSummaryField::*;
    let index = match field {
        Ap => return "mAP 50:95".into(),
        Ap50 => return "AP50".into(),
        Ap75 => return "AP75".into(),
        AreaAp(index) | AreaAr(index) => {
            let metric = if matches!(field, AreaAp(_)) {
                "AP"
            } else {
                "AR"
            };
            return match ["small", "medium", "large"].get(index) {
                Some(area) => format!("{metric} {area}"),
                None => format!("{metric} area {index}"),
            };
        }
        AverageRecall(index) => index,
        Available | DetectionLimits(_) | ConfidenceThreshold | Confidence(_) => unreachable!(),
    };
    use std::fmt::Write;
    let cap = |summary: Option<&MetricSummary>| {
        summary.and_then(|s| s.detectionlimits.get(index).copied())
    };
    let mut label = String::new();
    for (i, (_, summary)) in columns.iter().enumerate() {
        if let Some(limit) = cap(*summary)
            && !columns[..i]
                .iter()
                .any(|(_, prior)| cap(*prior) == Some(limit))
        {
            label.push_str(if label.is_empty() { "AR @ " } else { " / " });
            write!(label, "{limit}").unwrap();
        }
    }
    if label.is_empty() {
        "AR by detection cap".into()
    } else {
        label
    }
}
/// Groups evaluation summaries by target for consistent table ordering.
pub(crate) struct MetricColumns<'a>(
    /// Ordered box, mask and keypoint slots with optional measured summaries.
    [(EvaluationMetricKind, Option<&'a MetricSummary>); 3],
);

impl MetricColumns<'_> {
    /// Keep the box column and include mask and keypoint columns when supplied.
    fn visible(&self) -> impl Iterator<Item = (EvaluationMetricKind, Option<&MetricSummary>)> {
        self.0
            .iter()
            .copied()
            .filter(|(kind, summary)| *kind == EvaluationMetricKind::Box || summary.is_some())
    }

    /// Yield evaluation targets in visible column order.
    pub(crate) fn iter(&self) -> impl Iterator<Item = EvaluationMetricKind> {
        self.visible().map(|(kind, _)| kind)
    }
}

/// Pairs a validation summary table with its deployment description.
pub(crate) struct ValidationResults<'a> {
    /// Whether native measurements are present for expanding recall rows.
    populated: bool,
    /// Visible evaluation categories and their borrowed metrics.
    pub(crate) columns: MetricColumns<'a>,
    /// Artifact precision and recipe information when results exist.
    pub(crate) provenance: Option<String>,
}

impl crate::studio::Page for ValidationResults<'_> {
    /// Associate the metrics table with Validate.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Validate;
}

/// Describes one summary field across visible evaluation targets.
pub(crate) struct MetricRow<'a> {
    /// Borrowed target summaries used to render this row's cells.
    columns: &'a MetricColumns<'a>,
    /// Native metric field selected for the row.
    pub(crate) field: MetricSummaryField,
    /// Display name including relevant area or detection limits.
    pub(crate) heading: String,
    /// Whether this is the aggregate average precision row.
    pub(crate) highlight: bool,
}

/// Provides a formatted value for one metric and target.
pub(crate) struct MetricCell {
    /// Evaluation category identifying the cell's column.
    pub(crate) kind: EvaluationMetricKind,
    /// Whether this cell represents aggregate keypoint average precision.
    pub(crate) primary: bool,
    /// Four-decimal measurement or placeholder with any applicable detection limit.
    pub(crate) text: String,
}

impl ValidationResults<'_> {
    /// Enumerate rows in table order with aggregate precision emphasized.
    pub(crate) fn iter(&self) -> impl Iterator<Item = MetricRow<'_>> {
        table_fields(self.populated).map(|field| MetricRow {
            columns: &self.columns,
            field,
            heading: heading(field, &self.columns.0),
            highlight: field == MetricSummaryField::Ap,
        })
    }
}

impl MetricRow<'_> {
    /// Yield formatted cells for the row's visible targets.
    pub(crate) fn iter(&self) -> impl Iterator<Item = MetricCell> {
        self.columns.visible().map(|(kind, summary)| MetricCell {
            kind,
            primary: kind == EvaluationMetricKind::Keypoint && self.field == MetricSummaryField::Ap,
            text: cell_text(summary, self.field),
        })
    }
}

/// Render read-only metrics and provenance, retaining a box column before results arrive.
pub fn view<'a, Message: 'a>(model: &crate::view_model::ApplicationModel) -> Element<'a, Message> {
    use EvaluationMetricKind::{Box, Keypoint, Mask};
    let result = model
        .workflow
        .validation
        .as_ref()
        .filter(|s| s.metrics.is_some());
    let summary = result.and_then(|s| s.metrics.as_ref());
    let data = ValidationResults {
        populated: summary.is_some(),
        columns: MetricColumns([
            (Box, summary.map(|summary| &summary.bbox)),
            (Mask, summary.and_then(|summary| summary.mask.as_ref())),
            (
                Keypoint,
                summary.and_then(|summary| summary.keypoint.as_ref()),
            ),
        ]),
        provenance: result
            .map(|result| crate::view::shared::deployment::provenance(result.deployment.as_ref())),
    };
    validation_results::view(&validation_results::State::default(), &data)
        .map(|never| match never {})
}

#[cfg(test)]
mod tests {
    use super::*;
    use EvaluationMetricKind::{Box, Keypoint, Mask};
    use MetricSummaryField::{Ap, Ap50, Ap75, AreaAp, AreaAr, AverageRecall};
    #[test]
    fn recall_cells_keep_each_native_metric_limit_and_missing_value() {
        let mut boxes = crate::view::metrics::tests::evaluation().bbox;
        boxes.averagerecall[2] = None;
        let mut joints = boxes.clone();
        joints.detectionlimits = [20, 20, 20];
        assert_eq!(cell_text(Some(&boxes), AverageRecall(0)), "0.2000 @ 1");
        assert_eq!(cell_text(Some(&boxes), AverageRecall(1)), "0.4000 @ 10");
        assert_eq!(cell_text(Some(&boxes), AverageRecall(2)), "— @ 300");
        assert_eq!(cell_text(Some(&joints), AverageRecall(0)), "0.2000 @ 20");
        assert_eq!(cell_text(Some(&joints), AverageRecall(2)), "— @ 20");
        assert_eq!(
            heading(
                AverageRecall(1),
                &[(Box, Some(&boxes)), (Keypoint, Some(&joints))]
            ),
            "AR @ 10 / 20"
        );
        assert_eq!(
            heading(
                AverageRecall(2),
                &[(Box, Some(&boxes)), (Mask, Some(&boxes))]
            ),
            "AR @ 300"
        );
        assert_eq!(
            heading(AverageRecall(0), &[(Box, None)]),
            "AR by detection cap"
        );
        boxes.available = false;
        assert_eq!(cell_text(Some(&boxes), AverageRecall(0)), "— @ 1");
        assert_eq!(cell_text(None, AverageRecall(0)), "—");
        assert_eq!(cell_text(Some(&joints), Ap), "0.4200");
    }
    #[test]
    fn unavailable_coco_values_are_missing_and_the_summary_has_twelve_rows() {
        let expected = [
            Ap,
            Ap50,
            Ap75,
            AreaAp(0),
            AreaAp(1),
            AreaAp(2),
            AverageRecall(0),
            AverageRecall(1),
            AverageRecall(2),
            AreaAr(0),
            AreaAr(1),
            AreaAr(2),
        ];
        assert!(table_fields(true).eq(expected));
        let unavailable = table_fields(false).collect::<Vec<_>>();
        assert_eq!(unavailable.len(), 10);
        assert_eq!(
            unavailable
                .iter()
                .filter(|f| matches!(f, AverageRecall(_)))
                .count(),
            1
        );
        assert!(
            unavailable
                .iter()
                .all(|field| cell_text(None, *field) == "—")
        );
        assert_eq!(
            unavailable
                .iter()
                .map(|f| heading(*f, &[]))
                .collect::<Vec<_>>(),
            [
                "mAP 50:95",
                "AP50",
                "AP75",
                "AP small",
                "AP medium",
                "AP large",
                "AR by detection cap",
                "AR small",
                "AR medium",
                "AR large"
            ]
        );
    }
    #[test]
    fn validation_table_presents_each_reported_task_and_its_recall_caps() {
        use iced::advanced::{Layout, layout, widget};
        use iced::{Rectangle, Size};
        #[derive(Default)]
        struct Table {
            text: Vec<String>,
            oks_ap: Option<Rectangle>,
            content_width: Option<f32>,
        }
        impl widget::Operation for Table {
            fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
                visit(self);
            }
            fn text(&mut self, _: Option<&widget::Id>, _: Rectangle, text: &str) {
                self.text.push(text.into());
            }
            fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
                if id == Some(&widget::Id::new("validate.results.oks.ap")) {
                    self.oks_ap = Some(bounds);
                }
            }
            fn scrollable(
                &mut self,
                id: Option<&widget::Id>,
                _: Rectangle,
                content: Rectangle,
                _: iced::Vector,
                _: &mut dyn widget::operation::Scrollable,
            ) {
                if id == Some(&widget::Id::new("validate.results.metrics.scroll")) {
                    self.content_width = Some(content.width);
                }
            }
        }

        let renderer = crate::test_support::widgets::renderer();
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut summary = crate::view::metrics::tests::evaluation();
        let mut masks = summary.bbox.clone();
        masks.detectionlimits = [2, 25, 400];
        masks.averagerecall[1] = None;
        let mut joints = summary.bbox.clone();
        joints.detectionlimits = [20; 3];
        joints.available = false;
        let size = Size::new(900.0, 500.0);
        for (populated, mask, oks) in [
            (false, false, false),
            (true, false, false),
            (true, true, false),
            (true, false, true),
            (true, true, true),
        ] {
            summary.mask = mask.then(|| masks.clone());
            summary.keypoint = oks.then(|| joints.clone());
            model.workflow.validation.as_mut().unwrap().metrics =
                populated.then(|| summary.clone());
            let mut element = view::<()>(&model);
            let mut tree = widget::Tree::new(&element);
            tree.diff(&mut element);
            let node = element.as_widget_mut().layout(
                &mut tree,
                &renderer,
                &layout::Limits::new(size, size),
            );
            let mut table = Table::default();
            element
                .as_widget_mut()
                .operate(&mut tree, Layout::new(&node), &renderer, &mut table);
            let has = |label: &str| table.text.iter().any(|text| text == label);
            assert!(has("Boxes"));
            assert!(has("mAP 50:95"));
            assert_eq!(has("Masks"), mask);
            assert_eq!(has("OKS"), oks);
            assert_eq!(table.oks_ap.is_some(), oks);
            if let Some(cell) = table.oks_ap {
                let columns = if mask { 4.0 } else { 3.0 };
                let content = table.content_width.expect("measured metric table");
                assert!((cell.width - content / columns).abs() < 1.0);
            }
            assert_eq!(has("AR by detection cap"), !populated);
            assert_eq!(has("0.4000 @ 10"), populated);
            assert_eq!(has("— @ 25"), mask);
            assert_eq!(has("— @ 20"), oks);
            if mask && oks {
                assert!(has("AR @ 1 / 2 / 20"));
                assert!(has("AR @ 10 / 25 / 20"));
                assert!(has("AR @ 300 / 400 / 20"));
            }
        }
    }
}
