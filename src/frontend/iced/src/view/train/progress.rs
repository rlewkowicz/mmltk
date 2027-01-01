//! Live operation facts remain independent of the chart's selected saved run.
use crate::studio::train_progress;
use crate::{
    fluent_theme::Element,
    generated::{
        ComputeOperationOutcome, ComputeUiState, EvaluationPurpose, TrainingPhase, TrainingRecord,
    },
};

/// Inspection identity of the live training progress bar.
pub(crate) const BAR_ID: &str = "train.progress.bar";

/// Format nonnegative finite seconds as whole hours, minutes and seconds, using a dash for invalid
/// durations.
fn duration(seconds: f64) -> String {
    if !seconds.is_finite() || seconds < 0.0 {
        return "—".into();
    }
    let seconds = seconds as u64;
    format!(
        "{}:{:02}:{:02}",
        seconds / 3600,
        seconds / 60 % 60,
        seconds % 60
    )
}

/// Presents live training activity independently of the chart's selected history.
pub(crate) struct TrainProgress<'a> {
    /// Whether the active operation reports a failure.
    pub(crate) failed: bool,
    /// Whether cancellation has been requested for training.
    pub(crate) stopping: bool,
    /// Terminal message borrowed from the local operation.
    pub(crate) detail: &'a str,
    /// Latest operation status or empty text before the first sequence.
    pub(crate) stage: &'a str,
    /// Training phase from a usable progress record.
    pub(crate) phase: Option<TrainingPhase>,
    /// Evaluation purpose when provided by the current record.
    pub(crate) purpose: Option<EvaluationPurpose>,
    /// One-based epoch for applicable phases, zero when unavailable.
    pub(crate) epoch: i32,
    /// Epoch count paired with a valid current epoch or zero.
    pub(crate) total_epochs: i32,
    /// Current training or validation measurements, suppressed during cancellation.
    pub(crate) measurement: Option<Measurement<'a>>,
}

impl crate::studio::Page for TrainProgress<'_> {
    /// Scope live progress to the Train workspace.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Train;
}

/// Summarizes reported image progress, timing and finite losses.
pub(crate) struct Measurement<'a> {
    /// Native metric progress borrowed from the active record.
    pub(crate) progress: &'a crate::generated::TrainingMetricProgress,
    /// Whether the current phase is validation with a reported purpose.
    pub(crate) validating: bool,
    /// Whether the record identifies a final test evaluation.
    pub(crate) test: bool,
    /// Evaluation source caption, empty for ordinary training.
    pub(crate) source: String,
    /// Completed image fraction when the total is positive.
    pub(crate) fraction: Option<f32>,
    /// Elapsed duration formatted from reported seconds.
    pub(crate) elapsed: String,
    /// Estimated time remaining when rate and total permit calculation.
    pub(crate) eta: String,
    /// Whether validation completed images or training has reported an optimizer loss.
    pub(crate) observed: bool,
    /// Whether observations include completed images and positive finite elapsed time and
    /// throughput.
    pub(crate) measured: bool,
    /// Reported classification loss when finite.
    pub(crate) class_loss: Option<f64>,
    /// Reported box loss when finite.
    pub(crate) box_loss: Option<f64>,
    /// Optional total optimizer loss filtered to finite values.
    pub(crate) total_loss: Option<f64>,
}

