use super::Message;
use crate::fluent_theme::Element;
use crate::generated::{LivePerformance, LivePresentationStatus, LiveSnapshot, LiveTimingValue};
use iced::widget::responsive;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Preference {
    Average,
    Compact,
}

impl Preference {
    #[cfg(target_arch = "wasm32")]
    fn key(self) -> &'static str {
        match self {
            Self::Average => "mmltk.live.ttd.average",
            Self::Compact => "mmltk.live.ttd.compact",
        }
    }

    fn stored(value: Option<&str>) -> bool {
        value.and_then(|v| v.parse().ok()).unwrap_or(true)
    }

    fn load(self) -> bool {
        #[cfg(target_arch = "wasm32")]
        if let Some(value) = storage().and_then(|s| s.get_item(self.key()).ok().flatten()) {
            return Self::stored(Some(&value));
        }
        Self::stored(None)
    }
}

#[cfg(target_arch = "wasm32")]
fn storage() -> Option<web_sys::Storage> {
    web_sys::window()?.local_storage().ok().flatten()
}

struct DetailedWindow {
    physical_generation: u64,
    model_generation: u64,
    crop: crate::generated::VisualRegion,
    metrics: LivePerformance,
}

pub(super) struct Component {
    average: bool,
    compact: bool,
    detailed: Option<DetailedWindow>,
}

impl Default for Component {
    fn default() -> Self {
        Self {
            average: Preference::Average.load(),
            compact: Preference::Compact.load(),
            detailed: None,
        }
    }
}

fn duration(ms: Option<f64>) -> String {
    ms.map_or_else(|| "—".into(), |ms| format!("{ms:.2} ms"))
}

fn value(metric: &LiveTimingValue, average: bool) -> Option<f64> {
    if average {
        (metric.samples > 0).then_some(metric.averagems)
    } else {
        metric.latestms
    }
}

fn budget(period: Option<f64>, elapsed: Option<f64>) -> Option<f64> {
    period
        .zip(elapsed)
        .map(|(period, elapsed)| period - elapsed)
}

pub(crate) struct TimingOptions {
    pub(crate) width: f32,
    pub(crate) average: bool,
    pub(crate) compact: bool,
}

impl crate::studio::Page for TimingOptions {
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Live;
}

pub(crate) struct Reading {
    pub(crate) amount: String,
    pub(crate) state: ReadingState,
}

#[derive(Clone, Copy)]
pub(crate) struct ReadingState {
    pub(crate) negative: bool,
    pub(crate) incomplete: bool,
    pub(crate) status: LivePresentationStatus,
}

pub(crate) struct LiveTiming<'a> {
    pub(crate) current: Option<FrameTiming<'a>>,
}

pub(crate) struct FrameTiming<'a> {
    pub(crate) snapshot: &'a LiveSnapshot,
    pub(crate) between: Reading,
    pub(crate) before: Reading,
    pub(crate) detector: Reading,
    pub(crate) post: Reading,
    pub(crate) screen: Reading,
    pub(crate) detect_budget: Reading,
    pub(crate) processing_budget: Reading,
    pub(crate) screen_budget: Reading,
    pub(crate) lag: Reading,
    pub(crate) details: Option<Details<'a>>,
}

pub(crate) struct Details<'a> {
    pub(crate) metrics: &'a LivePerformance,
    pub(crate) period: String,
    pub(crate) dropped: u64,
}

impl Component {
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
