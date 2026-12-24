use std::collections::VecDeque;
pub(super) const BUCKETS: usize = 128;
#[derive(Clone, Copy, Debug)]
pub(super) struct Point {
    pub(super) step: i64,
    pub(super) epoch: f64,
    pub(super) value: f64,
    pub(super) order: u64,
    pub(super) log_run: u64,
}
#[derive(Clone, Debug)]
pub(super) struct Bucket {
    pub(super) segment: u64,
    pub(super) first: Point,
    pub(super) min: Point,
    pub(super) max: Point,
    pub(super) last: Point,
}
impl Bucket {
    fn merge(&mut self, other: Self) {
        if other.min.value < self.min.value {
            self.min = other.min;
        }
        if other.max.value > self.max.value {
            self.max = other.max;
        }
        self.last = other.last;
    }
}
pub(super) struct Curve {
    pub(super) name: String,
    recall_cap: Option<u32>,
    pub(super) buckets: VecDeque<Bucket>,
    pub(super) omitted: u64,
    pub(super) missing: bool,
    pub(super) segment: u64,
    external: Option<u64>,
    scratch: VecDeque<Bucket>,
}
impl Curve {
    pub(super) fn new(name: impl Into<String>) -> Self {
        Self {
            name: name.into(),
            recall_cap: None,
            buckets: VecDeque::with_capacity(BUCKETS),
            omitted: 0,
            missing: false,
            segment: 0,
            external: None,
            scratch: VecDeque::with_capacity(BUCKETS),
        }
    }
    pub(super) fn clear(&mut self, name: &str) {
        self.name.clear();
        self.name.push_str(name);
        self.recall_cap = None;
        self.buckets.clear();
        self.scratch.clear();
        self.omitted = 0;
        self.missing = false;
        self.segment = 0;
        self.external = None;
    }
    pub(super) fn push(&mut self, segment: u64, point: Option<Point>) {
        let Some(mut point) = point else {
            self.missing = true;
            return;
        };
        if self.external != Some(segment)
            || self.missing
            || self
                .buckets
                .back()
                .is_some_and(|last| point.step < last.last.step)
        {
            self.segment = self.segment.wrapping_add(1);
        }
        self.external = Some(segment);
        self.missing = false;
        let segment = self.segment;
        // The tail survives every merge. Carry the count of log breaks forward
        // even when a later merge discards the nonpositive sample itself.
        point.log_run = self
            .buckets
            .back()
            .map_or(0, |bucket| bucket.last.log_run)
            .wrapping_add(u64::from(point.value <= 0.0));
        // At capacity merge adjacent same-segment buckets, preserving their exact
        // extrema and endpoints. Never bridge an attempt, drop or unavailable gap.
        if self.buckets.len() == BUCKETS {
            self.scratch.clear();
            while let Some(mut bucket) = self.buckets.pop_front() {
                if self
                    .buckets
                    .front()
                    .is_some_and(|next| next.segment == bucket.segment)
                {
                    bucket.merge(self.buckets.pop_front().unwrap());
                }
                self.scratch.push_back(bucket);
            }
            std::mem::swap(&mut self.buckets, &mut self.scratch);
            if self.buckets.len() == BUCKETS {
                self.buckets.pop_front();
                self.omitted = self.omitted.saturating_add(1);
            }
        }
        self.buckets.push_back(Bucket {
            segment,
            first: point,
            min: point,
            max: point,
            last: point,
        });
    }
}

use super::catalog::{Metric, Source};
use crate::generated::{
    TrainingMetricSource, TrainingPhase, TrainingRecord, TrainingRecordRole, TrainingRecordScope,
};

