use super::Message;
use crate::fluent_theme::{self, Element};
use crate::generated::{
    LiveHoldPhase, LivePerformance, LivePresentationStatus, LiveSnapshot, LiveSource,
    LiveTimingValue,
};
use crate::view::shared::{card_with_header, controls, identified, tooltip::passive};
use iced::widget::{column, container, responsive, row, text};
use iced::{Center, Fill, Length, Right};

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

fn fps(value: f64) -> String {
    if value > 0.0 {
        format!("{value:.1} FPS")
    } else {
        "—".into()
    }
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

fn line(
    label: &'static str,
    value: String,
    warning: bool,
    explanation: &'static str,
) -> Element<'static, Message> {
    let secondary = fluent_theme::SECONDARY_TEXT_SIZE;
    let mut amount = text(value).size(secondary).align_x(Right);
    if warning {
        amount = amount.style(fluent_theme::text_warning);
    }
    passive(
        row![text(label).size(secondary).width(Fill), amount]
            .spacing(5)
            .align_y(Center),
        text(explanation)
            .size(secondary)
            .width(Length::Shrink.max(290.0)),
    )
    .for_target(label)
    .into()
}

const ARRIVAL: &str = "Measured time between usable frame deliveries before rate caps, including skipped images. A capture card may repeat HDMI images; this is not a measurement of distinct HDMI frames.";
const DETECTOR: &str = "Wall time from the first crop starting its detector to the last crop finishing. Concurrent crops share one interval.";
const POST: &str = "Time from the last detector completion until the matching native image, decisions, assistance and drawing are ready.";
const BUDGET: &str = "Mean observed source interval minus elapsed time from availability of that image. Negative values are over budget.";

