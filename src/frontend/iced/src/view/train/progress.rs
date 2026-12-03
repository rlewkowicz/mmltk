//! Live operation facts remain independent of the chart's selected saved run.
use crate::{
    fluent_theme::Element,
    generated::{
        ComputeOperationOutcome, ComputeUiState, EvaluationPurpose, TrainingPhase, TrainingRecord,
    },
};
use iced::widget::{column, container, text};

pub(crate) const BAR_ID: &str = "train.progress.bar";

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

// Formatted presentation only; the borrowed native facts remain authoritative.
struct Presentation {
    heading: String,
    source: Option<String>,
    images: Option<String>,
    fraction: Option<f32>,
    timing: Option<String>,
    rate: Option<String>,
    losses: Option<String>,
}
impl Presentation {
    fn from_operation(local: &ComputeUiState, record: Option<&TrainingRecord>) -> Option<Self> {
        if !local.active {
            return None;
        }
        let stopping = local.terminal.outcome == ComputeOperationOutcome::CancellationRequested;
        let current = record.filter(|_| local.progress.sequence != 0);
        let mut result = Self {
            heading: String::new(),
            source: None,
            images: None,
            fraction: None,
            timing: None,
            rate: None,
            losses: None,
        };
        if local.terminal.outcome == ComputeOperationOutcome::Failed {
            result.heading = format!("Training failed: {}", local.terminal.detail);
            return Some(result);
        }
        let Some(record) = current else {
            let progress = &local.progress;
            result.heading = if stopping {
                "Stopping".into()
            } else if progress.sequence != 0 && !progress.status.is_empty() {
                progress.status.clone()
            } else {
                "Preparing training".into()
            };
            return Some(result);
        };
        let p = &record.progress;
        let phase = if stopping {
            "Stopping"
        } else {
            match p.phase {
                TrainingPhase::Starting => "Preparing",
                TrainingPhase::Train => "Training",
                TrainingPhase::Validate => match p.evaluationpurpose {
                    Some(EvaluationPurpose::SelectionValidation) => {
                        "Evaluating selection candidate"
                    }
                    Some(EvaluationPurpose::FinalTest) => "Testing selected output",
                    _ => "Validating",
                },
                TrainingPhase::EpochComplete => "Epoch complete",
                TrainingPhase::Completed => "Finishing",
                TrainingPhase::Error => "Training failed",
                TrainingPhase::Cancelled => "Cancelled",
                TrainingPhase::Merge => "Averaging models",
            }
        };
        let has_epoch = match p.phase {
            TrainingPhase::Validate => {
                p.evaluationpurpose == Some(EvaluationPurpose::ScheduledValidation)
            }
            TrainingPhase::Starting
            | TrainingPhase::Train
            | TrainingPhase::EpochComplete
            | TrainingPhase::Merge => true,
            _ => false,
        };
        result.heading = if has_epoch && p.totalepochs > 0 && (0..p.totalepochs).contains(&p.epoch)
        {
            format!("{phase} · Epoch {} / {}", p.epoch + 1, p.totalepochs)
        } else {
            phase.into()
        };
        let training = !stopping && p.phase == TrainingPhase::Train;
        let validating =
            !stopping && p.phase == TrainingPhase::Validate && p.evaluationpurpose.is_some();
        if !training && !validating {
            return Some(result);
        }
        if validating {
            result.source = Some(crate::view::metrics::Component::source_label(
                &record.metric_source(),
            ));
        }
        result.images = Some(if p.totalimages > 0 {
            let fraction =
                crate::view::workflow::progress::fraction(p.completedimages, p.totalimages);
            result.fraction = Some(fraction);
            format!(
                "{} / {} images · {:.1}%",
                p.completedimages,
                p.totalimages,
                fraction * 100.0
            )
        } else {
            format!("{} images · image total unavailable", p.completedimages)
        });
        // An accumulated batch can precede the first reported optimizer result.
        // Optional total, not numeric default storage or batch count, proves loss
        // availability. A measured but nonfinite value remains explicitly invalid.
        let observed = if validating {
            p.completedimages > 0
        } else {
            p.scalars.total.is_some()
        };
        let measured_rate = observed
            && p.completedimages > 0
            && p.elapsedseconds.is_finite()
            && p.elapsedseconds > 0.0
            && p.imagespersecond.is_finite()
            && p.imagespersecond > 0.0;
        let eta = if measured_rate && p.totalimages > 0 {
            duration(p.totalimages.saturating_sub(p.completedimages) as f64 / p.imagespersecond)
        } else {
            "Unavailable".into()
        };
        let pass = match (validating, p.evaluationpurpose) {
            (true, Some(EvaluationPurpose::FinalTest)) => "Test",
            (true, _) => "Validation",
            _ => "Epoch",
        };
        let elapsed = duration(p.elapsedseconds);
        result.timing = Some(if validating && p.totalimages == 0 {
            format!("Elapsed {elapsed}")
        } else {
            format!("Elapsed {elapsed} · {pass} ETA {eta}")
        });
        result.rate = Some(if !observed {
            "Warming up".into()
        } else if measured_rate {
            format!("{:.1} images/sec", p.imagespersecond)
        } else {
            "Rate unavailable".into()
        });
        if let Some(total) = p.scalars.total.filter(|_| training) {
            let value = |v: f64| {
                if v.is_finite() {
                    format!("{v:.4}")
                } else {
                    "Unavailable".into()
                }
            };
            result.losses = Some(format!(
                "Classification {} · Box {} · Total {}",
                value(p.classloss),
                value(p.boxloss),
                value(total)
            ));
        }
        Some(result)
    }
}

