//! Native observations and the measurements of their rendered training bar.
use super::{BAR_ID, Driver, Phase, Picture, RootMessage, Step, reporting};
use crate::generated::{
    ComputeOperationOutcome, ComputeUiState, EvaluationPurpose, TrainingPhase, TrainingRecord,
};
use crate::integration_control::pixel_checks::ProbeOutcome;
use iced::{Rectangle, Task};

/// Preserve a native training operation and record from the same partially completed pass.
struct Observation {
    /// Retain generation and activity facts for reconstructing the progress card.
    local: ComputeUiState,
    /// Freeze the sequence, phase and image counts represented by the bar.
    record: TrainingRecord,
}

/// Track a single progress capture through location, browser read and remeasurement.
struct Attempt {
    /// Choose the retained phase, theme and layout for the current sample.
    index: u8,
    /// Stay invalid once live state or theme changes until outstanding work drains.
    valid: bool,
    /// Distinguish a pending lookup from an in-flight or completed pixel read.
    measurement: Measurement,
}

/// Represent progress bar evidence as it passes between layout and canvas checks.
#[derive(Clone, Copy)]
enum Measurement {
    /// Wait for the first valid measurement of the progress control.
    Locating,
    /// Keep the pre-read geometry while awaiting the browser.
    Reading(
        /// Bar rectangle in canvas-relative CSS pixels retained for remeasurement.
        Rectangle,
    ),
    /// Retain successful pixel counts until the bar can be located again.
    Measured {
        /// CSS-pixel rectangle used to request the browser sample.
        bounds: Rectangle,
        /// Total sampled track width in canvas backing pixels.
        width: u32,
        /// Count of filled backing pixels, strictly between zero and the track width.
        fill: u32,
    },
}

/// Reuse real training and scheduled validation observations across layout checks.
#[derive(Default)]
pub(super) struct State {
    /// Reserve separate slots for incomplete training and validation passes.
    observations: [Option<Observation>; 2],
    /// Keep only the current bar lookup and its matching pixel request.
    attempt: Option<Attempt>,
    /// Count invalidated progress samples since the last verified read.
    retries: u8,
}

impl State {
    /// Clone an eligible active pass strictly between zero and full completion and return its
    /// sequence.
    fn retain(
        slot: &mut Option<Observation>,
        live: Option<(&ComputeUiState, &TrainingRecord)>,
        eligible: impl FnOnce(&TrainingRecord) -> bool,
    ) -> Option<u64> {
        let (local, record) = live?;
        let p = &record.progress;
        if !local.active
            || p.completedimages == 0
            || p.completedimages >= p.totalimages
            || !eligible(record)
        {
            return None;
        }
        *slot = Some(Observation {
            local: local.clone(),
            record: record.clone(),
        });
        Some(record.sequence)
    }

    /// Require optimizer progress and more than an eighth of images completed unless recovery
    /// relaxes the fraction threshold.
    pub(super) fn retain_training(
        &mut self,
        live: Option<(&ComputeUiState, &TrainingRecord)>,
        recovery: bool,
    ) -> Option<u64> {
        Self::retain(&mut self.observations[0], live, |record| {
            let p = &record.progress;
            p.phase == TrainingPhase::Train
                && p.globaloptimizerstep > 0
                && (recovery || p.completedimages > p.totalimages / 8)
        })
    }

    /// Keep scheduled validation only when its fraction differs from training by at least 0.05.
    pub(super) fn retain_validation(
        &mut self,
        live: Option<(&ComputeUiState, &TrainingRecord)>,
    ) -> bool {
        let [training, validation] = &mut self.observations;
        let Some(training) = training.as_ref() else {
            return false;
        };
        let fraction = |record: &TrainingRecord| {
            let p = &record.progress;
            crate::view::workflow::progress::fraction(p.completedimages, p.totalimages)
        };
        Self::retain(validation, live, |record| {
            let p = &record.progress;
            p.phase == TrainingPhase::Validate
                && p.evaluationpurpose == Some(EvaluationPurpose::ScheduledValidation)
                && (fraction(record) - fraction(&training.record)).abs() >= 0.05
        })
        .is_some()
    }

    /// Select retained training on even indices and validation on odd indices.
    fn observation(&self, index: u8) -> Option<&Observation> {
        self.observations[usize::from(index % 2)].as_ref()
    }