impl<'a> Measurement<'a> {
    /// Project training or identified validation measurements, using reported total loss to
    /// distinguish optimizer results from accumulated batches.
    fn current(record: &'a TrainingRecord) -> Option<Self> {
        let p = &record.progress;
        let validating = p.phase == TrainingPhase::Validate && p.evaluationpurpose.is_some();
        if !validating && p.phase != TrainingPhase::Train {
            return None;
        }
        // An accumulated batch can precede the first reported optimizer result.
        // Optional total, not default storage or batch count, establishes loss.
        let observed = if validating {
            p.completedimages > 0
        } else {
            p.scalars.total.is_some()
        };
        let measured = observed
            && p.completedimages > 0
            && p.elapsedseconds.is_finite()
            && p.elapsedseconds > 0.0
            && p.imagespersecond.is_finite()
            && p.imagespersecond > 0.0;
        Some(Self {
            progress: p,
            validating,
            test: p.evaluationpurpose == Some(EvaluationPurpose::FinalTest),
            source: if validating {
                crate::view::metrics::Component::source_label(&record.metric_source())
            } else {
                String::new()
            },
            fraction: (p.totalimages > 0).then(|| {
                crate::view::workflow::progress::fraction(p.completedimages, p.totalimages)
            }),
            elapsed: duration(p.elapsedseconds),
            eta: if measured && p.totalimages > 0 {
                duration(p.totalimages.saturating_sub(p.completedimages) as f64 / p.imagespersecond)
            } else {
                String::new()
            },
            observed,
            measured,
            class_loss: p.classloss.is_finite().then_some(p.classloss),
            box_loss: p.boxloss.is_finite().then_some(p.boxloss),
            total_loss: p.scalars.total.filter(|v| v.is_finite()),
        })
    }
}

impl<'a> TrainProgress<'a> {
    /// Require an active operation, omit records before the first sequence or on failure and show
    /// zero for inapplicable epochs.
    pub(crate) fn current(
        local: &'a ComputeUiState,
        record: Option<&'a TrainingRecord>,
    ) -> Option<Self> {
        if !local.active {
            return None;
        }
        let failed = local.terminal.outcome == ComputeOperationOutcome::Failed;
        let stopping = local.terminal.outcome == ComputeOperationOutcome::CancellationRequested;
        let record = record.filter(|_| !failed && local.progress.sequence != 0);
        let progress = record.map(|record| &record.progress);
        let epoch = progress.filter(|p| {
            let has_epoch = match p.phase {
                TrainingPhase::Validate => {
                    p.evaluationpurpose == Some(EvaluationPurpose::ScheduledValidation)
                }
                TrainingPhase::Starting
                | TrainingPhase::Train
                | TrainingPhase::EpochComplete
                | TrainingPhase::Merge => true,
                TrainingPhase::Completed | TrainingPhase::Error | TrainingPhase::Cancelled => false,
            };
            has_epoch && (0..p.totalepochs).contains(&p.epoch)
        });
        Some(Self {
            failed,
            stopping,
            detail: &local.terminal.detail,
            stage: if local.progress.sequence == 0 {
                ""
            } else {
                &local.progress.status
            },
            phase: progress.map(|p| p.phase),
            purpose: progress.and_then(|p| p.evaluationpurpose),
            epoch: epoch.map_or(0, |p| p.epoch + 1),
            total_epochs: epoch.map_or(0, |p| p.totalepochs),
            measurement: record.filter(|_| !stopping).and_then(Measurement::current),
        })
    }

