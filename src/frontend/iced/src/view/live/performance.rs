use crate::fluent_theme::Element;
use crate::generated::{LiveSnapshot, LiveSource};
use crate::view::shared::{card, identified, status_text};
use iced::widget::{column, text};

fn duration(ms: f64, samples: u32) -> String {
    if samples == 0 {
        "—".to_owned()
    } else {
        format!("{ms:.2} ms")
    }
}

fn fps(value: f64) -> String {
    if value > 0.0 {
        format!("{value:.1} FPS")
    } else {
        "—".to_owned()
    }
}

pub(super) fn view<'a, Message: 'a>(snapshot: Option<&LiveSnapshot>) -> Element<'a, Message> {
    let Some(snapshot) =
        snapshot.filter(|s| s.running || s.capture.identity.session != 0 || s.completedframes != 0)
    else {
        return identified(
            "live.card.ttd",
            card("TTD", "", status_text("Start Live to measure frame timing")),
        );
    };
    let metrics = &snapshot.performance;
    let period = {
        let rate = &snapshot.capture.cadence.negotiated;
        (rate.numerator > 0 && rate.denominator > 0)
            .then(|| 1000.0 * f64::from(rate.denominator) / f64::from(rate.numerator))
    };
    let period = period.map_or_else(
        || "Negotiated frame period · —".to_owned(),
        |ms| format!("Negotiated frame period · {ms:.2} ms"),
    );
    let dropped = metrics.capturedropped + metrics.ingressdropped + metrics.modeldropped;
    identified("live.card.ttd", crate::view::shared::tooltip::passive(card(
        "TTD",
        "",
        column![
            status_text(format!("Last {} frames", metrics.windowsize)),
            status_text(format!("Initial decision · {}", fps(metrics.detectionfps))),
            status_text(format!("Producer ready · {}", fps(metrics.producerfps))),
            status_text(format!("Capture · {}", fps(metrics.capturefps))),
            status_text(format!("Capture → GPU · {}", duration(metrics.capturems, metrics.capturesamples))),
            (snapshot.capture.source == LiveSource::VideoDevice).then(|| status_text(format!("Source → host · {}", duration(metrics.sourcems, metrics.sourcesamples)))),
            (snapshot.capture.source == LiveSource::VideoDevice).then(|| status_text(format!("Host → GPU · {}", duration(metrics.uploadms, metrics.uploadsamples)))),
            status_text(format!("Model inference · {}", duration(metrics.inferencems, metrics.inferencesamples))),
            status_text(format!("Source → initial decision · {}", duration(metrics.totalms, metrics.totalsamples))),
            status_text(format!("Source → producer ready · {}", duration(metrics.producerms, metrics.producersamples))),
            status_text(period),
            status_text(format!("Consumer drops · {dropped}")),
            status_text(format!("Capture {} · GPU {} · Model {}", metrics.capturedropped, metrics.ingressdropped, metrics.modeldropped)),
            status_text("Drops since Start"),
            (metrics.capturesamples == 0).then(|| status_text("Capture timing needs a source timestamp.")),
        ].spacing(6),
    ), text("FPS measures completed frames over the last 15 completions. Capture and inference overlap, so FPS is independent of total latency. Source → host includes driver delivery. Host → GPU includes scheduling, upload, conversion and completion callback dispatch. Producer ready ends when native pixels and matching analysis are committed. FPS-cap skips are excluded from drops.").width(320)))
}

#[cfg(test)]
mod tests {
    use super::{duration, fps};

    #[test]
    fn producer_measurements_show_only_available_intervals_and_source_ages() {
        assert_eq!(fps(0.0), "—");
        assert_eq!(duration(0.0, 0), "—");
        assert_eq!(duration(1.25, 1), "1.25 ms");
        assert_eq!(fps(25.0), "25.0 FPS");
    }
}
