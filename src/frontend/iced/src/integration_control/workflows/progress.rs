//! Native observations and the measurements of their rendered training bar.
use super::{BAR_ID, Driver, Phase, Picture, RootMessage, Step, reporting};
use crate::generated::{
    ComputeOperationOutcome, ComputeUiState, EvaluationPurpose, TrainingPhase, TrainingRecord,
};
use crate::integration_control::pixel_checks::ProbeOutcome;
use iced::{Rectangle, Task};

struct Observation {
    local: ComputeUiState,
    record: TrainingRecord,
}

struct Attempt {
    index: u8,
    valid: bool,
    measurement: Measurement,
}

#[derive(Clone, Copy)]
enum Measurement {
    Locating,
    Reading(Rectangle),
    Measured {
        bounds: Rectangle,
        width: u32,
        fill: u32,
    },
}

#[derive(Default)]
pub(super) struct State {
    observations: [Option<Observation>; 2],
    attempt: Option<Attempt>,
    retries: u8,
}

impl State {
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

    fn observation(&self, index: u8) -> Option<&Observation> {
        self.observations[usize::from(index % 2)].as_ref()
    }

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

    // Recheck on each application update. Once an attempt changes underneath a
    // location or a read, its completion must drain even if the theme returns.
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
            reporting::emit(|sink| {
                sink.record(
                    "integration.workflow.progress_invalidated",
                    BAR_ID,
                    "observation changed",
                    [
                        u64::from(index),
                        observation.record.sequence,
                        live.map_or(0, |(_, record)| record.sequence),
                        0,
                    ],
                )
            });
            attempt.valid = false;
        }
        mounting.then(|| driver.advance_to(driver.phase.clone()))
    }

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