    /// Render the current progress facts as a read-only workspace element.
    pub(crate) fn view<M: 'static>(&self) -> Element<'static, M> {
        train_progress::view(&train_progress::State::default(), self).map(|never| match never {})
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // Exercise the compiled copy and visibility rules. Reading in operation
    // order also detects extra rows, stale optional values, or a missing bar.
    struct RenderedProgress {
        heading: String,
        images: Option<String>,
        fraction: Option<f32>,
        timing: Option<String>,
        rate: Option<String>,
        losses: Option<String>,
    }

    impl RenderedProgress {
        fn inspect(
            renderer: &mut iced::Renderer,
            local: &ComputeUiState,
            record: Option<&TrainingRecord>,
        ) -> Option<Self> {
            use iced::advanced::widget;
            #[derive(Default)]
            struct Rows {
                text: Vec<String>,
                bar: bool,
            }
            impl widget::Operation for Rows {
                fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
                    visit(self);
                }
                fn text(&mut self, _: Option<&widget::Id>, _: iced::Rectangle, text: &str) {
                    self.text.push(text.to_owned());
                }
                fn container(&mut self, id: Option<&widget::Id>, _: iced::Rectangle) {
                    self.bar |= id == Some(&widget::Id::from(BAR_ID));
                }
            }
            let facts = TrainProgress::current(local, record)?;
            let mut ui = iced_runtime::UserInterface::build(
                facts.view::<()>(),
                iced::Size::new(720.0, 600.0),
                Default::default(),
                renderer,
            );
            let mut rows = Rows::default();
            ui.operate(renderer, &mut rows);
            let mut labels = rows.text.into_iter();
            assert_eq!(labels.next().as_deref(), Some("Training progress"));
            let heading = labels.next().expect("training heading");
            let measurement = facts.measurement.as_ref();
            if let Some(sample) = measurement.filter(|sample| sample.validating) {
                assert_eq!(labels.next().as_deref(), Some(sample.source.as_str()));
            }
            let fraction = measurement.and_then(|sample| sample.fraction);
            assert_eq!(rows.bar, fraction.is_some());
            let result = Self {
                heading,
                fraction,
                images: labels.next(),
                timing: labels.next(),
                rate: labels.next(),
                losses: labels.next(),
            };
            assert_eq!(labels.next(), None);
            Some(result)
        }
    }

    fn snapshot() -> crate::generated::TrainingSnapshot {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut snapshot = model.workflow.training.take().unwrap();
        snapshot.local.active = true;
        snapshot.local.progress.sequence = 1;
        snapshot.metrics = Some(crate::view::metrics::tests::record());
        let p = &mut snapshot.metrics.as_mut().unwrap().progress;
        p.imagespersecond = 2.0;
        p.elapsedseconds = 5.0;
        p.classloss = 0.25;
        p.boxloss = 0.5;
        snapshot
    }

    #[test]
    fn preparation_and_inactive_states_do_not_expose_old_measurements() {
        let mut renderer = crate::test_support::widgets::renderer();
        let mut snapshot = snapshot();
        snapshot.local.progress.sequence = 0;
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(facts.heading, "Preparing training");
        assert!(facts.images.is_none() && facts.fraction.is_none());
        assert!(facts.rate.is_none() && facts.losses.is_none() && facts.timing.is_none());
        snapshot.local.progress.sequence = 1;
        snapshot.metrics.as_mut().unwrap().progress.phase = TrainingPhase::Starting;
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(facts.heading, "Preparing · Epoch 2 / 3");
        assert!(facts.fraction.is_none() && facts.losses.is_none());
        assert!(facts.images.is_none());
        for outcome in [
            ComputeOperationOutcome::Idle,
            ComputeOperationOutcome::Succeeded,
            ComputeOperationOutcome::Cancelled,
            ComputeOperationOutcome::Failed,
        ] {
            snapshot.local.active = false;
            snapshot.local.terminal.outcome = outcome;
            assert!(
                RenderedProgress::inspect(
                    &mut renderer,
                    &snapshot.local,
                    snapshot.metrics.as_ref()
                )
                .is_none()
            );
        }
    }

    #[test]
    fn preparation_stage_is_visible_without_fabricated_training_measurements() {
        let mut renderer = crate::test_support::widgets::renderer();
        let mut snapshot = snapshot();
        snapshot.metrics = None;
        snapshot.local.progress.status = "Synchronizing training GPUs and session".into();
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(facts.heading, "Synchronizing training GPUs and session");
        assert!(facts.images.is_none() && facts.fraction.is_none());
        assert!(facts.rate.is_none() && facts.losses.is_none() && facts.timing.is_none());
        snapshot.local.terminal.outcome = ComputeOperationOutcome::CancellationRequested;
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(facts.heading, "Stopping");
        assert!(facts.fraction.is_none());
    }

