use std::collections::VecDeque;
/// Maximum number of retained summaries per curve before compaction.
pub(super) const BUCKETS: usize = 128;
/// Records a metric sample with coordinates and continuity information.
#[derive(Clone, Copy, Debug)]
pub(super) struct Point {
    /// Global optimizer step reported for the sample.
    pub(super) step: i64,
    /// Epoch index plus completed fraction, reaching the boundary for evaluation.
    pub(super) epoch: f64,
    /// Finite measurement in the chart's display units.
    pub(super) value: f64,
    /// Native record sequence within the current attempt.
    pub(super) order: u64,
    /// Cumulative nonpositive samples used to preserve breaks on a logarithmic axis.
    pub(super) log_run: u64,
}
/// Summarizes adjacent measurements without losing endpoints or extrema.
#[derive(Clone, Debug)]
pub(super) struct Bucket {
    /// Curve continuity identifier shared by all samples in the summary.
    pub(super) segment: u64,
    /// Earliest observation covered by the bucket.
    pub(super) first: Point,
    /// Observation with the smallest measured value.
    pub(super) min: Point,
    /// Observation with the largest measured value.
    pub(super) max: Point,
    /// Most recent observation covered by the bucket.
    pub(super) last: Point,
}
impl Bucket {
    /// Combine an adjacent bucket from the same segment, keeping exact extrema and outer endpoints.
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
/// Stores a bounded visual summary for one training or evaluation series.
pub(super) struct Curve {
    /// Legend text including the detection limit for measured recall.
    pub(super) name: String,
    /// Current recall limit whose changes begin a new segment.
    recall_cap: Option<u32>,
    /// Whether consecutive completed epochs determine continuity for this curve.
    pub(super) evaluation: bool,
    /// Chronological summaries separated at measurement gaps.
    pub(super) buckets: VecDeque<Bucket>,
    /// Number of older disconnected buckets discarded when merging could free no space.
    pub(super) omitted: u64,
    /// Whether a missing value must break the next stroke.
    pub(super) missing: bool,
    /// Local continuity number for the current span of measurements.
    pub(super) segment: u64,
    /// Run segment of the last sample, distinguishing attempts whose record sequences restart.
    pub(super) run_segment: Option<u64>,
    /// Reusable queue for compacting adjacent summaries at capacity.
    scratch: VecDeque<Bucket>,
}
impl Curve {
    /// Allocate an empty named curve with both queues sized for the bucket limit.
    pub(super) fn new(name: impl Into<String>) -> Self {
        Self {
            name: name.into(),
            recall_cap: None,
            evaluation: false,
            buckets: VecDeque::with_capacity(BUCKETS),
            omitted: 0,
            missing: false,
            segment: 0,
            run_segment: None,
            scratch: VecDeque::with_capacity(BUCKETS),
        }
    }
    /// Restore the catalog name and discard samples while retaining queue capacity.
    pub(super) fn clear(&mut self, name: &str) {
        self.name.clear();
        self.name.push_str(name);
        self.recall_cap = None;
        self.buckets.clear();
        self.scratch.clear();
        self.omitted = 0;
        self.missing = false;
        self.segment = 0;
        self.run_segment = None;
    }
    /// Record gaps or append a sample, merging only within segments and retaining logarithmic
    /// breaks across compaction.
    pub(super) fn push(&mut self, segment: u64, point: Option<Point>) {
        let Some(mut point) = point else {
            self.missing = true;
            return;
        };
        // Sparse validation has its own cadence. A dropped live sample or a
        // resumed attempt can occur between two consecutive completed epochs.
        let continuous = if self.evaluation {
            self.run_segment.is_some()
                && self
                    .buckets
                    .back()
                    .is_some_and(|last| point.epoch == last.last.epoch + 1.0)
        } else {
            self.run_segment == Some(segment)
        };
        if !continuous
            || self.missing
            || self
                .buckets
                .back()
                .is_some_and(|last| point.step < last.last.step)
        {
            self.segment = self.segment.wrapping_add(1);
        }
        self.run_segment = Some(segment);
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
        // extrema and endpoints. Never merge across a measurement gap.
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

/// One source's retained curves and evaluation identity. Run custody lives in RunHistory.
pub(super) struct History {
    /// One bounded series per metric in catalog order.
    pub(super) curves: Vec<Curve>,
    /// Bound metric stream, absent while the history slot is unused.
    pub(super) source: Option<TrainingMetricSource>,
    /// Saturating total of discarded summaries across the bound curves.
    pub(super) omitted: u64,
    /// Attempt, epoch, source and artifact identity used to reject repeated validation.
    last_evaluation: Option<(String, i32, TrainingMetricSource, String, String)>,
}
impl History {
    /// Reserve one curve for each metric without binding a source.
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
    /// Release the stream identity and reset all curves for reuse.
    pub(super) fn clear(&mut self, metrics: &[Metric]) {
        self.source = None;
        self.clear_curves(metrics, true);
    }
    /// Reassign the stream, keeping scalar samples only for the same scope and model.
    pub(super) fn bind(&mut self, source: &TrainingMetricSource, metrics: &[Metric]) {
        let same_model = self
            .source
            .as_ref()
            .is_some_and(|prior| prior.scope == source.scope && prior.modelid == source.modelid);
        self.clear_curves(metrics, !same_model);
        self.source = Some(source.clone());
    }
    /// Reset evaluation state and optionally scalar curves, recounting retained omissions.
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
    /// Require validation data and matching artifact weights, skipping consecutive repeats of the
    /// same attempt, epoch, source, path and digest.
    fn evaluation_identity(
        &mut self,
        record: &TrainingRecord,
        source: &TrainingMetricSource,
    ) -> bool {
        let progress = &record.progress;
        let Some(artifact) = &progress.artifact else {
            return false;
        };
        if record.role != TrainingRecordRole::Epoch
            || progress.val.is_none()
            || artifact.weights != source.weights
        {
            return false;
        }
        if self.last_evaluation.as_ref().is_some_and(
            |(attempt, epoch, prior_source, path, digest)| {
                *attempt == record.attemptid
                    && *epoch == progress.epoch
                    && prior_source == source
                    && *path == artifact.path
                    && *digest == artifact.sha256
            },
        ) {
            return false;
        }
        self.last_evaluation = Some((
            record.attemptid.clone(),
            progress.epoch,
            source.clone(),
            artifact.path.clone(),
            artifact.sha256.clone(),
        ));
        true
    }
    /// Allow the incoming attempt to report a fresh evaluation.
    pub(super) fn begin_attempt(&mut self) {
        self.last_evaluation = None;
    }
    /// Match replay to its exact evaluation source and share eligible live scalars across weights
    /// of the same model.
    pub(super) fn ingest(
        &mut self,
        record: &TrainingRecord,
        observed: &TrainingMetricSource,
        replay: bool,
        segment: u64,
        metrics: &[Metric],
    ) -> Option<u16> {
        let source = self.source.as_ref()?;
        let exact = source == observed;
        let scalars = !replay
            && source.scope == TrainingRecordScope::Model
            && source.scope == observed.scope
            && source.modelid == observed.modelid
            && matches!(
                record.role,
                TrainingRecordRole::Live | TrainingRecordRole::Epoch
            )
            && matches!(
                record.progress.phase,
                TrainingPhase::Train | TrainingPhase::EpochComplete
            );
        if !exact && !scalars {
            return None;
        }
        let evaluation = exact && self.evaluation_identity(record, observed);
        Some(if evaluation || scalars {
            self.plot(record, segment, evaluation, scalars, metrics)
        } else {
            0
        })
    }

    /// Project finite measurements, converting GPU bytes to GiB and starting new recall segments
    /// when limits change.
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
                        curve.run_segment = None;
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
                changed |= metric.chart.bit();
            }
            let omitted = curve.omitted;
            curve.evaluation = is_evaluation;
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
        component.run.reconcile(&catalog, &metrics);
        let mut record = super::super::tests::record();
        record.sequence = 0;
        record.progress.modelid = 1;
        component.ingest(&record, &metrics);
        let segment = component.run.history().curves[0].segment;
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
        assert_eq!(component.run.history().curves[0].buckets.len(), 1);
        let evaluation_curve = metrics
            .iter()
            .position(|m| matches!(m.source, Source::Evaluation { .. }))
            .unwrap();
        assert!(
            component.run.history().curves[evaluation_curve]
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
        assert!(!component.run.history().curves[0].missing);
        assert_eq!(component.run.history().curves[0].segment, segment);
        assert_eq!(component.run.history().curves[0].buckets.len(), 2);
        assert_eq!(
            component.run.history().curves[evaluation_curve]
                .buckets
                .len(),
            1
        );
        record.sequence += 1;
        record.progress.scope = TrainingRecordScope::SelectedOutput;
        record.progress.artifact = observation.progress.artifact.clone();
        record.progress.val = observation.progress.val.clone();
        record.progress.test = observation.progress.val.clone();
        component.ingest(&record, &metrics);
        assert_eq!(
            component.run.history().curves[evaluation_curve]
                .buckets
                .len(),
            1
        );
        let sequence = component.run.sequence;
        component.ingest_observation(&observation, &metrics);
        assert_eq!(component.run.sequence, sequence);
        assert_eq!(
            component.run.history().curves[evaluation_curve]
                .buckets
                .len(),
            1
        );
        let mut coalesced = super::super::tests::histories(&metrics);
        coalesced.run.reconcile(&catalog, &metrics);
        coalesced.ingest(&record, &metrics);
        coalesced.ingest_observation(&observation, &metrics);
        coalesced.ingest_observation(&observation, &metrics);
        assert_eq!(coalesced.run.sequence, sequence);
        assert_eq!(
            coalesced.run.history().curves[evaluation_curve]
                .buckets
                .len(),
            1
        );
        assert!(coalesced.run.history().curves[0].buckets.is_empty());
    }
    #[test]
    fn synchronized_ordinary_observation_and_session_epoch_keep_one_model_continuous() {
        let metrics = super::super::catalog::catalog();
        let mut component = super::super::tests::histories(&metrics);
        let mut record = super::super::tests::record();
        record.sequence = 0;
        component.ingest(&record, &metrics);
        let segment = component.run.history().curves[0].segment;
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
        assert_eq!(component.run.history().curves[0].buckets.len(), 2);
        assert_eq!(component.run.history().curves[0].segment, segment);
        assert!(!component.run.history().curves[0].missing);
    }
    #[test]
    fn observed_sequences_and_cumulative_drops_survive_display_coalescing() {
        let metrics = super::super::catalog::catalog();
        let mut component = super::super::tests::histories(&metrics);
        let mut record = super::super::tests::record();
        record.sequence = 0;
        component.ingest(&record, &metrics);
        assert_eq!(component.run.history().curves[0].buckets.len(), 1);
        let first = component.run.history().curves[0].segment;
        record.sequence = 1;
        record.progress.elapsedseconds = 1.5;
        component.ingest(&record, &metrics);
        assert_eq!(component.run.sequence, Some(1));
        record.sequence = 2;
        record.role = TrainingRecordRole::Epoch;
        component.ingest(&record, &metrics);
        assert_eq!(component.run.history().curves[0].segment, first);
        component.ingest(&record, &metrics);
        assert_eq!(component.run.history().curves[0].buckets.len(), 3);
        record.sequence = 3;
        record.droppedbefore = 1;
        component.ingest(&record, &metrics);
        let dropped = component.run.history().curves[0].segment;
        assert_ne!(first, dropped);
        record.sequence = 4;
        component.ingest(&record, &metrics);
        assert_eq!(component.run.history().curves[0].segment, dropped);
        record.sequence = 5;
        record.droppedbefore = 2;
        component.ingest(&record, &metrics);
        assert_eq!(component.run.history().curves[0].segment, dropped + 1);
        record.attemptid = "next".into();
        record.sequence = 0;
        record.droppedbefore = 0;
        component.ingest(&record, &metrics);
        assert_eq!(component.run.sequence, Some(0));
        assert_eq!(component.run.dropped, 0);
    }

    #[test]
    fn delivered_values_resume_pending_holes_without_a_time_throttle() {
        let metrics = super::super::catalog::catalog();
        let mut component = super::super::tests::histories(&metrics);
        let mut record = super::super::tests::record();
        record.sequence = 0;
        component.ingest(&record, &metrics);
        let first = component.run.history().curves[0].segment;
        record.sequence = 2;
        record.progress.elapsedseconds = 1.2;
        record.progress.scalars.total = None;
        component.ingest(&record, &metrics);
        assert!(component.run.history().curves[0].missing);
        assert_eq!(component.run.history().curves[0].buckets.len(), 1);
        record.sequence = 3;
        record.progress.elapsedseconds = 1.4;
        record.progress.scalars.total = Some(3.0);
        component.ingest(&record, &metrics);
        assert_eq!(component.run.history().curves[0].buckets.len(), 2);
        assert_eq!(component.run.history().curves[0].buckets[0].last.value, 1.0);
        assert!(!component.run.history().curves[0].missing);
        assert_ne!(component.run.history().curves[0].segment, first);
        record.sequence = 4;
        record.progress.elapsedseconds = 2.0;
        component.ingest(&record, &metrics);
        assert_ne!(component.run.history().curves[0].segment, first);
        let resumed = component.run.history().curves[0].segment;
        record.sequence = 5;
        record.progress.elapsedseconds = 3.0;
        component.ingest(&record, &metrics);
        assert_eq!(component.run.history().curves[0].segment, resumed);
        record.sequence = 6;
        record.progress.scalars.total = None;
        component.ingest(&record, &metrics);
        assert!(component.run.history().curves[0].missing);
        assert_eq!(component.run.history().curves[0].buckets.len(), 4);
        assert_eq!(
            component.run.history().curves[0]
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
            let segment = component.run.history().curves[0].segment;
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
            assert_eq!(component.run.history().curves[0].segment, segment + 1);
            sample.sequence += 1;
            sample.role = TrainingRecordRole::Epoch;
            component.ingest(&sample, &metrics);
            assert_eq!(component.run.history().curves[0].segment, segment + 1);
            sample.sequence += 1;
            component.ingest(&sample, &metrics);
            assert_eq!(component.run.history().curves[0].segment, segment + 1);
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
