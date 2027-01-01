use super::Message;
use crate::fluent_theme::Element;
use crate::generated::{LivePerformance, LivePresentationStatus, LiveSnapshot, LiveTimingValue};
use iced::widget::responsive;

/// Selects a locally persisted timing display option.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Preference {
    /// Show sample means instead of the latest measurements.
    Average,
    /// Suppress the expanded performance counters.
    Compact,
}

impl Preference {
    /// Return the local storage key reserved for this option.
    #[cfg(target_arch = "wasm32")]
    fn key(self) -> &'static str {
        match self {
            Self::Average => "mmltk.live.ttd.average",
            Self::Compact => "mmltk.live.ttd.compact",
        }
    }

    /// Interpret missing or malformed settings as enabled.
    fn stored(value: Option<&str>) -> bool {
        value.and_then(|v| v.parse().ok()).unwrap_or(true)
    }

    /// Read the stored boolean with the enabled default on access failure.
    fn load(self) -> bool {
        #[cfg(target_arch = "wasm32")]
        if let Some(value) = storage().and_then(|s| s.get_item(self.key()).ok().flatten()) {
            return Self::stored(Some(&value));
        }
        Self::stored(None)
    }
}

/// Obtain browser local storage when the host allows it.
#[cfg(target_arch = "wasm32")]
fn storage() -> Option<web_sys::Storage> {
    web_sys::window()?.local_storage().ok().flatten()
}

/// Keeps expanded counters stable for the lifetime of a timing window.
struct DetailedWindow {
    /// Capture generation to which the retained measurements belong.
    physical_generation: u64,
    /// Admitted model generation, or zero without an admitted model.
    model_generation: u64,
    /// Committed crop used when the counters were retained.
    crop: crate::generated::VisualRegion,
    /// Owned performance sample kept until the window or source changes.
    metrics: LivePerformance,
}

/// Manages local timing preferences and retained measurements for Live.
pub(super) struct Component {
    /// Whether readings use window averages.
    average: bool,
    /// Whether to omit detailed counters from the panel.
    compact: bool,
    /// Last synchronized measurement window, absent after detaching the snapshot.
    detailed: Option<DetailedWindow>,
}

impl Default for Component {
    /// Restore both preferences and start without retained performance data.
    fn default() -> Self {
        Self {
            average: Preference::Average.load(),
            compact: Preference::Compact.load(),
            detailed: None,
        }
    }
}

/// Format milliseconds to two decimals or show a dash for missing data.
fn duration(ms: Option<f64>) -> String {
    ms.map_or_else(|| "—".into(), |ms| format!("{ms:.2} ms"))
}

/// Return the latest milliseconds or the mean only when samples exist.
fn value(metric: &LiveTimingValue, average: bool) -> Option<f64> {
    if average {
        (metric.samples > 0).then_some(metric.averagems)
    } else {
        metric.latestms
    }
}

/// Subtract elapsed milliseconds from an available frame period, preserving overruns as negative
/// values.
fn budget(period: Option<f64>, elapsed: Option<f64>) -> Option<f64> {
    period
        .zip(elapsed)
        .map(|(period, elapsed)| period - elapsed)
}

/// Provides the responsive header with its available space and selected options.
pub(crate) struct TimingOptions {
    /// Horizontal space in logical pixels available to the timing controls.
    pub(crate) width: f32,
    /// Whether the average control appears selected.
    pub(crate) average: bool,
    /// Whether the compact control appears selected.
    pub(crate) compact: bool,
}

impl crate::studio::Page for TimingOptions {
    /// Associate timing preferences with the Live workspace.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Live;
}

/// Pairs a formatted metric with the evidence used to style it.
pub(crate) struct Reading {
    /// Display text including units and an approximation marker where applicable.
    pub(crate) amount: String,
    /// Presentation and completeness flags for this particular measurement.
    pub(crate) state: ReadingState,
}

/// Distinguishes overruns, missing data and estimated presentation times.
#[derive(Clone, Copy)]
pub(crate) struct ReadingState {
    /// Whether the remaining frame budget fell below zero.
    pub(crate) negative: bool,
    /// Whether an average lacks the required window data.
    pub(crate) incomplete: bool,
    /// Indication of presentation evidence for the reading.
    pub(crate) status: LivePresentationStatus,
}

/// Supplies optional frame measurements alongside the persistent timing header.
pub(crate) struct LiveTiming<'a> {
    /// Timing rows for the attached snapshot, absent before data arrives.
    pub(crate) current: Option<FrameTiming<'a>>,
}