    #[test]
    fn worker_failure_is_visible_while_resources_are_still_retiring() {
        let mut renderer = crate::test_support::widgets::renderer();
        let mut snapshot = snapshot();
        snapshot.local.terminal.outcome = ComputeOperationOutcome::Failed;
        snapshot.local.terminal.detail = "training source lacks admitted file metadata".into();
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(
            facts.heading,
            "Training failed: training source lacks admitted file metadata"
        );
        assert!(facts.fraction.is_none() && facts.losses.is_none());
    }

    #[test]
    fn accumulated_training_batches_do_not_invent_optimizer_measurements() {
        let mut renderer = crate::test_support::widgets::renderer();
        let mut snapshot = snapshot();
        let p = &mut snapshot.metrics.as_mut().unwrap().progress;
        p.optimizersteps = 0;
        p.scalars.total = None;
        p.trainloss = 0.0;
        p.classloss = 0.0;
        p.boxloss = 0.0;
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(facts.images.as_deref(), Some("4 / 40 images · 10.0%"));
        assert_eq!(facts.fraction, Some(0.1));
        assert_eq!(facts.rate.as_deref(), Some("Warming up"));
        assert!(facts.losses.is_none());
        assert_eq!(
            facts.timing.as_deref(),
            Some("Elapsed 0:00:05 · Epoch ETA Unavailable")
        );
    }

    #[test]
    fn measured_progress_and_phase_changes_use_only_current_phase_facts() {
        let mut renderer = crate::test_support::widgets::renderer();
        let mut snapshot = snapshot();
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(facts.heading, "Training · Epoch 2 / 3");
        assert_eq!(facts.images.as_deref(), Some("4 / 40 images · 10.0%"));
        assert_eq!(facts.rate.as_deref(), Some("2.0 images/sec"));
        assert_eq!(
            facts.timing.as_deref(),
            Some("Elapsed 0:00:05 · Epoch ETA 0:00:18")
        );
        assert_eq!(
            facts.losses.as_deref(),
            Some("Classification 0.2500 · Box 0.5000 · Total 1.0000")
        );
        {
            let p = &mut snapshot.metrics.as_mut().unwrap().progress;
            p.phase = TrainingPhase::Validate;
            p.evaluationpurpose = Some(EvaluationPurpose::ScheduledValidation);
            p.totalimages = 10;
            p.scalars.total = None;
        }
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(facts.heading, "Validating · Epoch 2 / 3");
        assert_eq!(facts.images.as_deref(), Some("4 / 10 images · 40.0%"));
        assert_eq!(facts.fraction, Some(0.4));
        assert_eq!(facts.rate.as_deref(), Some("2.0 images/sec"));
        assert_eq!(
            facts.timing.as_deref(),
            Some("Elapsed 0:00:05 · Validation ETA 0:00:03")
        );
        assert!(facts.losses.is_none());
        {
            let p = &mut snapshot.metrics.as_mut().unwrap().progress;
            p.completedimages = 0;
            p.elapsedseconds = 0.0;
            p.imagespersecond = 0.0;
        }
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(facts.fraction, Some(0.0));
        assert_eq!(facts.rate.as_deref(), Some("Warming up"));
        for phase in [
            TrainingPhase::EpochComplete,
            TrainingPhase::Completed,
            TrainingPhase::Error,
            TrainingPhase::Merge,
        ] {
            let p = &mut snapshot.metrics.as_mut().unwrap().progress;
            p.phase = phase;
            p.completedimages = p.totalimages;
            let facts = RenderedProgress::inspect(
                &mut renderer,
                &snapshot.local,
                snapshot.metrics.as_ref(),
            )
            .unwrap();
            assert!(facts.images.is_none() && facts.rate.is_none() && facts.timing.is_none());
            assert!(facts.fraction.is_none() && facts.losses.is_none());
        }
        snapshot.metrics.as_mut().unwrap().progress.phase = TrainingPhase::Train;
        snapshot.local.terminal.outcome = ComputeOperationOutcome::CancellationRequested;
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(facts.heading, "Stopping · Epoch 2 / 3");
        assert!(facts.images.is_none() && facts.rate.is_none() && facts.timing.is_none());
        assert!(facts.fraction.is_none() && facts.losses.is_none());
    }

