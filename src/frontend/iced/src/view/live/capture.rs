use super::{
    Component, Message, VIDEO_DEVICE_ID, parse_rate, rate_label, video_devices::VideoOptions,
};
use crate::fluent_theme::{Element, Theme};
use crate::generated::{
    self, FeatureId, InferenceArtifactKind, LiveCaptureFacts, LiveModelPhase, LiveSource,
    LiveViewState, SettingsLeafConstraint, SourceRate,
};
use crate::view::shared::Choices;
use crate::view_model::ApplicationModel;
use iced::widget::canvas;
use iced::{Color, Point, Rectangle, Size, mouse};
use std::cell::RefCell;

/// One capture rate choice with a formatted label.
pub(crate) struct Rate {
    /// Rational frames per second, using zero for automatic selection.
    pub(crate) rate: SourceRate,
    /// Compact frame rate text, empty for automatic mode.
    pub(crate) label: String,
    /// The current cap equals this rate by rational comparison.
    pub(crate) selected: bool,
}

impl Rate {
    /// Compare rates by cross multiplication and select automatic when uncapped.
    fn new(rate: SourceRate, cap: Option<&SourceRate>) -> Self {
        let selected = cap.map_or(rate.numerator == 0, |cap| {
            u64::from(cap.numerator) * u64::from(rate.denominator)
                == u64::from(rate.numerator) * u64::from(cap.denominator)
        });
        let label = if rate.numerator > 0 {
            rate_label(&rate)
        } else {
            String::new()
        };
        Self {
            rate,
            label,
            selected,
        }
    }
}

/// Source, pairing, cadence and model controls for live capture.
pub(crate) struct LiveCapture<'a> {
    /// Generated source choices with the active source marked.
    pub(crate) sources: Choices<LiveSource>,
    /// The selected source captures the desktop.
    pub(crate) screen: bool,
    /// The selected source receives camera frames from a phone.
    pub(crate) phone: bool,
    /// Pairing or certificate URL without the private pairing fragment.
    pub(crate) phone_address: Option<String>,
    /// Allow switching pairing views when a fragment is present.
    pub(crate) toggle: bool,
    /// Show certificate installation instead of camera pairing.
    pub(crate) certificate: bool,
    /// Certificate fingerprint text grouped into blocks of eight bytes for comparison.
    pub(crate) fingerprint: String,
    /// Pairing fragment borrowed from the phone link when present.
    pub(crate) phone_code: &'a str,
    /// Stable control identity for choosing the input device.
    pub(crate) video_id: &'static str,
    /// Device choices shown only for video capture.
    pub(crate) video: Option<VideoOptions<'a>>,
    /// A stopped capture with installed editable settings may change source.
    pub(crate) selectable: bool,
    /// The Live workflow currently owns a running operation.
    pub(crate) active: bool,
    /// Capture settings may be edited.
    pub(crate) editable: bool,
    /// Uncapped rate represented by zero over one.
    pub(crate) automatic: Rate,
    /// Full source cadence when a positive rate is known.
    pub(crate) full: Option<Rate>,
    /// Half cadence when doubling the source denominator fits.
    pub(crate) half: Option<Rate>,
    /// Formatted nonzero draft limit in frames per second.
    pub(crate) cap: Option<String>,
    /// Formatted negotiated cadence when the source reports a positive rate.
    pub(crate) negotiated: Option<String>,
    /// Uncommitted custom rate spelling borrowed from the editor.
    pub(crate) custom: &'a str,
    /// The custom rate parses successfully and editing is enabled.
    pub(crate) apply: bool,
    /// Running capture facts if a session exists.
    pub(crate) current: Option<&'a LiveCaptureFacts>,
    /// Capture facts once a positive source width is known.
    pub(crate) sized: Option<&'a LiveCaptureFacts>,
    /// Frames per second derived from a positive sampled mean interframe interval.
    pub(crate) delivered: Option<f64>,
    /// Model execution is enabled in the draft.
    pub(crate) analysis: bool,
    /// Projected model choices available for the selected source.
    pub(crate) slots: Option<&'a super::slots::Slots<'a>>,
}

impl crate::studio::Page for LiveCapture<'_> {
    /// Associate capture setup controls with Live.
    const FEATURE: FeatureId = FeatureId::Live;
}