pub(crate) fn view<Message: 'static>(
    local: &ComputeUiState,
    record: Option<&TrainingRecord>,
) -> Element<'static, Message> {
    let Some(facts) = Presentation::from_operation(local, record) else {
        return column![].into();
    };
    let mut content = column![text(facts.heading)].spacing(crate::view::workflow::FIELD_SPACING);
    if let Some(source) = facts.source {
        content = content.push(text(source));
    }
    if let Some(images) = facts.images {
        content = content.push(text(images));
    }
    if let Some(fraction) = facts.fraction {
        content = content.push(crate::view::workflow::progress::bar(fraction, Some(BAR_ID)));
    }
    for label in [facts.timing, facts.rate, facts.losses]
        .into_iter()
        .flatten()
    {
        content = content.push(text(label));
    }
    container(crate::view::shared::card("Training progress", "", content))
        .id("train.card.progress")
        .into()
}
#[cfg(test)]
mod tests {
    use super::*;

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
        let mut snapshot = snapshot();
        snapshot.local.progress.sequence = 0;
        let facts =
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
        assert_eq!(facts.heading, "Preparing training");
        assert!(facts.images.is_none() && facts.fraction.is_none());
        assert!(facts.rate.is_none() && facts.losses.is_none() && facts.timing.is_none());
        snapshot.local.progress.sequence = 1;
        snapshot.metrics.as_mut().unwrap().progress.phase = TrainingPhase::Starting;
        let facts =
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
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
                Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).is_none()
            );
        }
    }

    #[test]
    fn preparation_stage_is_visible_without_fabricated_training_measurements() {
        let mut snapshot = snapshot();
        snapshot.metrics = None;
        snapshot.local.progress.status = "Synchronizing training GPUs and session".into();
        let facts =
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
        assert_eq!(facts.heading, "Synchronizing training GPUs and session");
        assert!(facts.images.is_none() && facts.fraction.is_none());
        assert!(facts.rate.is_none() && facts.losses.is_none() && facts.timing.is_none());
        snapshot.local.terminal.outcome = ComputeOperationOutcome::CancellationRequested;
        let facts =
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
        assert_eq!(facts.heading, "Stopping");
        assert!(facts.fraction.is_none());
    }

    #[test]
    fn worker_failure_is_visible_while_resources_are_still_retiring() {
        let mut snapshot = snapshot();
        snapshot.local.terminal.outcome = ComputeOperationOutcome::Failed;
        snapshot.local.terminal.detail = "training source lacks admitted file metadata".into();
        let facts =
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
        assert_eq!(
            facts.heading,
            "Training failed: training source lacks admitted file metadata"
        );
        assert!(facts.fraction.is_none() && facts.losses.is_none());
    }

    #[test]
    fn accumulated_training_batches_do_not_invent_optimizer_measurements() {
        let mut snapshot = snapshot();
        let p = &mut snapshot.metrics.as_mut().unwrap().progress;
        p.optimizersteps = 0;
        p.scalars.total = None;
        p.trainloss = 0.0;
        p.classloss = 0.0;
        p.boxloss = 0.0;
        let facts =
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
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
        let mut snapshot = snapshot();
        let facts =
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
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
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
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
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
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
            let facts =
                Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
            assert!(facts.images.is_none() && facts.rate.is_none() && facts.timing.is_none());
            assert!(facts.fraction.is_none() && facts.losses.is_none());
        }
        snapshot.metrics.as_mut().unwrap().progress.phase = TrainingPhase::Train;
        snapshot.local.terminal.outcome = ComputeOperationOutcome::CancellationRequested;
        let facts =
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
        assert_eq!(facts.heading, "Stopping · Epoch 2 / 3");
        assert!(facts.images.is_none() && facts.rate.is_none() && facts.timing.is_none());
        assert!(facts.fraction.is_none() && facts.losses.is_none());
    }

    #[test]
    fn historical_validation_and_post_epoch_passes_use_only_certified_counts() {
        let mut snapshot = snapshot();
        snapshot.metrics.as_mut().unwrap().progress.phase = TrainingPhase::Validate;
        let legacy =
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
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
            let facts =
                Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
            assert_eq!(facts.heading, title);
            assert_eq!(
                facts.images.as_deref(),
                Some("4 images · image total unavailable")
            );
            assert!(facts.fraction.is_none() && facts.losses.is_none());
            snapshot.local.terminal.outcome = ComputeOperationOutcome::CancellationRequested;
            let facts =
                Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
            assert_eq!(facts.heading, "Stopping");
            assert!(facts.images.is_none() && facts.rate.is_none());
            snapshot.local.terminal.outcome = ComputeOperationOutcome::Idle;
        }
    }

    #[test]
    fn invalid_or_unknown_measurements_do_not_produce_a_rate_or_eta() {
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
            let facts =
                Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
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
            Presentation::from_operation(&snapshot.local, snapshot.metrics.as_ref()).unwrap();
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