/// One source's retained curves and evaluation identity. Run custody lives in SourceHistories.
pub(super) struct History {
    pub(super) curves: Vec<Curve>,
    pub(super) source: Option<TrainingMetricSource>,
    pub(super) omitted: u64,
    last_evaluation: Option<(String, i32, TrainingMetricSource, String, String)>,
}
impl History {
    pub(super) fn new(metrics: &[Metric]) -> Self {
        Self {
            curves: metrics
                .iter()
                .map(|metric| Curve::new(&metric.label))
                .collect(),
            source: None,
            omitted: 0,
            last_evaluation: None,
        }
    }
    pub(super) fn clear(&mut self, metrics: &[Metric]) {
        self.source = None;
        self.clear_curves(metrics, true);
    }
    pub(super) fn bind(&mut self, source: &TrainingMetricSource, metrics: &[Metric]) {
        let same_model = self
            .source
            .as_ref()
            .is_some_and(|prior| prior.scope == source.scope && prior.modelid == source.modelid);
        self.clear_curves(metrics, !same_model);
        self.source = Some(source.clone());
    }
    fn clear_curves(&mut self, metrics: &[Metric], scalars: bool) {
        self.last_evaluation = None;
        for (curve, metric) in self.curves.iter_mut().zip(metrics) {
            if scalars || matches!(metric.source, Source::Evaluation { .. }) {
                curve.clear(&metric.label);
            }
        }
        self.omitted = self
            .curves
            .iter()
            .fold(0_u64, |total, curve| total.saturating_add(curve.omitted));
    }
    fn evaluation_identity(&mut self, record: &TrainingRecord) -> bool {
        let progress = &record.progress;
        let Some(artifact) = &progress.artifact else {
            return false;
        };
        let source = record.metric_source();
        if record.role != TrainingRecordRole::Epoch
            || progress.val.is_none()
            || artifact.weights != source.weights
            || self.source.as_ref() != Some(&source)
        {
            return false;
        }
        if self.last_evaluation.as_ref().is_some_and(
            |(attempt, epoch, prior_source, path, digest)| {
                *attempt == record.attemptid
                    && *epoch == progress.epoch
                    && *prior_source == source
                    && *path == artifact.path
                    && *digest == artifact.sha256
            },
        ) {
            return false;
        }
        self.last_evaluation = Some((
            record.attemptid.clone(),
            progress.epoch,
            source,
            artifact.path.clone(),
            artifact.sha256.clone(),
        ));
        true
    }
    pub(super) fn begin_attempt(&mut self) {
        self.last_evaluation = None;
    }
    pub(super) fn matches_scalars(&self, record: &TrainingRecord) -> bool {
        let observed = record.metric_source();
        self.source.as_ref().is_some_and(|source| {
            source.scope == TrainingRecordScope::Model
                && source.scope == observed.scope
                && source.modelid == observed.modelid
        })
    }
    pub(super) fn matches_evaluation(&self, record: &TrainingRecord) -> bool {
        self.source.as_ref() == Some(&record.metric_source())
    }
    // A retained scheduled record keeps its original sequence. Only the run owner
    // admits records and advances continuity; replay here touches evaluation alone.
    pub(super) fn ingest_observation(
        &mut self,
        record: &TrainingRecord,
        segment: u64,
        metrics: &[Metric],
    ) -> u16 {
        let evaluation = self.evaluation_identity(record);
        if !evaluation {
            return 0;
        }
        self.plot(record, segment, evaluation, false, metrics)
    }
    pub(super) fn ingest(
        &mut self,
        record: &TrainingRecord,
        segment: u64,
        metrics: &[Metric],
    ) -> u16 {
        let progress = &record.progress;
        let evaluation = self.evaluation_identity(record);
        let scalars = self.matches_scalars(record)
            && matches!(
                record.role,
                TrainingRecordRole::Live | TrainingRecordRole::Epoch
            )
            && matches!(
                progress.phase,
                TrainingPhase::Train | TrainingPhase::EpochComplete
            );
        if !evaluation && !scalars {
            return 0;
        }
        self.plot(record, segment, evaluation, scalars, metrics)
    }