impl Component {
    /// Separate the phone pairing code from its displayed address and use a fragment-free QR link
    /// for certificate installation.
    pub(super) fn capture(
        &self,
        model: &ApplicationModel,
        draft: Option<&LiveViewState>,
        current: Option<&LiveCaptureFacts>,
        editable: bool,
        active: bool,
        slots: Option<&super::slots::Slots<'_>>,
    ) -> Element<'static, Message> {
        use crate::studio::live_capture::{self, Action};
        let source = current
            .map(|c| &c.cadence.source)
            .filter(|rate| rate.numerator > 0);
        let cap = draft
            .map(|settings| &settings.ratecap)
            .filter(|rate| rate.numerator > 0);
        let present = |rate| Rate::new(rate, cap);
        let half = source.and_then(|rate| {
            Some(present(SourceRate {
                numerator: rate.numerator,
                denominator: rate.denominator.checked_mul(2)?,
            }))
        });
        let custom = parse_rate(&self.custom_rate).filter(|_| editable);
        let link = current
            .filter(|c| c.source == LiveSource::Phone && c.sourceextent.width == 0)
            .map_or("", |c| c.phonepairing.as_str());
        let pairing = link.split_once('#');
        // Only the camera QR contains the pairing fragment.
        let certificate = self.phone_certificate;
        let address = pairing.map(|(url, _)| {
            if certificate {
                url.replace("https://", "http://")
                    .replace("/phone", "/ca.cer")
            } else {
                url.to_owned()
            }
        });
        let qr = canvas(PairingCode(if certificate {
            address.clone().unwrap_or_default()
        } else {
            link.to_owned()
        }))
        .width(176)
        .height(176);
        let capture = LiveCapture {
            sources: Choices::new(generated::LIVE_SOURCE_VALUES, Some(self.source)),
            screen: self.source == LiveSource::Screen,
            phone: self.source == LiveSource::Phone,
            toggle: pairing.is_some(),
            phone_address: address,
            certificate,
            fingerprint: current
                .filter(|_| certificate)
                .map(|c| {
                    c.phonefingerprint
                        .as_bytes()
                        .chunks(8)
                        .filter_map(|s| std::str::from_utf8(s).ok())
                        .collect::<Vec<_>>()
                        .join(" ")
                })
                .unwrap_or_default(),
            phone_code: pairing.map_or("", |(_, code)| code),
            video_id: VIDEO_DEVICE_ID,
            video: (self.source == LiveSource::VideoDevice).then(|| {
                VideoOptions::new(
                    model,
                    draft.map(|live| live.videodevicepath.as_str()),
                    current.filter(|capture| capture.source == LiveSource::VideoDevice),
                    editable && !active,
                )
            }),
            selectable: editable && !active && model.live_snapshot.is_some(),
            active,
            editable,
            automatic: present(SourceRate {
                numerator: 0,
                denominator: 1,
            }),
            full: source.cloned().map(present),
            half,
            cap: cap.map(rate_label),
            negotiated: current
                .map(|c| &c.cadence.negotiated)
                .filter(|rate| rate.numerator > 0)
                .map(rate_label),
            custom: &self.custom_rate,
            apply: custom.is_some(),
            current,
            sized: current.filter(|capture| capture.sourceextent.width > 0),
            delivered: model.live_snapshot.as_ref().and_then(|state| {
                let between = &state.performance.timing.between;
                (between.samples > 0 && between.averagems > 0.0).then(|| 1000.0 / between.averagems)
            }),
            analysis: draft.is_some_and(|settings| settings.enablemodel),
            slots,
        };
        let revision = model.settings_snapshot.as_ref().map_or(0, |s| s.revision);
        live_capture::view(&live_capture::State::default(), &capture, qr.into()).map(
            move |action| match action {
                Action::CaptureSource(source) => Message::Source(source),
                Action::CaptureToggle => Message::TogglePhoneCertificate,
                Action::VideoRefresh => Message::RefreshDevices,
                Action::VideoSelect(path, _selected) => Message::VideoDevice(path),
                Action::CaptureRate(rate) => Message::Rate(rate),
                Action::CaptureCustom(text) => Message::CustomRate(text),
                Action::CaptureApply => {
                    Message::Rate(custom.clone().expect("available custom rate"))
                }
                Action::CaptureAnalysis(value) => Message::AnalysisChanged(value),
                Action::CaptureSlot(operation, slot) => Message::Slot(generated::LiveSlotRequest {
                    operation,
                    slot,
                    revision,
                }),
            },
        )
    }
}