/// Collects stage durations, remaining budgets and display age for one snapshot.
pub(crate) struct FrameTiming<'a> {
    /// Borrowed Live state supplying the measurements and pacing context.
    pub(crate) snapshot: &'a LiveSnapshot,
    /// Elapsed milliseconds between source frames.
    pub(crate) between: Reading,
    /// Time in milliseconds before detector work begins.
    pub(crate) before: Reading,
    /// Time spent in detection in milliseconds.
    pub(crate) detector: Reading,
    /// Postprocessing duration in milliseconds.
    pub(crate) post: Reading,
    /// Screen stage duration when the selected presentation data is available.
    pub(crate) screen: Reading,
    /// Frame period remaining after the source-to-detector interval.
    pub(crate) detect_budget: Reading,
    /// Frame period remaining after producing the processed result.
    pub(crate) processing_budget: Reading,
    /// Frame period remaining after presentation, including negative overruns.
    pub(crate) screen_budget: Reading,
    /// Reported display backlog in frames or a dash when unknown.
    pub(crate) lag: Reading,
    /// Paced frames and delay in milliseconds when pacing is requested or applied.
    pub(crate) delay: Option<String>,
    /// End-to-end source-to-display time when presentation data permits it.
    pub(crate) total: Reading,
    /// Additional counters available only in expanded mode.
    pub(crate) details: Option<Details<'a>>,
}

/// Supplies detailed timing counters and capture cadence for the expanded panel.
pub(crate) struct Details<'a> {
    /// Borrowed counters from the retained running average window or current snapshot.
    pub(crate) metrics: &'a LivePerformance,
    /// Negotiated milliseconds per frame or a dash for an invalid rate.
    pub(crate) period: String,
    /// Saturating sum of drops at capture, ingress and model processing.
    pub(crate) dropped: u64,
}

impl Component {
    /// Refresh retained counters when the session, window, source, model or crop changes and clear
    /// them on detach.
    pub(super) fn sync(&mut self, snapshot: Option<&LiveSnapshot>) {
        let Some(state) = snapshot else {
            self.detailed = None;
            return;
        };
        let timing = &state.performance.timing;
        let physical_generation = state.capture.identity.generation;
        let model_generation = state
            .admittedmodel
            .as_ref()
            .map_or(0, |ready| ready.generation);
        if self.detailed.as_ref().is_none_or(|window| {
            window.metrics.timing.sourcesession != timing.sourcesession
                || window.metrics.timing.windowendns != timing.windowendns
                || window.physical_generation != physical_generation
                || window.model_generation != model_generation
                || window.crop != state.capture.committed
        }) {
            self.detailed = Some(DetailedWindow {
                physical_generation,
                model_generation,
                crop: state.capture.committed.clone(),
                metrics: state.performance.clone(),
            });
        }
    }
    /// Change the local option immediately and attempt to persist it.
    pub(super) fn set(&mut self, preference: Preference, value: bool) {
        match preference {
            Preference::Average => self.average = value,
            Preference::Compact => self.compact = value,
        }
        #[cfg(target_arch = "wasm32")]
        if let Some(storage) = storage() {
            let _ = storage.set_item(preference.key(), if value { "true" } else { "false" });
        }
    }