    fn plot(
        &mut self,
        record: &TrainingRecord,
        segment: u64,
        evaluation: bool,
        scalars: bool,
        metrics: &[Metric],
    ) -> u16 {
        let mut changed = 0;
        let progress = &record.progress;
        for (metric, curve) in metrics.iter().zip(&mut self.curves) {
            let (value, is_evaluation) = match metric.source {
                Source::Scalar(field) => {
                    if !scalars {
                        continue;
                    }
                    (progress.scalars.value(field), false)
                }
                Source::Evaluation { kind, field } => {
                    if !evaluation {
                        continue;
                    }
                    let summary = progress.val.as_ref().and_then(|v| match kind {
                        crate::generated::EvaluationMetricKind::Box => Some(&v.bbox),
                        crate::generated::EvaluationMetricKind::Mask => v.mask.as_ref(),
                        crate::generated::EvaluationMetricKind::Keypoint => v.keypoint.as_ref(),
                    });
                    let value = summary.filter(|s| s.available).and_then(|s| s.value(field));
                    if let crate::generated::MetricSummaryField::AverageRecall(index) = field
                        && value.is_some_and(f64::is_finite)
                        && let Some(&cap) = summary.and_then(|s| s.detectionlimits.get(index))
                        && curve.recall_cap != Some(cap)
                    {
                        // A different detection limit starts a new measurement
                        // segment. Sampling retains its first actual observation.
                        curve.external = None;
                        curve.recall_cap = Some(cap);
                        curve.name = format!("{}@{cap}", metric.label);
                    }
                    (value, true)
                }
            };
            let value = value.filter(|v| v.is_finite()).map(|value| {
                if matches!(
                    metric.source,
                    Source::Scalar(
                        crate::generated::TrainingScalarsField::GpuMemoryUsedBytes
                            | crate::generated::TrainingScalarsField::GpuMemoryTotalBytes
                    )
                ) {
                    value / (1024.0 * 1024.0 * 1024.0)
                } else {
                    value
                }
            });
            let fraction = if is_evaluation || record.role == TrainingRecordRole::Epoch {
                1.0
            } else if progress.totalbatches > 0 {
                (progress.completedbatches as f64 / progress.totalbatches as f64).clamp(0.0, 1.0)
            } else {
                0.0
            };
            if value.is_some() {
                changed |= 1 << metric.chart as usize;
            }
            let omitted = curve.omitted;
            curve.push(
                segment,
                value.map(|value| Point {
                    step: progress.globaloptimizerstep,
                    epoch: progress.epoch as f64 + fraction,
                    value,
                    order: record.sequence,
                    log_run: 0,
                }),
            );
            if curve.omitted != omitted {
                self.omitted = self.omitted.saturating_add(curve.omitted - omitted);
            }
        }
        changed
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::EvaluatedWeights;
    #[test]
    fn bookkeeping_and_other_models_never_change_the_selected_curves() {
        let metrics = super::super::catalog::catalog();
        let mut component = super::super::tests::histories(&metrics);
        let source = TrainingMetricSource {
            scope: TrainingRecordScope::Model,
            modelid: 1,
            weights: EvaluatedWeights::Ema,
        };
        let catalog = crate::generated::TrainingSourceCatalog {
            defaultsource: Some(source.clone()),
            available: vec![source],
        };
        component.reconcile(&catalog, &metrics);
        let mut record = super::super::tests::record();
        record.sequence = 0;
        record.progress.modelid = 1;
        component.ingest(&record, &metrics);
        let segment = component.history().curves[0].segment;
        record.sequence += 1;
        record.progress.modelid = 2;
        record.progress.scalars.total = Some(99.0);
        component.ingest(&record, &metrics);
        record.sequence += 1;
        record.role = TrainingRecordRole::Epoch;
        record.progress.scope = TrainingRecordScope::SynchronizedSession;
        record.progress.modelid = 0;
        record.progress.val = Some(super::super::tests::evaluation());
        component.ingest(&record, &metrics);
        assert_eq!(component.history().curves[0].buckets.len(), 1);
        let evaluation_curve = metrics
            .iter()
            .position(|m| matches!(m.source, Source::Evaluation { .. }))
            .unwrap();
        assert!(
            component.history().curves[evaluation_curve]
                .buckets
                .is_empty()
        );
        record.sequence += 1;
        record.progress.scope = TrainingRecordScope::Model;
        record.progress.modelid = 1;
        record.progress.artifact.as_mut().unwrap().weights = EvaluatedWeights::Ema;
        record.evaluatedweights = EvaluatedWeights::Ema;
        record.progress.artifact.as_mut().unwrap().modelid = 1;
        record.progress.scalars.total = Some(2.0);
        component.ingest(&record, &metrics);
        let observation = record.clone();
        record.sequence += 1;
        record.progress.scope = TrainingRecordScope::Session;
        record.progress.artifact = None;
        record.progress.val = None;
        record.progress.scalars.total = None;
        component.ingest(&record, &metrics);
        assert!(!component.history().curves[0].missing);
        assert_eq!(component.history().curves[0].segment, segment);
        assert_eq!(component.history().curves[0].buckets.len(), 2);
        assert_eq!(
            component.history().curves[evaluation_curve].buckets.len(),
            1
        );
        record.sequence += 1;
        record.progress.scope = TrainingRecordScope::SelectedOutput;
        record.progress.artifact = observation.progress.artifact.clone();
        record.progress.val = observation.progress.val.clone();
        record.progress.test = observation.progress.val.clone();
        component.ingest(&record, &metrics);
        assert_eq!(
            component.history().curves[evaluation_curve].buckets.len(),
            1
        );
        let sequence = component.sequence;
        component.ingest_observation(&observation, &metrics);
        assert_eq!(component.sequence, sequence);
        assert_eq!(
            component.history().curves[evaluation_curve].buckets.len(),
            1
        );
        let mut coalesced = super::super::tests::histories(&metrics);
        coalesced.reconcile(&catalog, &metrics);
        coalesced.ingest(&record, &metrics);
        coalesced.ingest_observation(&observation, &metrics);
        coalesced.ingest_observation(&observation, &metrics);
        assert_eq!(coalesced.sequence, sequence);
        assert_eq!(
            coalesced.history().curves[evaluation_curve].buckets.len(),
            1
        );
        assert!(coalesced.history().curves[0].buckets.is_empty());
    }
    #[test]
    fn synchronized_ordinary_observation_and_session_epoch_keep_one_model_continuous() {
        let metrics = super::super::catalog::catalog();
        let mut component = super::super::tests::histories(&metrics);
        let mut record = super::super::tests::record();
        record.sequence = 0;
        component.ingest(&record, &metrics);
        let segment = component.history().curves[0].segment;
        record.sequence = 1;
        record.role = TrainingRecordRole::Epoch;
        record.progress.scope = TrainingRecordScope::SynchronizedSession;
        record.progress.val = Some(super::super::tests::evaluation());
        component.ingest(&record, &metrics);
        record.sequence = 2;
        record.progress.scope = TrainingRecordScope::Session;
        record.progress.artifact = None;
        record.progress.val = None;
        record.progress.scalars.total = None;
        component.ingest(&record, &metrics);
        record.sequence = 3;
        record.role = TrainingRecordRole::Live;
        record.progress.scope = TrainingRecordScope::Model;
        record.progress.scalars.total = Some(2.0);
        component.ingest(&record, &metrics);
        assert_eq!(component.history().curves[0].buckets.len(), 2);
        assert_eq!(component.history().curves[0].segment, segment);
        assert!(!component.history().curves[0].missing);
    }
    #[test]
    fn observed_sequences_and_cumulative_drops_survive_display_coalescing() {
        let metrics = super::super::catalog::catalog();
        let mut component = super::super::tests::histories(&metrics);
        let mut record = super::super::tests::record();
        record.sequence = 0;
        component.ingest(&record, &metrics);
        assert_eq!(component.history().curves[0].buckets.len(), 1);
        let first = component.history().curves[0].segment;
        record.sequence = 1;
        record.progress.elapsedseconds = 1.5;
        component.ingest(&record, &metrics);
        assert_eq!(component.sequence, Some(1));
        record.sequence = 2;
        record.role = TrainingRecordRole::Epoch;
        component.ingest(&record, &metrics);
        assert_eq!(component.history().curves[0].segment, first);
        component.ingest(&record, &metrics);
        assert_eq!(component.history().curves[0].buckets.len(), 3);
        record.sequence = 3;
        record.droppedbefore = 1;
        component.ingest(&record, &metrics);
        let dropped = component.history().curves[0].segment;
        assert_ne!(first, dropped);
        record.sequence = 4;
        component.ingest(&record, &metrics);
        assert_eq!(component.history().curves[0].segment, dropped);
        record.sequence = 5;
        record.droppedbefore = 2;
        component.ingest(&record, &metrics);
        assert_eq!(component.history().curves[0].segment, dropped + 1);
        record.attemptid = "next".into();
        record.sequence = 0;
        record.droppedbefore = 0;
        component.ingest(&record, &metrics);
        assert_eq!(component.sequence, Some(0));
        assert_eq!(component.dropped, 0);
    }

    #[test]
    fn delivered_values_resume_pending_holes_without_a_time_throttle() {
        let metrics = super::super::catalog::catalog();
        let mut component = super::super::tests::histories(&metrics);
        let mut record = super::super::tests::record();
        record.sequence = 0;
        component.ingest(&record, &metrics);
        let first = component.history().curves[0].segment;
        record.sequence = 2;
        record.progress.elapsedseconds = 1.2;
        record.progress.scalars.total = None;
        component.ingest(&record, &metrics);
        assert!(component.history().curves[0].missing);
        assert_eq!(component.history().curves[0].buckets.len(), 1);
        record.sequence = 3;
        record.progress.elapsedseconds = 1.4;
        record.progress.scalars.total = Some(3.0);
        component.ingest(&record, &metrics);
        assert_eq!(component.history().curves[0].buckets.len(), 2);
        assert_eq!(component.history().curves[0].buckets[0].last.value, 1.0);
        assert!(!component.history().curves[0].missing);
        assert_ne!(component.history().curves[0].segment, first);
        record.sequence = 4;
        record.progress.elapsedseconds = 2.0;
        component.ingest(&record, &metrics);
        assert_ne!(component.history().curves[0].segment, first);
        let resumed = component.history().curves[0].segment;
        record.sequence = 5;
        record.progress.elapsedseconds = 3.0;
        component.ingest(&record, &metrics);
        assert_eq!(component.history().curves[0].segment, resumed);
        record.sequence = 6;
        record.progress.scalars.total = None;
        component.ingest(&record, &metrics);
        assert!(component.history().curves[0].missing);
        assert_eq!(component.history().curves[0].buckets.len(), 4);
        assert_eq!(
            component.history().curves[0]
                .buckets
                .back()
                .unwrap()
                .last
                .value,
            3.0
        );
    }

    #[test]
    fn missing_and_drop_boundaries_break_once_without_sequence_holes() {
        let metrics = super::super::catalog::catalog();
        let mut component = super::super::tests::histories(&metrics);
        let mut sample = super::super::tests::record();
        sample.sequence = 0;
        component.ingest(&sample, &metrics);
        for drop in [false, true] {
            let segment = component.history().curves[0].segment;
            sample.sequence += 1;
            sample.progress.elapsedseconds += 0.2;
            if drop {
                sample.droppedbefore += 1;
            } else {
                sample.progress.scalars.total = None;
            }
            component.ingest(&sample, &metrics);
            sample.sequence += 1;
            sample.progress.elapsedseconds += 0.2;
            sample.progress.scalars.total = Some(2.0);
            component.ingest(&sample, &metrics);
            assert_eq!(component.history().curves[0].segment, segment + 1);
            sample.sequence += 1;
            sample.role = TrainingRecordRole::Epoch;
            component.ingest(&sample, &metrics);
            assert_eq!(component.history().curves[0].segment, segment + 1);
            sample.sequence += 1;
            component.ingest(&sample, &metrics);
            assert_eq!(component.history().curves[0].segment, segment + 1);
            sample.role = TrainingRecordRole::Live;
        }
    }

    #[test]
    fn missing_values_form_gaps_and_disconnected_capacity_is_bounded() {
        let mut curve = Curve::new("loss");
        let point = Point {
            step: 1,
            epoch: 1.0,
            value: 2.0,
            order: 1,
            log_run: 0,
        };
        curve.push(1, Some(point));
        curve.push(1, None);
        curve.push(1, Some(point));
        assert_ne!(
            curve.buckets.front().unwrap().segment,
            curve.buckets.back().unwrap().segment
        );
        for segment in 2..1024 {
            curve.push(segment, Some(point));
        }
        assert_eq!(curve.buckets.len(), BUCKETS);
        assert!(curve.omitted > 0);
    }
    #[test]
    fn bounded_summaries_preserve_extrema_and_never_merge_attempts() {
        let mut curve = Curve::new("loss");
        for order in 0..4096 {
            curve.push(
                7,
                Some(Point {
                    step: order as i64,
                    epoch: 0.0,
                    value: if order == 100 { -99.0 } else { order as f64 },
                    order,
                    log_run: 0,
                }),
            );
        }
        assert!(curve.buckets.len() <= BUCKETS);
        assert_eq!(
            curve
                .buckets
                .iter()
                .map(|b| b.min.value)
                .fold(f64::INFINITY, f64::min),
            -99.0
        );
        curve.push(
            8,
            Some(Point {
                step: 0,
                epoch: 0.0,
                value: 12.0,
                order: 0,
                log_run: 0,
            }),
        );
        assert_ne!(
            curve.buckets.back().unwrap().segment,
            curve.buckets.front().unwrap().segment
        );
        for gap in [0.0, -1.0] {
            curve.clear("loss");
            for order in 1..=193 {
                let value = match order {
                    1 => -2.0,
                    2 => 3.0,
                    3 => gap,
                    4 => 2.0,
                    _ => 1.0,
                };
                curve.push(
                    7,
                    Some(Point {
                        step: order as i64,
                        epoch: 0.0,
                        value,
                        order,
                        log_run: 0,
                    }),
                );
            }
            let first = &curve.buckets[0];
            assert_eq!(
                (first.min.order, first.max.order, first.last.order),
                (1, 2, 4)
            );
            assert_eq!((first.max.log_run, first.last.log_run), (1, 2));
            let tail = &curve.buckets.back().unwrap().last;
            assert_eq!((tail.order, tail.log_run), (193, 2));
            assert!(curve.buckets.len() <= BUCKETS);
        }
    }
}