    /// Show the retained card at 420 logical pixels for cases two through five and at 224
    /// thereafter.
    pub(super) fn fixture_card(
        &self,
    ) -> Option<crate::fluent_theme::Element<'static, RootMessage>> {
        let index = self.attempt.as_ref()?.index;
        if index < 2 {
            return None;
        }
        let observation = self.observation(index)?;
        let progress = crate::view::train::progress::TrainProgress::current(
            &observation.local,
            Some(&observation.record),
        )?;
        Some(
            iced::widget::container(progress.view())
                .width(if index >= 6 { 224 } else { 420 })
                .into(),
        )
    }

    /// Invalidate changed live or theme evidence and schedule a redraw when mounting a fixture.
    /// Recheck evidence after draining completions even when the location is unchanged.
    pub(super) fn observe(
        &mut self,
        driver: &mut Driver,
        index: u8,
        live: Option<(&ComputeUiState, &TrainingRecord)>,
        dark: bool,
    ) -> Option<Task<RootMessage>> {
        let Some(observation) = self.observations[usize::from(index % 2)].as_ref() else {
            driver.fail("Missing retained native pass for progress layout capture");
            return Some(Task::none());
        };
        let mounting = self.attempt.is_none() && index >= 2;
        let attempt = self.attempt.get_or_insert(Attempt {
            index,
            valid: true,
            measurement: Measurement::Locating,
        });
        let current = || {
            live.is_some_and(|(local, record)| {
                local.active
                    && local.progress.sequence != 0
                    && !matches!(
                        local.terminal.outcome,
                        ComputeOperationOutcome::CancellationRequested
                            | ComputeOperationOutcome::Failed
                    )
                    && local.generationfrontier == observation.local.generationfrontier
                    && record == &observation.record
            })
        };
        if attempt.valid && (dark != (index >= 4) || (index < 2 && !current())) {
            reporting::record!(
                "integration.workflow.progress_invalidated",
                BAR_ID,
                "observation changed",
                [
                    u64::from(index),
                    observation.record.sequence,
                    live.map_or(0, |(_, record)| record.sequence),
                    0,
                ],
            );
            attempt.valid = false;
        }
        mounting.then(|| driver.advance_to(driver.phase.clone()))
    }

    /// Restart the affected live or retained capture and fail after 32 retries.
    fn retry(&mut self, driver: &mut Driver, index: u8) {
        self.attempt = None;
        if self.retries == 32 {
            driver.fail("Training progress capture remained invalidated");
            return;
        }
        self.retries += 1;
        driver.phase = Phase::Workflows(match index {
            0 => Step::Training,
            1 => Step::Trained,
            _ => Step::Pixels(Picture::Progress, index),
        });
    }

    /// Start a read at the measured CSS bounds or retry if the pending case, control or observation
    /// changed.
    pub(super) fn begin_read(
        &mut self,
        driver: &mut Driver,
        index: u8,
        control: &str,
        bounds: Rectangle,
    ) -> bool {
        let Some(attempt) = &mut self.attempt else {
            driver.fail("Missing training progress capture");
            return false;
        };
        if !matches!(attempt.measurement, Measurement::Locating) {
            return false;
        }
        if attempt.index != index || !attempt.valid || control != BAR_ID {
            self.retry(driver, index);
            return false;
        }
        attempt.measurement = Measurement::Reading(crate::presentation_surface::physical_bounds(
            bounds,
            driver.input_scale,
        ));
        true
    }

    /// Return the retained completion fraction followed by fill and track RGB values.
    #[cfg(target_arch = "wasm32")]
    pub(super) fn expected_pixels(&self, index: u8) -> [f64; 7] {
        let p = &self.observation(index).unwrap().record.progress;
        let theme = crate::fluent_theme::app_theme(index >= 4);
        let ink = theme.tokens().compound_brand_background;
        let track = theme.tokens().neutral_background6;
        [
            p.completedimages as f64 / p.totalimages as f64,
            f64::from(ink.r),
            f64::from(ink.g),
            f64::from(ink.b),
            f64::from(track.r),
            f64::from(track.g),
            f64::from(track.b),
        ]
    }

    /// Require a partially filled bar and request remeasurement, retrying invalidated observations.
    pub(super) fn pixels(&mut self, driver: &mut Driver, index: u8, outcome: ProbeOutcome) {
        let Some(attempt) = &mut self.attempt else {
            return;
        };
        let Measurement::Reading(bounds) = attempt.measurement else {
            return;
        };
        if attempt.index != index {
            return;
        }
        match outcome {
            _ if !attempt.valid => self.retry(driver, index),
            ProbeOutcome::Invalidated => self.retry(driver, index),
            ProbeOutcome::Observed(width, fill) if fill > 0 && fill < width => {
                attempt.measurement = Measurement::Measured {
                    bounds,
                    width,
                    fill,
                };
                driver.phase = Phase::Workflows(Step::VerifyProgress(index));
            }
            _ => driver.fail("Progress bar pixels differ from the current pass"),
        }
    }

    /// Confirm unchanged CSS bounds before reporting native progress and measured backing-pixel
    /// counts.
    pub(super) fn verify(
        &mut self,
        driver: &mut Driver,
        index: u8,
        control: &str,
        logical: Rectangle,
        saved_history: impl FnOnce() -> bool,
    ) -> bool {
        let Some(Attempt {
            index: captured,
            valid,
            measurement:
                Measurement::Measured {
                    bounds,
                    width,
                    fill,
                },
        }) = self.attempt.take()
        else {
            driver.fail("Missing progress bar canvas read");
            return false;
        };
        if !valid
            || index != captured
            || control != BAR_ID
            || crate::presentation_surface::physical_bounds(logical, driver.input_scale) != bounds
        {
            self.retry(driver, index);
            return false;
        }
        reporting::emit(|sink| {
            let observation = self.observation(index).unwrap();
            let record = &observation.record;
            let p = &record.progress;
            let source = record.metric_source();
            let purpose = p
                .evaluationpurpose
                .map_or("None".to_owned(), |purpose| format!("{purpose:?}"));
            let detail = format!(
                r#"{{"case":{index},"saved":{},"phase":"{:?}","purpose":"{purpose}","scope":"{:?}","model":{},"weights":"{:?}","generation":{},"sequence":{},"dark":{},"width":{},"height":{}}}"#,
                saved_history(),
                p.phase,
                source.scope,
                source.modelid,
                source.weights,
                observation.local.generationfrontier,
                record.sequence,
                index >= 4,
                logical.width,
                logical.height,
            );
            sink.record(
                "integration.workflow.progress",
                control,
                &detail,
                [
                    p.completedimages as f64,
                    p.totalimages as f64,
                    f64::from(width),
                    f64::from(fill),
                ],
            );
            sink.record(
                "integration.workflow.pixels",
                control,
                "progress",
                [
                    observation.local.generationfrontier,
                    record.sequence,
                    u64::from(width),
                    u64::from(fill),
                ],
            );
        });
        self.retries = 0;
        true
    }
}
