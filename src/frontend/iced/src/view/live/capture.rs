use super::{
    Component, Message, VIDEO_DEVICE_ID, parse_rate, rate_label, video_devices::VideoOptions,
};
use crate::fluent_theme::Element;
use crate::generated::{
    self, FeatureId, InferenceArtifactKind, LiveCaptureFacts, LiveModelPhase, LiveSource,
    LiveViewState, SettingsLeafConstraint, SourceRate,
};
use crate::view::shared::Choices;
use crate::view_model::ApplicationModel;

pub(crate) struct Rate {
    pub(crate) rate: SourceRate,
    pub(crate) label: String,
    pub(crate) selected: bool,
}

impl Rate {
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

pub(crate) struct LiveCapture<'a> {
    pub(crate) sources: Choices<LiveSource>,
    pub(crate) screen: bool,
    pub(crate) video_id: &'static str,
    pub(crate) video: Option<VideoOptions<'a>>,
    pub(crate) selectable: bool,
    pub(crate) active: bool,
    pub(crate) editable: bool,
    pub(crate) automatic: Rate,
    pub(crate) full: Option<Rate>,
    pub(crate) half: Option<Rate>,
    pub(crate) cap: Option<String>,
    pub(crate) negotiated: Option<String>,
    pub(crate) custom: &'a str,
    pub(crate) apply: bool,
    pub(crate) current: Option<&'a LiveCaptureFacts>,
    pub(crate) sized: Option<&'a LiveCaptureFacts>,
    pub(crate) delivered: Option<f64>,
    pub(crate) analysis: bool,
}

impl crate::studio::Page for LiveCapture<'_> {
    const FEATURE: FeatureId = FeatureId::Live;
}

impl Component {
    pub(super) fn capture(
        &self,
        model: &ApplicationModel,
        draft: Option<&LiveViewState>,
        current: Option<&LiveCaptureFacts>,
        editable: bool,
        active: bool,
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
        let capture = LiveCapture {
            sources: Choices::new(generated::LIVE_SOURCE_VALUES, Some(self.source)),
            screen: self.source == LiveSource::Screen,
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
        };
        live_capture::view(&live_capture::State::default(), &capture).map(
            move |action| match action {
                Action::CaptureSource(source) => Message::Source(source),
                Action::VideoRefresh => Message::RefreshDevices,
                Action::VideoSelect(path, _selected) => Message::VideoDevice(path),
                Action::CaptureRate(rate) => Message::Rate(rate),
                Action::CaptureCustom(text) => Message::CustomRate(text),
                Action::CaptureApply => {
                    Message::Rate(custom.clone().expect("available custom rate"))
                }
                Action::CaptureAnalysis(value) => Message::AnalysisChanged(value),
            },
        )
    }
}

pub(crate) struct LiveEngine<'a> {
    pub(crate) engines: Choices<InferenceArtifactKind>,
    pub(crate) editable: bool,
    pub(crate) running: bool,
    pub(crate) stopping: bool,
    pub(crate) phase: LiveModelPhase,
    pub(crate) activity: &'a str,
    pub(crate) confidence: f32,
    pub(crate) limit: SettingsLeafConstraint,
}

impl crate::studio::Page for LiveEngine<'_> {
    const FEATURE: FeatureId = FeatureId::Live;
}

pub(super) fn engine<'a>(
    model: &ApplicationModel,
    draft: Option<&LiveViewState>,
    editable: bool,
    deployment: Element<'a, crate::view::shared::deployment::Message>,
) -> Element<'a, Message> {
    use crate::studio::live_engine::{self, Action};
    let running = model.live_snapshot.as_ref().filter(|s| s.running);
    let engine = LiveEngine {
        engines: Choices::new(
            generated::INFERENCE_ARTIFACT_KIND_VALUES,
            draft.map(|s| s.engine),
        ),
        editable,
        running: running.is_some(),
        stopping: running.is_some_and(|s| s.cancellationrequested),
        phase: running.map_or(LiveModelPhase::Disabled, |s| s.modelphase),
        activity: running.map_or("", |s| s.modelprogress.activity.as_str()),
        confidence: draft.map_or_else(
            || {
                generated::default_workflowslivedisplayconfidence()
                    .expect("native Live confidence default")
            },
            |s| s.display.confidence,
        ),
        limit: generated::constraint_workflowslivedisplayconfidence(),
    };
    live_engine::view(&live_engine::State::default(), &engine, deployment).map(
        |action| match action {
            Action::ModelDeployment(value) => Message::Deployment(value),
            Action::ModelEngine(choice) => Message::Engine(choice),
            Action::ModelConfidence(value) => Message::Confidence(value),
        },
    )
}