    #[test]
    fn historical_validation_and_post_epoch_passes_use_only_certified_counts() {
        let mut renderer = crate::test_support::widgets::renderer();
        let mut snapshot = snapshot();
        snapshot.metrics.as_mut().unwrap().progress.phase = TrainingPhase::Validate;
        let legacy =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(legacy.heading, "Validating");
        assert!(legacy.images.is_none() && legacy.rate.is_none() && legacy.fraction.is_none());
        for (purpose, title) in [
            (
                EvaluationPurpose::SelectionValidation,
                "Evaluating selection candidate",
            ),
            (EvaluationPurpose::FinalTest, "Testing selected output"),
        ] {
            let p = &mut snapshot.metrics.as_mut().unwrap().progress;
            p.evaluationpurpose = Some(purpose);
            p.totalimages = 0;
            let facts = RenderedProgress::inspect(
                &mut renderer,
                &snapshot.local,
                snapshot.metrics.as_ref(),
            )
            .unwrap();
            assert_eq!(facts.heading, title);
            assert_eq!(
                facts.images.as_deref(),
                Some("4 images · image total unavailable")
            );
            assert!(facts.fraction.is_none() && facts.losses.is_none());
            snapshot.local.terminal.outcome = ComputeOperationOutcome::CancellationRequested;
            let facts = RenderedProgress::inspect(
                &mut renderer,
                &snapshot.local,
                snapshot.metrics.as_ref(),
            )
            .unwrap();
            assert_eq!(facts.heading, "Stopping");
            assert!(facts.images.is_none() && facts.rate.is_none());
            snapshot.local.terminal.outcome = ComputeOperationOutcome::Idle;
        }
    }

    #[test]
    fn invalid_or_unknown_measurements_do_not_produce_a_rate_or_eta() {
        let mut renderer = crate::test_support::widgets::renderer();
        for (rate, elapsed) in [
            (f64::NAN, 5.0),
            (-1.0, 5.0),
            (0.0, 5.0),
            (2.0, f64::INFINITY),
            (2.0, -1.0),
            (2.0, 0.0),
        ] {
            let mut snapshot = snapshot();
            let p = &mut snapshot.metrics.as_mut().unwrap().progress;
            p.imagespersecond = rate;
            p.elapsedseconds = elapsed;
            let facts = RenderedProgress::inspect(
                &mut renderer,
                &snapshot.local,
                snapshot.metrics.as_ref(),
            )
            .unwrap();
            assert_eq!(facts.rate.as_deref(), Some("Rate unavailable"));
            assert!(
                facts
                    .timing
                    .as_ref()
                    .unwrap()
                    .ends_with("Epoch ETA Unavailable")
            );
        }
        let mut snapshot = snapshot();
        let p = &mut snapshot.metrics.as_mut().unwrap().progress;
        p.totalimages = 0;
        p.scalars.total = Some(f64::NAN);
        p.classloss = f64::INFINITY;
        let facts =
            RenderedProgress::inspect(&mut renderer, &snapshot.local, snapshot.metrics.as_ref())
                .unwrap();
        assert_eq!(
            facts.images.as_deref(),
            Some("4 images · image total unavailable")
        );
        assert!(facts.fraction.is_none());
        assert!(
            facts
                .timing
                .as_ref()
                .unwrap()
                .ends_with("Epoch ETA Unavailable")
        );
        assert_eq!(
            facts.losses.as_deref(),
            Some("Classification Unavailable · Box 0.5000 · Total Unavailable")
        );
        assert_eq!(duration(f64::NAN), "—");
        assert_eq!(duration(-1.0), "—");
        assert_eq!(duration(3661.0), "1:01:01");
    }
}