/// Draws a phone pairing link or certificate address as a QR code.
struct PairingCode(
    /// Encoded URL retained for the canvas lifetime.
    String,
);

impl<M> canvas::Program<M, Theme> for PairingCode {
    /// Cache geometry alongside the previous URL to invalidate changed codes.
    type State = (canvas::Cache, RefCell<String>);

    /// Center whole-pixel QR modules and leave the canvas empty if encoding fails.
    fn draw(
        &self,
        (cache, previous): &Self::State,
        renderer: &iced::Renderer,
        _: &Theme,
        bounds: Rectangle,
        _: mouse::Cursor,
    ) -> Vec<canvas::Geometry> {
        if *previous.borrow() != self.0 {
            previous.borrow_mut().clone_from(&self.0);
            cache.clear();
        }
        vec![cache.draw(renderer, bounds.size(), |frame| {
            let Ok(code) = qrcode::QrCode::new(self.0.as_bytes()) else {
                return;
            };
            let count = code.width();
            let size = (bounds.width.min(bounds.height) / (count + 8) as f32).floor();
            let margin = ((bounds.width - count as f32 * size) / 2.0).floor();
            frame.fill_rectangle(Point::ORIGIN, bounds.size(), Color::WHITE);
            for y in 0..count {
                for x in 0..count {
                    if code[(x, y)] == qrcode::Color::Dark {
                        let p = Point::new(margin + x as f32 * size, margin + y as f32 * size);
                        frame.fill_rectangle(p, Size::new(size, size), Color::BLACK);
                    }
                }
            }
        })]
    }
}

/// Execution and display controls for the selected model slot.
pub(crate) struct LiveEngine<'a> {
    /// Artifact choices with the draft engine selected.
    pub(crate) engines: Choices<InferenceArtifactKind>,
    /// Selected slot number or zero without a draft.
    pub(crate) slot: u32,
    /// Permit changes to the engine and related settings.
    pub(crate) editable: bool,
    /// A live capture session is running.
    pub(crate) running: bool,
    /// The active session has requested cancellation.
    pub(crate) stopping: bool,
    /// Selected slot’s model status, defaulting to disabled.
    pub(crate) phase: LiveModelPhase,
    /// Current progress text borrowed from the selected slot.
    pub(crate) activity: &'a str,
    /// Draft display threshold or the generated Live default.
    pub(crate) confidence: f32,
    /// Native bounds and identity for the confidence control.
    pub(crate) limit: SettingsLeafConstraint,
}

impl crate::studio::Page for LiveEngine<'_> {
    /// Bind the engine settings template to Live.
    const FEATURE: FeatureId = FeatureId::Live;
}

/// Attach the current slot target to engine and deployment actions, suppressing those without a
/// target.
pub(super) fn engine<'a>(
    model: &ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
    editable: bool,
    deployment: Element<'a, crate::view::shared::deployment::Message>,
) -> Element<'a, Message> {
    use crate::studio::live_engine::{self, Action};
    let draft = settings.draft.as_ref().map(|draft| &draft.workflows.live);
    let target = settings.live_slot_target().cloned();
    let running = model.live_snapshot.as_ref().filter(|s| s.running);
    let slot = draft.map_or(0, |s| s.slot);
    let status = running.and_then(|s| s.modelslots.iter().find(|state| state.slot == slot));
    let engine = LiveEngine {
        slot,
        engines: Choices::new(
            generated::INFERENCE_ARTIFACT_KIND_VALUES,
            draft.map(|s| s.engine),
        ),
        editable,
        running: running.is_some(),
        stopping: running.is_some_and(|s| s.cancellationrequested),
        phase: status.map_or(LiveModelPhase::Disabled, |s| s.phase),
        activity: status.map_or("", |s| s.progress.activity.as_str()),
        confidence: draft.map_or_else(
            || {
                generated::default_workflowslivedisplayconfidence()
                    .expect("native Live confidence default")
            },
            |s| s.display.confidence,
        ),
        limit: generated::constraint_workflowslivedisplayconfidence(),
    };
    live_engine::view(&live_engine::State::default(), &engine, deployment).map_local(
        move |action| {
            Some(match action {
                Action::ModelDeployment(value) => Message::Deployment(target.clone()?, value),
                Action::ModelEngine(choice) => Message::Engine(target.clone()?, choice),
                Action::ModelConfidence(value) => Message::Confidence(value),
            })
        },
    )
}