fn presentation_reason(status: LivePresentationStatus) -> &'static str {
    match status {
        LivePresentationStatus::Presented => {
            "Wayland confirmed the surface commit containing this image. The screen timestamp uses the capture clock."
        }
        LivePresentationStatus::Estimated => {
            "The compositor confirmed the image; its presentation time in the capture clock is estimated."
        }
        LivePresentationStatus::Discarded => "The compositor discarded the pending surface commit.",
        LivePresentationStatus::Unmatched => {
            "The surface commit could not be matched to this Live image."
        }
        LivePresentationStatus::UnsupportedClock => {
            "The compositor did not supply a timestamp in the capture clock domain."
        }
        LivePresentationStatus::Hidden => "The Live image is hidden.",
        LivePresentationStatus::Lost => {
            "Presentation observations were lost before they could be matched."
        }
        LivePresentationStatus::Waiting => "Waiting for matched Wayland presentation feedback.",
    }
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

    pub(super) fn view(&self, snapshot: Option<&LiveSnapshot>) -> Element<'static, Message> {
        let toggle = |id: &'static str, label: &'static str, checked, preference| {
            controls::toggle_cell(label, checked, true, move |next| {
                Message::Timing(preference, next)
            })
            .id(id)
            .width(Length::Shrink)
            .size(13)
            .spacing(3)
            .padding([5, 1])
            .text_size(fluent_theme::SECONDARY_TEXT_SIZE)
        };
        let (average, compact) = (self.average, self.compact);
        let header = responsive(move |size| -> Element<'static, Message> {
            let title = container(text("TTD").font(fluent_theme::HEADING_FONT).size(14))
                .id("live.ttd.title")
                .width(Fill);
            let preferences = row![
                toggle(
                    "live.ttd.average",
                    "2s update",
                    average,
                    Preference::Average
                ),
                toggle("live.ttd.compact", "Compact", compact, Preference::Compact)
            ]
            .spacing(4)
            .align_y(Center);
            if size.width < 200.0 {
                column![title, container(preferences).width(Fill).align_x(Right)]
                    .spacing(2)
                    .into()
            } else {
                row![title, preferences].spacing(4).align_y(Center).into()
            }
        })
        .height(Length::Shrink);
        let mut body = column![].spacing(5);
        let Some(snapshot) = snapshot else {
            return identified(
                "live.card.ttd",
                card_with_header(header, text("Start Live to measure frame timing")),
            );
        };
        if !snapshot.running
            && snapshot.capture.identity.session == 0
            && snapshot.completedframes == 0
        {
            body = body.push(text("Start Live to measure frame timing").size(12));
        } else if !snapshot.running {
            body = body.push(text("Stopped").size(12));
        } else if snapshot.hold == LiveHoldPhase::Held {
            body = body.push(text("Held").size(12));
        }
        let metrics = &snapshot.performance;
        let latest = &metrics.timing;
        let timing = latest;
        let selected = |m: &LiveTimingValue| value(m, self.average);
        let frame_period = if self.average {
            selected(&timing.between)
        } else {
            timing.meanintervalms
        };
        let current_reason = presentation_reason(latest.presentation);
        let estimated = |m: &LiveTimingValue| {
            if self.average {
                m.averageestimated
            } else {
                m.latestestimated
            }
        };
        let screen_available = if self.average {
            !latest.screenwindowincomplete
        } else {
            latest.displayframesbehind.is_some()
        };
        for (label, metric, explanation, is_budget) in [
            ("Time between frames", &timing.between, Some(ARRIVAL), false),
            (
                "Time before detect",
                &timing.before,
                Some(
                    "Time from source availability until preprocessing has finished for the first crop and its detector begins.",
                ),
                false,
            ),
            ("Time to detect", &timing.detector, Some(DETECTOR), false),
            ("Time to post process", &timing.post, Some(POST), false),
            ("Time to screen", &timing.screen, None, false),
            (
                "Frame budget post detect",
                &timing.sourcetodetector,
                Some(BUDGET),
                true,
            ),
            (
                "Frame budget post processing",
                &timing.sourcetoproduct,
                Some(BUDGET),
                true,
            ),
            (
                "Frame budget post display",
                &timing.sourcetodisplay,
                None,
                true,
            ),
        ] {
            let elapsed = if explanation.is_some() || screen_available {
                selected(metric)
            } else {
                None
            };
            let measure = if is_budget {
                budget(frame_period, elapsed)
            } else {
                elapsed
            };
            let mut displayed = duration(measure);
            if measure.is_some()
                && (estimated(metric) || (is_budget && self.average && estimated(&timing.between)))
            {
                displayed.insert_str(0, "≈ ");
            }
            let hint = match explanation {
                Some(_) if measure.is_none() && self.average => {
                    "No completed matching measurements in the last two-second interval."
                }
                Some(hint) => hint,
                None if self.average && latest.screenwindowincomplete => {
                    "Presentation observations were lost during this interval."
                }
                None if elapsed.is_none() => current_reason,
                None if estimated(metric) => presentation_reason(LivePresentationStatus::Estimated),
                None => presentation_reason(LivePresentationStatus::Presented),
            };
            body = body.push(line(
                label,
                displayed,
                is_budget && measure.is_some_and(|v| v < 0.0),
                hint,
            ));
        }
        body = body.push(line(
            "Display frames behind",
            latest
                .displayframesbehind
                .map_or_else(|| "—".into(), |n| n.to_string()),
            false,
            current_reason,
        ));
        if !self.compact {
            let metrics = if self.average && snapshot.running {
                self.detailed
                    .as_ref()
                    .map(|window| &window.metrics)
                    .unwrap_or(metrics)
            } else {
                metrics
            };
            body = body
                .push(crate::view::shared::card_section_divider())
                .push(identified(
                    "live.ttd.details",
                    text(format!("Last {} frames", metrics.windowsize)).size(12),
                ));
            for (label, rate) in [
                ("Initial decision", metrics.detectionfps),
                ("Producer ready", metrics.producerfps),
                ("Capture", metrics.capturefps),
            ] {
                body = body.push(line(
                    label,
                    fps(rate),
                    false,
                    "Rate of real completions. Capture and inference can overlap.",
                ));
            }
            for (label, ms, count, visible, hint) in [
                (
                    "Capture → GPU",
                    metrics.capturems,
                    metrics.capturesamples,
                    true,
                    "Source timestamp to completed GPU conversion.",
                ),
                (
                    "Source → host",
                    metrics.sourcems,
                    metrics.sourcesamples,
                    snapshot.capture.source == LiveSource::VideoDevice,
                    "Source timestamp to driver delivery.",
                ),
                (
                    "Host → GPU",
                    metrics.uploadms,
                    metrics.uploadsamples,
                    snapshot.capture.source == LiveSource::VideoDevice,
                    "Driver delivery through upload, conversion and completion dispatch.",
                ),
                (
                    "Model inference",
                    metrics.inferencems,
                    metrics.inferencesamples,
                    true,
                    "Complete provider work including input and output processing.",
                ),
                (
                    "Source → initial decision",
                    metrics.totalms,
                    metrics.totalsamples,
                    true,
                    "Source timestamp to initial decisions.",
                ),
                (
                    "Source → producer ready",
                    metrics.producerms,
                    metrics.producersamples,
                    true,
                    "Source timestamp to committed native pixels and matching analysis.",
                ),
            ] {
                if visible {
                    body = body.push(line(
                        label,
                        duration((count > 0).then_some(ms)),
                        false,
                        hint,
                    ));
                }
            }
            let rate = &snapshot.capture.cadence.negotiated;
            body = body.push(line(
                "Negotiated frame period",
                duration(
                    (rate.numerator > 0 && rate.denominator > 0)
                        .then(|| 1000.0 * f64::from(rate.denominator) / f64::from(rate.numerator)),
                ),
                false,
                "Period agreed with the source.",
            ));
            for (label, count) in [
                (
                    "Consumer drops",
                    metrics
                        .capturedropped
                        .saturating_add(metrics.ingressdropped)
                        .saturating_add(metrics.modeldropped),
                ),
                ("Capture drops", metrics.capturedropped),
                ("GPU drops", metrics.ingressdropped),
                ("Model drops", metrics.modeldropped),
            ] {
                body = body.push(line(
                    label,
                    count.to_string(),
                    false,
                    "Drops since Start. FPS-cap skips are excluded.",
                ));
            }
            if metrics.capturesamples == 0 {
                body = body.push(text("Capture timing needs a source timestamp.").size(12));
            }
        }
        identified("live.card.ttd", card_with_header(header, body))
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