    /// Build readings for the chosen mode, withholding screen times with insufficient presentation
    /// evidence.
    fn timing<'a>(&'a self, snapshot: &'a LiveSnapshot) -> FrameTiming<'a> {
        let timing = &snapshot.performance.timing;
        let selected = |m: &LiveTimingValue| value(m, self.average);
        let frame_period = if self.average {
            selected(&timing.between)
        } else {
            timing.meanintervalms
        };
        let estimated = |m: &LiveTimingValue| {
            if self.average {
                m.averageestimated
            } else {
                m.latestestimated
            }
        };
        let screen_available = if self.average {
            !timing.screenwindowincomplete
        } else {
            timing.displayframesbehind.is_some()
        };
        let reading = |metric: &LiveTimingValue, remaining: bool, screen: bool| {
            let elapsed = if !screen || screen_available {
                selected(metric)
            } else {
                None
            };
            let measure = if remaining {
                budget(frame_period, elapsed)
            } else {
                elapsed
            };
            let mut amount = duration(measure);
            if measure.is_some()
                && (estimated(metric) || (remaining && self.average && estimated(&timing.between)))
            {
                amount.insert_str(0, "≈ ");
            }
            let status = if elapsed.is_none() {
                timing.presentation
            } else if estimated(metric) {
                LivePresentationStatus::Estimated
            } else {
                LivePresentationStatus::Presented
            };
            Reading {
                amount,
                state: ReadingState {
                    negative: remaining && measure.is_some_and(|v| v < 0.0),
                    incomplete: self.average
                        && if screen {
                            timing.screenwindowincomplete
                        } else {
                            measure.is_none()
                        },
                    status,
                },
            }
        };
        let details = (!self.compact).then(|| {
            let metrics = if self.average && snapshot.running {
                self.detailed
                    .as_ref()
                    .map(|window| &window.metrics)
                    .unwrap_or(&snapshot.performance)
            } else {
                &snapshot.performance
            };
            let rate = &snapshot.capture.cadence.negotiated;
            let period = duration(
                (rate.numerator > 0 && rate.denominator > 0)
                    .then(|| 1000.0 * f64::from(rate.denominator) / f64::from(rate.numerator)),
            );
            let dropped = metrics
                .capturedropped
                .saturating_add(metrics.ingressdropped)
                .saturating_add(metrics.modeldropped);
            Details {
                metrics,
                period,
                dropped,
            }
        });
        FrameTiming {
            snapshot,
            between: reading(&timing.between, false, false),
            before: reading(&timing.before, false, false),
            detector: reading(&timing.detector, false, false),
            post: reading(&timing.post, false, false),
            screen: reading(&timing.screen, false, true),
            detect_budget: reading(&timing.sourcetodetector, true, false),
            processing_budget: reading(&timing.sourcetoproduct, true, false),
            screen_budget: reading(&timing.sourcetodisplay, true, true),
            total: reading(&timing.sourcetodisplay, false, true),
            delay: (timing.pacing.requestedframes > 0 || timing.pacing.frames > 0)
                .then(|| format!("{} · {:.2} ms", timing.pacing.frames, timing.pacing.delayms)),
            lag: Reading {
                amount: timing
                    .displayframesbehind
                    .map_or_else(|| "—".into(), |n| n.to_string()),
                state: ReadingState {
                    incomplete: false,
                    status: timing.presentation,
                    negative: false,
                },
            },
            details,
        }
    }

    /// Render a responsive preferences header even when no frame measurements are available.
    pub(super) fn view(&self, snapshot: Option<&LiveSnapshot>) -> Element<'static, Message> {
        use crate::studio::{
            live_timing,
            timing_header::{self, Action},
        };
        let (average, compact) = (self.average, self.compact);
        let header = responsive(move |size| {
            let options = TimingOptions {
                width: size.width,
                average,
                compact,
            };
            timing_header::view(&timing_header::State::default(), &options).map(|action| {
                match action {
                    Action::OptionsSet(preference, value) => Message::Timing(preference, value),
                }
            })
        })
        .height(iced::Length::Shrink);
        live_timing::view(
            LiveTiming {
                current: snapshot.map(|state| self.timing(state)),
            },
            header.into(),
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn pacing_reports_delay_separately_from_confirmed_age_and_source_backlog() {
        let mut state = crate::view_model::test_support::screen_editing();
        let mut component = Component::default();
        component.set(Preference::Average, false);
        assert!(component.timing(&state).delay.is_none());
        let timing = &mut state.performance.timing;
        timing.pacing.frames = 5;
        timing.pacing.delayms = 41.67;
        timing.displayframesbehind = Some(11);
        timing.sourcetodisplay.latestms = Some(93.0);
        let rows = component.timing(&state);
        assert_eq!(rows.delay.as_deref(), Some("5 · 41.67 ms"));
        assert_eq!(rows.lag.amount, "11");
        assert_eq!(rows.total.amount, "93.00 ms");
    }

    #[test]
    fn timing_modes_preserve_zero_missing_samples_and_negative_budgets() {
        let metric = LiveTimingValue {
            latestms: Some(0.0),
            averagems: 2.5,
            samples: 2,
            latestestimated: false,
            averageestimated: false,
        };
        assert_eq!(duration(value(&metric, false)), "0.00 ms");
        assert_eq!(duration(value(&metric, true)), "2.50 ms");
        assert_eq!(duration(budget(Some(2.0), Some(4.0))), "-2.00 ms");
        assert_eq!(duration(budget(None, Some(0.0))), "—");
        assert!(Preference::stored(None));
        assert!(Preference::stored(Some("unreadable")));
        assert!(!Preference::stored(Some("false")));
        let mut component = Component::default();
        assert!(component.average && component.compact);
        component.set(Preference::Average, false);
        assert!(!component.average && component.compact);
    }
}
