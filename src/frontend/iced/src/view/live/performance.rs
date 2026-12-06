use crate::fluent_theme::Element;
use crate::generated::{LiveSnapshot, LiveSource};
use crate::view::shared::{card, identified, status_text};
use iced::widget::{column, text, tooltip};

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
    let Some(snapshot) = snapshot else {
        return identified(
            "live.card.ttd",
            card("TTD", "Live pipeline", status_text("Waiting for capture")),
        );
    };
    let metrics = &snapshot.performance;
    let budget = {
        let rate = &snapshot.capture.cadence.negotiated;
        (rate.numerator > 0 && rate.denominator > 0)
            .then(|| 1000.0 * f64::from(rate.denominator) / f64::from(rate.numerator))
    };
    let comparison = budget.map_or_else(
        || "Frame budget · waiting for source".to_owned(),
        |ms| {
            let status = if metrics.totalsamples == 0 {
                ""
            } else if metrics.totalms <= ms {
                " · within budget"
            } else {
                " · over budget"
            };
            format!("Frame budget · {ms:.2} ms{status}")
        },
    );
    let dropped = metrics.capturedropped + metrics.ingressdropped + metrics.modeldropped;
    identified("live.card.ttd", tooltip(card(
        "TTD",
        "Live pipeline",
        column![
            status_text(format!("Last {} frames", metrics.windowsize)),
            status_text(format!("Detection · {}", fps(metrics.detectionfps))),
            status_text(format!("Capture · {}", fps(metrics.capturefps))),
            status_text(format!("Capture → GPU · {}", duration(metrics.capturems, metrics.capturesamples))),
            (snapshot.capture.source == LiveSource::VideoDevice).then(|| status_text(format!("Source → host · {}", duration(metrics.sourcems, metrics.sourcesamples)))),
            (snapshot.capture.source == LiveSource::VideoDevice).then(|| status_text(format!("Host → GPU · {}", duration(metrics.uploadms, metrics.uploadsamples)))),
            status_text(format!("Model inference · {}", duration(metrics.inferencems, metrics.inferencesamples))),
            status_text(format!("Total detection · {}", duration(metrics.totalms, metrics.totalsamples))),
            status_text(comparison),
            status_text(format!("Consumer drops · {dropped}")),
            status_text(format!("Capture {} · GPU {} · Model {}", metrics.capturedropped, metrics.ingressdropped, metrics.modeldropped)),
            status_text("Drops since Start"),
            (metrics.capturesamples == 0).then(|| status_text("Capture timing needs a source timestamp.")),
        ].spacing(6),
    ), text("FPS measures completed frames over the last 15 completions. Capture and inference overlap, so FPS is independent of total latency. Source → host includes driver delivery; Host → GPU includes scheduling, upload, conversion and completion callback dispatch. Total ends at completed detection, before display. FPS-cap skips are excluded from drops.").width(320), tooltip::Position::Left))
}
