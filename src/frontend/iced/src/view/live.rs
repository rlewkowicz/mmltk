mod assist;
pub(crate) mod classes;
mod crop_editor;
mod performance;
mod regions;
mod samples;
pub(crate) mod video_devices;
pub use crop_editor::Edit as CropEdit;

use crate::fluent_theme::Element;
use crate::generated::{ApplicationIntentEndpoint, LiveCaptureMode, LiveSource};
use crate::generated::{
    InferenceArtifactKind, LiveModelPhase, ModelSelectionSource, ModelTask, SourceRate,
};
use crate::presentation_surface::{self, Surface};
use crate::view::shared::status_text;
use crate::view::workflow::overlay_controls;
use crate::view_model::{ApplicationModel, LiveDraw};
use iced::widget::{button, column, container, row};

pub(crate) const VIDEO_DEVICE_ID: &str = "live.source.video_device";

pub(crate) fn ready_model<'a>(
    snapshot: &'a crate::generated::LiveSnapshot,
    settings: &crate::generated::GuiSettingsState,
) -> Option<&'a crate::generated::LiveReadyModel> {
    let live = &settings.workflows.live;
    let ready = snapshot.admittedmodel.as_ref()?;
    (snapshot.running
        && !snapshot.cancellationrequested
        && snapshot.modelphase == LiveModelPhase::Ready
        && live.enablemodel
        && ready.model.engine == live.engine
        && crate::generated::project_model_settings(settings, crate::generated::FeatureId::Live)
            .as_ref()
            == Some(&ready.model.selection))
    .then_some(ready)
}

fn rate_label(rate: &SourceRate) -> String {
    let fps = f64::from(rate.numerator) / f64::from(rate.denominator);
    if fps > 0.0 && fps < 0.01 {
        return "<0.01 fps".into();
    }
    let rounded = format!("{fps:.2}");
    format!(
        "{} fps",
        rounded.trim_end_matches('0').trim_end_matches('.')
    )
}

fn parse_rate(text: &str) -> Option<SourceRate> {
    let text = text.trim();
    let (numerator, denominator) = if let Some((n, d)) = text.split_once('/') {
        (n.trim().parse().ok()?, d.trim().parse().ok()?)
    } else if let Some((whole, fraction)) = text.split_once('.') {
        if fraction.is_empty() || !fraction.bytes().all(|c| c.is_ascii_digit()) {
            return None;
        }
        let denominator = 10u32.checked_pow(fraction.len().try_into().ok()?)?;
        let integer = if whole.is_empty() {
            0
        } else {
            whole.parse::<u32>().ok()?
        };
        let numerator = integer
            .checked_mul(denominator)?
            .checked_add(fraction.parse().ok()?)?;
        (numerator, denominator)
    } else {
        (text.parse().ok()?, 1)
    };
    (numerator > 0 && denominator > 0).then_some(SourceRate {
        numerator,
        denominator,
    })
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Panel {
    #[default]
    Classes,
    Regions,
    Assist,
    Samples,
}

#[derive(Debug, Clone)]
pub enum Command {
    StartCollection,
    StopCollection,
    Hold(Option<crate::generated::VisualFrame>),
    Resume,
    Keep(crate::generated::VisualFrame),
    AssistClick(
        crate::generated::LiveAssistClick,
        u64,
        crate::generated::LiveSpatialBinding,
    ),
}

#[derive(Debug, Clone)]
pub enum Message {
    Panel(Panel),
    Policy(classes::Edit),
    Region(regions::Action),
    Assist(assist::Action),
    AssistLayer(u32, assist::Action),
    SampleEdit(samples::Edit),
    Command(Command),
    Dialog(u64),
    ImageGesture {
        panel: Panel,
        mapping: Option<(
            crate::generated::LiveSpatialBinding,
            crate::generated::VisualFrame,
        )>,
        begin: bool,
        gesture: presentation_surface::SurfaceGesture,
    },
    Refine(crate::generated::AnnotationRefineRequest),
    Product(crate::view::image_viewer::ProductAction),
    Model(crate::view::workflow::model_card::Message),
    Source(LiveSource),
    Gpu(crate::view::workflow::gpu::Message),
    VideoDevice(String),
    RefreshDevices,
    BeginCrop,
    UndoCrop,
    Crop(crate::generated::LiveGeometryIdentity, CropEdit),
    CancelCrop,
    AnalysisChanged(bool),
    Engine(InferenceArtifactKind),
    Rate(SourceRate),
    CustomRate(String),
    Confidence(f32),
    Overlay(overlay_controls::Message),
    Uncertainty(bool),
    StartRequested,
    StopRequested,
    Workspace(crate::view::workspace::Message),
}

#[derive(Debug, Clone)]
pub enum Outcome {
    PolicyQueued,
    PreviewQueued,
    Command(Command),
    Dialog(u64),
    Refine(crate::generated::AnnotationRefineRequest),
    RefreshDevices,
    BeginCrop,
    UndoCrop,
    Apply(crate::generated::LiveCrop),
    CancelCrop,
    Product(crate::view::image_viewer::ProductAction),
    Model(crate::view::workflow::model_card::Outcome),
    StartRequested,
    StopRequested,
    // CLEANUP-IGNORE: Separate pages own their message type, input binding and child state; the match crosses that ownership boilerplate and a view signature.
    SettingsEdited(crate::view::settings::EditSchedule),
}

#[derive(Default)]
struct DeferredAssist {
    context: Option<(u64, u64)>,
    reserves_policy: bool,
    last_slider: Option<assist::Slider>,
    actions: std::collections::VecDeque<(Option<u32>, assist::Action)>,
}

impl DeferredAssist {
    fn context(model: &ApplicationModel) -> Option<(u64, u64)> {
        Some((
            model.live_snapshot.as_ref()?.heldselection,
            model.settings_snapshot.as_ref()?.livepolicyversion,
        ))
    }

    fn clear(&mut self) {
        self.actions.clear();
        self.context = None;
        self.reserves_policy = false;
        self.last_slider = None;
    }

    fn push(
        &mut self,
        context: (u64, u64),
        owner: Option<u32>,
        action: assist::Action,
        policy: &crate::generated::LiveDetectionPolicy,
    ) {
        if self.context != Some(context) {
            self.clear();
            self.context = Some(context);
        }
        self.reserves_policy |= action.reserves_policy(owner, policy);
        let slider = action.slider(owner);
        if slider.is_some() && slider == self.last_slider {
            self.actions.pop_back();
        }
        self.last_slider = slider;
        self.actions.push_back((owner, action));
    }
}

pub struct Component {
    panel: Panel,
    deferred_assist: DeferredAssist,
    assist_dirty: bool,
    policy: classes::Draft,
    regions: regions::Editor,
    assist: assist::Editor,
    source: LiveSource,
    custom_rate: String,
    editor: Option<crop_editor::Editor>,
    pub(crate) input: crate::workspace_input::Binding,
    model_card: crate::view::workflow::model_card::Component,
}

impl Default for Component {
    fn default() -> Self {
        Self {
            panel: Default::default(),
            deferred_assist: Default::default(),
            assist_dirty: false,
            policy: Default::default(),
            regions: Default::default(),
            assist: Default::default(),
            source: crate::generated::default_request_liveStartsource()
                .expect("generated Live source default"),
            custom_rate: String::new(),
            editor: None,
            input: Default::default(),
            model_card: crate::view::workflow::model_card::Component::new(
                crate::generated::FeatureId::Live,
            ),
        }
    }
}
// CLEANUP-IGNORE: Live owns its direct page view, input binding and Live model-card state.
impl Component {
    pub(crate) fn source(&self) -> LiveSource {
        self.source
    }

    pub(crate) fn discard_crop(&mut self) {
        self.editor = None;
    }

    pub(crate) fn displayed_policy<'a>(
        &'a self,
        live: &'a crate::generated::LiveViewState,
    ) -> &'a crate::generated::LiveDetectionPolicy {
        self.policy.policy(live)
    }
    pub(crate) fn edit_pending(&self) -> bool {
        self.policy.pending()
    }
    fn editing_assist(&self, model: &ApplicationModel) -> bool {
        self.assist_dirty
            || self.deferred_assist.reserves_policy
                && self.deferred_assist.context == DeferredAssist::context(model)
    }
    fn can_settle_assist(&self, model: &ApplicationModel) -> bool {
        self.policy.active() || self.editing_assist(model)
    }
    pub(crate) fn next_policy(
        &self,
        model: &ApplicationModel,
    ) -> Option<crate::generated::LivePolicyEdit> {
        self.policy.next(model)
    }
    pub(crate) fn policy_sent(&mut self, id: Option<u64>) {
        self.policy.sent(id);
    }
    pub(crate) fn policy_reply(&mut self, id: u64, ok: bool) {
        self.policy.settle(id, ok);
    }
    pub(crate) fn sync_policy(&mut self, model: &ApplicationModel) {
        let Some(live) = model
            .settings_snapshot
            .as_ref()
            .map(|s| &s.settingsstate.workflows.live)
        else {
            return;
        };
        if model.live_picker_workspace() {
            self.finish_spatial_input(model);
        }
        if let Some(id) = self.policy.sync(model)
            && let Some(layer) = self
                .policy
                .policy(live)
                .layers
                .iter()
                .find(|l| l.id.value == id)
        {
            self.assist.accepted_seed(layer);
            self.assist_dirty = true;
        }
        if !self.policy.click_pending() {
            self.finish_deferred(model);
        }
        if !self.policy.active() && !self.policy.click_pending() {
            self.assist_dirty = false;
        }
    }
    pub(crate) fn finish_deferred(&mut self, model: &ApplicationModel) {
        let Some(settings) = &model.settings_snapshot else {
            return;
        };
        let Some(context) = DeferredAssist::context(model) else {
            return;
        };
        if self.deferred_assist.context == Some(context) {
            while let Some((id, action)) = self.deferred_assist.actions.pop_front() {
                self.edit_assist(model, &settings.settingsstate.workflows.live, id, action);
            }
        }
        self.deferred_assist.clear();
    }
    fn assist_input(
        &mut self,
        model: &ApplicationModel,
        owner: Option<u32>,
        action: assist::Action,
    ) -> Option<Outcome> {
        let settings = model.settings_snapshot.as_ref()?;
        if matches!(action, assist::Action::Apply | assist::Action::Cancel)
            && !self.can_settle_assist(model)
        {
            return None;
        }
        if self.policy.click_pending() {
            self.deferred_assist.push(
                DeferredAssist::context(model)?,
                owner,
                action,
                self.policy.policy(&settings.settingsstate.workflows.live),
            );
            return None;
        }
        self.edit_assist(model, &settings.settingsstate.workflows.live, owner, action)
    }
    fn edit_assist(
        &mut self,
        model: &ApplicationModel,
        live: &crate::generated::LiveViewState,
        owner: Option<u32>,
        action: assist::Action,
    ) -> Option<Outcome> {
        let slider = action.slider(owner);
        let outcome = match self
            .assist
            .update(model, self.policy.policy(live), owner, action)
        {
            Some(assist::Result::Edit(edit)) => {
                self.assist_dirty = true;
                self.policy.queue_with_slider(edit, &live.policy, slider);
                return Some(Outcome::PolicyQueued);
            }
            Some(assist::Result::Preview) => Some(Outcome::PreviewQueued),
            None => None,
        };
        self.policy.end_assist_slider();
        outcome
    }
    pub(crate) fn finish_spatial_input(&mut self, model: &ApplicationModel) -> Option<Outcome> {
        self.assist.end_pointer();
        let edit = self.regions.cancel_stroke()?;
        let live = &model
            .settings_snapshot
            .as_ref()?
            .settingsstate
            .workflows
            .live;
        self.policy.queue(edit, &live.policy);
        Some(Outcome::PolicyQueued)
    }

    pub(crate) fn admit_click(
        &mut self,
        id: u64,
        request: crate::generated::LiveAssistClick,
        hold: u64,
        binding: crate::generated::LiveSpatialBinding,
    ) {
        self.assist_dirty |= request.seed.is_some();
        self.assist.admitted_click(request.clone());
        self.policy.admit_click(id, request, hold, binding);
    }
    pub(crate) fn click_reply(&mut self, id: u64, admission: Option<u64>) {
        self.policy.click_reply(id, admission);
    }
    pub(crate) fn disconnect_policy(&mut self) {
        let _ = self.regions.cancel_stroke();
        self.policy.reconnect();
        self.assist.disconnect();
        self.deferred_assist.clear();
    }
    pub(crate) fn next_preview(
        &mut self,
        model: &ApplicationModel,
    ) -> Option<crate::generated::LivePreviewRequest> {
        if self.policy.pending() {
            return None;
        }
        self.assist.next_preview(model)
    }
    pub(crate) fn preview_reply(&mut self, ok: bool) {
        self.assist.settle_preview(ok);
    }
    pub(crate) fn sync(&mut self, model: &ApplicationModel) {
        self.sync_policy(model);
        self.assist.sync(model);
        let capture = model
            .live_snapshot
            .as_ref()
            .filter(|snapshot| snapshot.running)
            .map(|snapshot| &snapshot.capture);
        if let Some(capture) = capture {
            self.source = capture.source;
        }
        crop_editor::Editor::sync(
            &mut self.editor,
            capture.filter(|capture| capture.mode == LiveCaptureMode::Editing),
        );
    }

    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        surface: Option<Surface>,
        width: f32,
    ) -> Element<'a, Message> {
        let editing_assist = self.editing_assist(model);
        let settings_edit_available = settings.draft.is_some()
            && model.workflow_settings_edit_available(crate::generated::FeatureId::Live);
        let draft = settings.draft.as_ref().map(|draft| &draft.workflows.live);
        let completed_frames: Element<'a, Message> = model.live_snapshot.as_ref().map_or_else(
            || column![].into(),
            |snapshot| {
                status_text(format!("Completed frames · {}", snapshot.completedframes)).into()
            },
        );
        let active = model.primary_action_active(crate::generated::FeatureId::Live);
        let state_label = match model.live_snapshot.as_ref() {
            None => "Waiting for native Live state",
            _ if model.has_pending(ApplicationIntentEndpoint::LiveStop) => "Stopping capture",
            Some(state) if state.cancellationrequested => "Stopping capture",
            _ if model.has_pending(ApplicationIntentEndpoint::LiveStart)
                && self.source == LiveSource::Screen =>
            {
                "Selecting monitor…"
            }
            _ if model.has_pending(ApplicationIntentEndpoint::LiveStart) => {
                "Starting video device…"
            }
            Some(state) if !state.running && state.capture.mode != LiveCaptureMode::Failed => {
                "Stopped"
            }
            _ if model.live_crop_changing() => "Updating capture region…",
            Some(state) => match state.capture.mode {
                LiveCaptureMode::Selecting => "Selecting monitor…",
                LiveCaptureMode::WaitingForSource => "Waiting for capture frames…",
                LiveCaptureMode::Editing => "Editing capture region",
                LiveCaptureMode::Processing => "Capturing",
                LiveCaptureMode::Failed => "Capture failed",
            },
        };
        let source_choices = crate::generated::LIVE_SOURCE_VALUES.iter().copied().fold(
            row![].spacing(6),
            |choices, source| {
                let (id, label) = match source {
                    LiveSource::Screen => ("live.source.screen", "Screen"),
                    LiveSource::VideoDevice => (VIDEO_DEVICE_ID, "Video device"),
                };
                choices.push(
                    container(
                        button(label)
                            .style(if source == self.source {
                                crate::fluent_theme::button_primary
                            } else {
                                crate::fluent_theme::button_secondary
                            })
                            .on_press_maybe(
                                (!active && model.live_snapshot.is_some())
                                    .then_some(Message::Source(source)),
                            ),
                    )
                    .id(id),
                )
            },
        );
        let capture = model
            .live_snapshot
            .as_ref()
            .filter(|s| s.running)
            .map(|s| &s.capture);
        let source_rate = capture
            .map(|c| &c.cadence.source)
            .filter(|rate| rate.numerator > 0);
        let negotiated = capture
            .map(|c| &c.cadence.negotiated)
            .filter(|rate| rate.numerator > 0);
        let cap = draft.map(|s| &s.ratecap).filter(|rate| rate.numerator > 0);
        let rate_button = |label: String, rate: SourceRate| {
            let selected = cap.map_or(rate.numerator == 0, |cap| {
                u64::from(cap.numerator) * u64::from(rate.denominator)
                    == u64::from(rate.numerator) * u64::from(cap.denominator)
            });
            button(iced::widget::text(label))
                .style(if selected {
                    crate::fluent_theme::button_primary
                } else {
                    crate::fluent_theme::button_secondary
                })
                .on_press_maybe(settings_edit_available.then_some(Message::Rate(rate)))
        };
        let mut rates = row![
            container(rate_button(
                "Source controlled".into(),
                SourceRate {
                    numerator: 0,
                    denominator: 1
                }
            ))
            .id("live.rate.source")
        ]
        .spacing(6);
        if let Some(rate) = source_rate {
            rates = rates.push(
                container(rate_button(rate_label(rate), rate.clone())).id("live.rate.preferred"),
            );
            if let Some(denominator) = rate.denominator.checked_mul(2) {
                let half = SourceRate {
                    numerator: rate.numerator,
                    denominator,
                };
                rates = rates
                    .push(container(rate_button(rate_label(&half), half)).id("live.rate.half"));
            }
        }
        let mut custom = iced::widget::text_input("FPS or fraction", &self.custom_rate);
        if settings_edit_available {
            custom = custom.on_input(Message::CustomRate);
        }
        let apply_rate = parse_rate(&self.custom_rate)
            .filter(|_| settings_edit_available)
            .map(Message::Rate);
        let preset_task = draft
            .filter(|s| s.modelsource == ModelSelectionSource::Canonical)
            .and_then(|settings| {
                crate::generated::RFDETR_PRESET_CATALOG
                    .iter()
                    .find(|preset| preset.presetname.as_ref() == settings.request.presetname)
                    .map(|preset| preset.task)
            });
        let ready = model
            .live_snapshot
            .as_ref()
            .zip(settings.draft.as_ref())
            .and_then(|(state, draft)| ready_model(state, draft));
        let masks = ready.map_or(preset_task == Some(ModelTask::Segmentation), |ready| {
            ready.hasmasks
        });
        let skeletons = ready.map_or(preset_task == Some(ModelTask::Keypoints), |ready| {
            ready.haskeypoints
        });
        let mut card = crate::view::workflow::model_card::State::from_settings(
            crate::generated::FeatureId::Live,
            settings.draft.as_ref(),
            None,
            settings_edit_available,
            false,
            false,
        );
        card.admitted_task = ready.map(|ready| ready.task);
        let engine_choices = crate::generated::INFERENCE_ARTIFACT_KIND_VALUES
            .iter()
            .fold(row![].spacing(6), |choices, &engine| {
                let (name, id) = match engine {
                    InferenceArtifactKind::Weights => ("Native", "live.engine.native"),
                    InferenceArtifactKind::Onnx => ("ONNX", "live.engine.onnx"),
                    InferenceArtifactKind::TensorRt => ("TensorRT", "live.engine.tensorrt"),
                };
                choices.push(
                    container(
                        button(name)
                            .style(if draft.is_some_and(|s| s.engine == engine) {
                                crate::fluent_theme::button_primary
                            } else {
                                crate::fluent_theme::button_secondary
                            })
                            .on_press_maybe(
                                settings_edit_available.then_some(Message::Engine(engine)),
                            ),
                    )
                    .id(id),
                )
            });
        let mut options = column![
            status_text("Engine"),
            engine_choices,
            crate::view::workflow::fields::decimal_f32(
                "Confidence",
                draft.map_or_else(
                    || crate::generated::default_workflowslivedisplayconfidence()
                        .expect("native Live confidence default"),
                    |s| s.display.confidence,
                ),
                crate::generated::constraint_workflowslivedisplayconfidence(),
                settings_edit_available,
                Message::Confidence
            ),
            overlay_controls::view(
                draft.is_some_and(|s| s.display.labels),
                draft.is_some_and(|s| s.display.masks),
                draft.is_some_and(|s| s.display.boxes),
                draft.is_some_and(|s| s.display.skeletons),
                settings_edit_available,
                settings_edit_available,
                ["live.labels", "live.masks", "live.boxes", "live.keypoints"],
                [masks, skeletons]
            )
            .map(Message::Overlay),
        ]
        .spacing(6);
        if skeletons {
            options = options.push(crate::view::shared::identified(
                "live.uncertainty",
                crate::view::workflow::fields::toggle(
                    "Joint uncertainty",
                    draft.is_some_and(|s| s.display.uncertainty),
                    settings_edit_available,
                    Message::Uncertainty,
                ),
            ));
        }
        if let Some(snapshot) = model.live_snapshot.as_ref().filter(|s| s.running) {
            options = options.push(status_text(match snapshot.modelphase {
                LiveModelPhase::Disabled => "Model disabled",
                LiveModelPhase::Preparing if !snapshot.modelprogress.activity.is_empty() => {
                    snapshot.modelprogress.activity.as_str()
                }
                LiveModelPhase::Preparing => "Preparing model…",
                LiveModelPhase::Ready => "Model ready",
                LiveModelPhase::Failed => "Model failed",
            }));
            if !snapshot.viewfailure.is_empty() {
                options = options.push(status_text(snapshot.viewfailure.as_str()));
            }
        }
        let setup: Element<'a, Message> = column![
            crate::view::shared::identified(
                "live.card.capture",
                crate::view::shared::card(
                    "Live capture",
                    "Choose a capture source.",
                    column![
                        source_choices,
                        (self.source == LiveSource::VideoDevice).then(|| video_devices::view(
                            model,
                            draft.map(|live| live.videodevicepath.as_str()),
                            settings_edit_available && !active,
                        )),
                        status_text("Frame rate"),
                        rates.wrap(),
                        row![
                            custom,
                            container(button("Set cap").on_press_maybe(apply_rate))
                                .id("live.rate.apply")
                        ]
                        .spacing(6),
                        status_text({
                            let policy = cap.map_or_else(
                                || "Source controlled".to_owned(),
                                |r| format!("Cap {}", rate_label(r)),
                            );
                            negotiated.map_or_else(
                                || policy.clone(),
                                |rate| format!("{policy} · Negotiated {}", rate_label(rate)),
                            )
                        }),
                        status_text(match self.source {
                            LiveSource::Screen => "Select a monitor at Start".to_owned(),
                            LiveSource::VideoDevice => model
                                .live_snapshot
                                .as_ref()
                                .filter(
                                    |state| state.running && state.capture.sourceextent.width > 0
                                )
                                .map_or_else(
                                    || "Capture resolution · native default".to_owned(),
                                    |state| format!(
                                        "Capture resolution · {} × {}",
                                        state.capture.sourceextent.width,
                                        state.capture.sourceextent.height
                                    )
                                ),
                        }),
                        crate::view::shared::identified(
                            "live.analysis.enabled",
                            crate::view::workflow::fields::toggle(
                                "Enable model",
                                draft.is_some_and(|value| value.enablemodel),
                                settings_edit_available,
                                Message::AnalysisChanged
                            )
                        ),
                        status_text(model.live_snapshot.as_ref().map_or_else(
                            || state_label.to_owned(),
                            |state| format!("{state_label} · observation {}", state.revision)
                        )),
                        completed_frames,
                    ]
                    .spacing(8),
                )
            ),
            self.model_card
                .view_with(card, options.into(), Message::Model),
            crate::view::workflow::primary_action(
                crate::generated::FeatureId::Live,
                model.primary_action_active(crate::generated::FeatureId::Live),
                (!settings.has_local_edits() && model.live_start_available(self.source))
                    .then_some(Message::StartRequested),
                model
                    .live_stop_available()
                    .then_some(Message::StopRequested),
            ),
        ]
        .spacing(crate::view::workflow::SECTION_SPACING)
        .into();
        let paired = surface.and_then(presentation_surface::drawable_prediction);
        let surface = paired.as_ref().map(|(surface, _)| *surface).or(surface);
        let crop_pending = model.live_crop_changing();
        let capture = model
            .live_snapshot
            .as_ref()
            .filter(|snapshot| snapshot.running)
            .map(|state| &state.capture);
        let preview = paired.as_ref().and_then(|(surface, content)| {
            let image = content.live_metadata()?;
            let capture = capture?;
            model
                .live_preview_for(*surface, image)
                .then_some((*surface, capture))
        });
        let picker =
            preview.and_then(|(surface, capture)| Some((surface, capture, self.editor.as_ref()?)));
        let picker_workspace = model.live_picker_workspace();
        let draw = model.live_draw();
        let native_binding = draw
            .as_ref()
            .and_then(LiveDraw::native)
            .map(|image| image.capture.spatial_binding());
        let workspace = if picker_workspace {
            let aspect = settings.draft.as_ref().map_or(
                crate::generated::WorkspaceAspectRatio::Widescreen,
                |draft| draft.ui.workspaceaspectratio,
            );
            let center =
                crate::view::workflow::Composition::new(crate::generated::FeatureId::Live, width)
                    .center_width();
            let (width, height) = crate::view::workspace::surface_extent(center, aspect);
            let image = presentation_surface::labels::view(
                presentation_surface::Program {
                    surface: surface.unwrap_or_else(Surface::empty),
                    show_fps: crate::workspace_fps::enabled(settings),
                    input: None,
                    local: None,
                    publish: None,
                    placement: presentation_surface::Placement::Fitted,
                    control_id: crop_editor::PREVIEW_ID,
                },
                presentation_surface::labels::Source::Hidden,
            );
            let content = match picker {
                Some((surface, capture, editor)) => iced::widget::stack![
                    image,
                    editor.overlay(
                        capture,
                        surface,
                        model.live_crop_available(LiveCaptureMode::Editing)
                    )
                ]
                .into(),
                None => image,
            };
            container(content)
                .id(crop_editor::PREVIEW_ID)
                .width(width)
                .height(height)
                .style(crate::fluent_theme::container_workspace)
                .into()
        } else {
            let editor_on = (self.panel == Panel::Regions && !editing_assist)
                || (self.panel == Panel::Assist && self.assist.captures());
            let mut gesture_source = None;
            let stroke_binding = self.regions.stroke_binding();
            let panel = self.panel;
            let labels = paired.map_or(
                presentation_surface::labels::Source::Hidden,
                |(_, objects)| {
                    if let Some(image) = objects
                        .live_metadata()
                        .filter(|image| !image.capture.preview)
                    {
                        let binding = image.capture.spatial_binding();
                        if editor_on
                            && objects.frame() == &image.frame
                            && native_binding.as_ref() == Some(&binding)
                        {
                            gesture_source = Some((binding.clone(), image.frame.clone()));
                        }
                        if self.panel == Panel::Regions
                            && let Some(live) = draft
                        {
                            let policy = self.policy.policy(live);
                            let selected = self.regions.selected(policy).map(|(_, r)| r.id.value);
                            let rectangles = policy
                                .regions
                                .iter()
                                .filter(|r| r.binding == binding)
                                .map(|r| {
                                    let local = crate::generated::VisualRegion {
                                        x: r.area.x - binding.sampled.x,
                                        y: r.area.y - binding.sampled.y,
                                        ..r.area.clone()
                                    };
                                    (local, Some(r.id.value) == selected, r.enabled)
                                })
                                .collect();
                            let continue_drag = stroke_binding.map(|original| {
                                gesture_source
                                    .as_ref()
                                    .is_some_and(|(current, _)| current == original)
                            });
                            return presentation_surface::labels::Source::LiveRegions {
                                content: objects,
                                rectangles,
                                continue_drag,
                            };
                        }
                    }
                    presentation_surface::labels::Source::Prediction(objects)
                },
            );
            crate::view::workflow::workspace(
                surface,
                labels,
                settings,
                settings_edit_available,
                crate::generated::FeatureId::Live,
                width,
                move |message| {
                    use crate::view::workspace::Message as Workspace;
                    let (begin, gesture) = match &message {
                        Workspace::PointerPressed(gesture) => (true, *gesture),
                        Workspace::Gesture(gesture) => (false, *gesture),
                        _ => return Message::Workspace(message),
                    };
                    let terminal = !gesture.sample.pressed
                        && gesture.kind != presentation_surface::SurfaceGestureKind::Viewport;
                    if editor_on || (terminal && matches!(panel, Panel::Regions | Panel::Assist)) {
                        return Message::ImageGesture {
                            panel,
                            mapping: gesture_source.clone(),
                            begin,
                            gesture,
                        };
                    }
                    Message::Workspace(message)
                },
                if editor_on {
                    self.input.clone()
                } else {
                    self.input
                        .for_source(crate::generated::PresentationSourceKind::Live, 0, None)
                },
            )
        };
        let image = workspace;
        let mut workspace = column![].spacing(8);
        if let Some((_, capture, editor)) = picker {
            workspace = workspace.push(
                editor.controls(capture, model.live_crop_available(LiveCaptureMode::Editing)),
            );
        }
        if let Some(capture) = capture
            && capture.mode == LiveCaptureMode::Processing
            && !crop_pending
        {
            workspace =
                workspace.push(
                    row![
                        container(
                            button("Edit crop").on_press_maybe(
                                model
                                    .live_crop_available(LiveCaptureMode::Processing)
                                    .then_some(Message::BeginCrop),
                            ),
                        )
                        .id("live.crop.begin"),
                        container(button("Undo crop").on_press_maybe(
                            model.live_undo_available().then_some(Message::UndoCrop)
                        ))
                        .id("live.crop.undo")
                    ]
                    .spacing(8),
                );
        }
        if model.live_cancel_available() || crop_pending {
            workspace =
                workspace.push(
                    container(button("Cancel").on_press_maybe(
                        model.live_cancel_available().then_some(Message::CancelCrop),
                    ))
                    .id("live.crop.cancel"),
                );
        }
        workspace = workspace.push(image);
        if !picker_workspace {
            let actions = crate::view::image_viewer::product_actions(
                crate::generated::FeatureId::Live,
                model.annotation_import_available()
                    && !settings.has_local_edits()
                    && draw.is_some(),
                draw.as_ref().and_then(|d| {
                    let (source, document) = d.base_source();
                    model.upscale_kernel_for_draw(source, document, d.surface)
                }),
                model
                    .requested_upscale
                    .as_ref()
                    .map(|request| request.kernel),
                model.upscale_available_for(draw.as_ref().map(|d| d.base_source().0)),
            );
            workspace = workspace.push(actions.map(Message::Product));
        }
        if !picker_workspace {
            workspace = workspace.push(samples::retention(model, draw.as_ref()));
        }
        let panels = [
            (Panel::Classes, "Classes"),
            (Panel::Regions, "Regions"),
            (Panel::Assist, "Assist"),
            (Panel::Samples, "Samples"),
        ]
        .into_iter()
        .fold(row![].spacing(5), |r, (panel, label)| {
            r.push(crate::view::shared::image_assist::choice(
                format!("live.panel.{label}"),
                label,
                self.panel == panel,
                Some(Message::Panel(panel)),
            ))
        });
        let mut advanced = column![panels.wrap(), self.policy.recovery()].spacing(8);
        if editing_assist && matches!(self.panel, Panel::Classes | Panel::Regions) {
            advanced = advanced.push(status_text(
                "Apply or cancel the pending Assist recipe before changing other policy settings.",
            ));
        }
        if let Some(live) = draft {
            let policy = self.policy.policy(live);
            advanced = advanced.push(match self.panel {
                Panel::Classes => classes::view(
                    model,
                    policy,
                    live.display.confidence,
                    !editing_assist,
                    draw.as_ref(),
                ),
                Panel::Regions => self.regions.view(
                    policy,
                    &model.live_catalog_rows,
                    !editing_assist,
                    native_binding.as_ref(),
                ),
                Panel::Assist => self.assist.view(
                    model,
                    policy,
                    self.policy.pending(),
                    self.can_settle_assist(model),
                    draw.as_ref(),
                ),
                Panel::Samples => samples::view(model, live, settings_edit_available),
            });
        }
        let advanced = column![
            advanced,
            button("Stop Live").on_press_maybe(
                model
                    .live_stop_available()
                    .then_some(Message::StopRequested)
            )
        ]
        .spacing(8)
        .into();
        crate::view::workflow::Regions::new(
            // CLEANUP-IGNORE: Live supplies its generated page identity to the shared compositor.
            crate::generated::FeatureId::Live,
            // CLEANUP-IGNORE: Live supplies local regions through the shared workflow compositor.
            setup,
            workspace.into(),
            advanced,
            Some(
                column![
                    crate::view::workflow::gpu::view(
                        crate::generated::FeatureId::Live,
                        model,
                        settings,
                    )
                    .map(Message::Gpu),
                    performance::view(model.live_snapshot.as_ref()),
                ]
                .spacing(crate::view::workflow::SECTION_SPACING)
                .into(),
            ),
        )
        // CLEANUP-IGNORE: This match crosses the completed shared compositor call and the independent page reducer signature.
        .render(width)
    }

    pub fn update(
        &mut self,
        model: &ApplicationModel,
        settings: &mut crate::view::settings::SettingsModel,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let outcome = match message {
            Message::Panel(v) => {
                let settled = if self.panel != v {
                    self.finish_spatial_input(model)
                } else {
                    None
                };
                self.panel = v;
                return Ok(settled);
            }
            Message::Command(Command::Hold(Some(ref frame)))
                if model
                    .live_draw()
                    .as_ref()
                    .and_then(LiveDraw::native)
                    .is_none_or(|image| !image.analyzed || &image.frame != frame) =>
            {
                return Ok(None);
            }
            Message::Command(Command::Keep(ref frame))
                if model
                    .live_draw()
                    .as_ref()
                    .and_then(LiveDraw::held)
                    .is_none_or(|image| &image.frame != frame) =>
            {
                return Ok(None);
            }
            Message::Command(c) => Outcome::Command(c),
            Message::Dialog(id) => Outcome::Dialog(id),
            Message::SampleEdit(e) => samples::edit(settings, e)?,
            Message::Policy(classes::Edit::Class(..) | classes::Edit::ReleaseClass(_))
                if self.editing_assist(model) =>
            {
                return Ok(None);
            }
            Message::Policy(e) => {
                if let Some(s) = &model.settings_snapshot {
                    self.deferred_assist.last_slider = None;
                    self.policy.queue(e, &s.settingsstate.workflows.live.policy);
                }
                Outcome::PolicyQueued
            }
            Message::Region(a)
                if self.editing_assist(model) && !matches!(a, regions::Action::Select(_)) =>
            {
                return Ok(None);
            }
            Message::Region(action) => {
                self.deferred_assist.last_slider = None;
                let settled = self.finish_spatial_input(model);
                let Some(settings) = &model.settings_snapshot else {
                    return Ok(settled);
                };
                let live = &settings.settingsstate.workflows.live;
                let Some(edit) = self.regions.update(self.policy.policy(live), action) else {
                    return Ok(settled);
                };
                self.policy.queue(edit, &live.policy);
                Outcome::PolicyQueued
            }
            Message::Assist(action) => return Ok(self.assist_input(model, None, action)),
            Message::AssistLayer(id, action) => {
                return Ok(self.assist_input(model, Some(id), action));
            }
            Message::ImageGesture {
                panel,
                mapping,
                begin,
                gesture,
            } => {
                use presentation_surface::SurfaceGestureKind::{Cancel, Viewport};
                if self.panel != panel || gesture.kind == Viewport {
                    return Ok(None);
                }
                if gesture.kind == Cancel || (panel == Panel::Assist && !gesture.sample.pressed) {
                    return Ok(self.finish_spatial_input(model));
                }
                // Only the physical button press can start editing. A later motion
                // retains this stroke, even if the accepted image revision changes.
                if !begin && (panel == Panel::Assist || self.regions.stroke_binding().is_none()) {
                    return Ok(None);
                }
                let draw = model.live_draw();
                let admitted = mapping
                    .as_ref()
                    .zip(draw.as_ref())
                    .filter(|((bound, _), draw)| {
                        draw.native()
                            .is_some_and(|image| image.capture.spatial_binding() == *bound)
                    });
                let Some(((binding, frame), draw)) = admitted else {
                    return Ok(self.finish_spatial_input(model));
                };
                let Some(settings) = &model.settings_snapshot else {
                    return Ok(None);
                };
                let live = &settings.settingsstate.workflows.live;
                match panel {
                    Panel::Regions => {
                        if self.editing_assist(model) || !self.policy.accepts_edits() {
                            return Ok(self.finish_spatial_input(model));
                        }
                        self.deferred_assist.last_slider = None;
                        let Some(edit) =
                            self.regions
                                .gesture(self.policy.policy(live), binding, begin, gesture)
                        else {
                            return Ok(None);
                        };
                        self.policy.queue(edit, &live.policy);
                        Outcome::PolicyQueued
                    }
                    Panel::Assist if draw.product == *frame && !self.policy.pending() => {
                        return Ok(self.assist.click(
                            model,
                            self.policy.policy(live),
                            draw,
                            gesture,
                        ));
                    }
                    _ => return Ok(None),
                }
            }
            Message::Source(source) => {
                if !model.primary_action_active(crate::generated::FeatureId::Live)
                    && model.live_snapshot.is_some()
                {
                    self.source = source;
                    if source == LiveSource::VideoDevice {
                        return Ok(Some(Outcome::RefreshDevices));
                    }
                }
                return Ok(None);
            }
            Message::RefreshDevices => {
                if self.source != LiveSource::VideoDevice
                    || model.primary_action_active(crate::generated::FeatureId::Live)
                {
                    return Ok(None);
                }
                Outcome::RefreshDevices
            }
            Message::VideoDevice(path) => {
                if self.source != LiveSource::VideoDevice
                    || model.primary_action_active(crate::generated::FeatureId::Live)
                    || !model.settings_edit_available()
                    || !model.live_video_available(&path)
                {
                    return Ok(None);
                }
                Outcome::SettingsEdited(
                    settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                        crate::generated::edit_workflowslivevideodevicepath(draft, path)
                    })?,
                )
            }
            Message::Gpu(message) => {
                let feature = crate::generated::FeatureId::Live;
                if model.primary_action_active(feature) || !model.settings_edit_available() {
                    return Ok(None);
                }
                let crate::view::workflow::gpu::Message::Device(device) = message else {
                    return Ok(None);
                };
                if !model
                    .settings_snapshot
                    .as_ref()
                    .is_some_and(|state| state.cudadevices.iter().any(|gpu| gpu.ordinal == device))
                {
                    return Ok(None);
                }
                Outcome::SettingsEdited(crate::view::workflow::gpu::update(
                    feature, settings, message,
                )?)
            }
            Message::BeginCrop => Outcome::BeginCrop,
            Message::UndoCrop => Outcome::UndoCrop,
            Message::CancelCrop => Outcome::CancelCrop,
            Message::Crop(identity, edit) => {
                let Some((editor, state)) = self.editor.as_mut().zip(model.live_snapshot.as_ref())
                else {
                    return Ok(None);
                };
                if !model.live_preview_matches()
                    || !model.live_crop_available(LiveCaptureMode::Editing)
                {
                    return Ok(None);
                }
                let Some(crop) = editor.edit(&identity, edit, &state.capture) else {
                    return Ok(None);
                };
                Outcome::Apply(crop)
            }

            Message::Refine(frame) => Outcome::Refine(frame),
            Message::Product(action) => Outcome::Product(action),
            Message::Model(message) => {
                let Some(outcome) =
                    self.model_card
                        .update(message, model.file_dialog.as_ref(), settings)?
                else {
                    return Ok(None);
                };
                Outcome::Model(outcome)
            }
            Message::AnalysisChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                    crate::generated::edit_workflowsliveenablemodel(draft, value)
                })?,
            ),
            Message::CustomRate(value) => {
                self.custom_rate = value;
                return Ok(None);
            }
            Message::Rate(rate) => Outcome::SettingsEdited(settings.edit_group(
                crate::view::settings::EditCadence::Immediate,
                |draft| {
                    [
                        crate::generated::edit_workflowsliveratecapnumerator(draft, rate.numerator),
                        crate::generated::edit_workflowsliveratecapdenominator(
                            draft,
                            rate.denominator,
                        ),
                    ]
                },
            )?),
            Message::Engine(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                    crate::generated::edit_workflowsliveengine(draft, value)
                })?,
            ),
            Message::Confidence(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowslivedisplayconfidence(draft, value)
                })?,
            ),
            Message::Uncertainty(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                    crate::generated::edit_workflowslivedisplayuncertainty(draft, value)
                })?,
            ),
            Message::Overlay(message) => Outcome::SettingsEdited(settings.edit(
                crate::view::settings::EditCadence::Immediate,
                |draft| match message {
                    overlay_controls::Message::Labels(v) => {
                        crate::generated::edit_workflowslivedisplaylabels(draft, v)
                    }
                    overlay_controls::Message::Masks(v) => {
                        crate::generated::edit_workflowslivedisplaymasks(draft, v)
                    }
                    overlay_controls::Message::Boxes(v) => {
                        crate::generated::edit_workflowslivedisplayboxes(draft, v)
                    }
                    overlay_controls::Message::Keypoints(v) => {
                        crate::generated::edit_workflowslivedisplayskeletons(draft, v)
                    }
                },
            )?),
            Message::StartRequested => Outcome::StartRequested,
            // CLEANUP-IGNORE: Live reduces its Stop lifecycle before its independent workspace child.
            Message::StopRequested => Outcome::StopRequested,
            // CLEANUP-IGNORE: Live alone converts its child workspace result into its local outcome.
            Message::Workspace(message) => {
                let Some(schedule) = crate::view::workflow::update_workspace(settings, message)?
                else {
                    return Ok(None);
                };
                Outcome::SettingsEdited(schedule)
            }
        };
        Ok(Some(outcome))
    }
}

#[cfg(test)]
pub(crate) use tests::LiveTree;

#[cfg(test)]
mod tests {
    use super::*;

    use iced::advanced::{Layout, layout, renderer::Headless, widget};

    #[derive(Default)]
    struct LiveControls {
        ids: Vec<widget::Id>,
        labels: Vec<String>,
        workspace: bool,
        workspace_bounds: Option<iced::Rectangle>,
        aspect: bool,
        preview: bool,
        rectangle: bool,
        focus_width: bool,
        focused: bool,
        masks: bool,
        skeletons: bool,
        uncertainty: bool,
        gpu: bool,
        ttd: bool,
        camera: bool,
        refresh: bool,
    }

    impl widget::Operation for LiveControls {
        fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
            operate(self);
        }

        fn container(&mut self, id: Option<&widget::Id>, bounds: iced::Rectangle) {
            self.ids.extend(id.cloned());
            if id == Some(&widget::Id::from(crate::view::workspace::STABLE_ID)) {
                self.workspace = true;
                self.workspace_bounds = Some(bounds);
            }
            self.aspect |= id == Some(&widget::Id::from("workflow.workspace.aspect"));
            self.preview |= id == Some(&widget::Id::from(crop_editor::PREVIEW_ID));
            self.rectangle |= id == Some(&widget::Id::from("live.crop.rectangle"));
            self.masks |= id == Some(&widget::Id::from("live.masks"));
            self.skeletons |= id == Some(&widget::Id::from("live.keypoints"));
            self.uncertainty |= id == Some(&widget::Id::from("live.uncertainty"));
            self.gpu |= id == Some(&widget::Id::from("live.card.gpu"));
            self.ttd |= id == Some(&widget::Id::from("live.card.ttd"));
            self.camera |= id == Some(&widget::Id::from(video_devices::device_id("/dev/video7")));
            self.refresh |= id == Some(&widget::Id::from("live.video.refresh"));
        }

        fn text(&mut self, _: Option<&widget::Id>, _: iced::Rectangle, value: &str) {
            self.labels.push(value.to_owned());
        }

        fn focusable(
            &mut self,
            id: Option<&widget::Id>,
            _: iced::Rectangle,
            state: &mut dyn widget::operation::Focusable,
        ) {
            if id == Some(&widget::Id::from("live.crop.width")) {
                if self.focus_width {
                    state.focus();
                }
                self.focused = state.is_focused();
            }
        }
    }

    pub(crate) struct LiveTree {
        renderer: iced::Renderer,
        tree: widget::Tree,
    }

    impl LiveTree {
        pub(crate) fn new() -> Self {
            Self {
                renderer: iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
                    Default::default(),
                    Some("wgpu"),
                ))
                .unwrap(),
                tree: widget::Tree::empty(),
            }
        }

        fn visit(&mut self, mut page: Element<'_, Message>, focus_width: bool) -> LiveControls {
            self.tree.diff(&mut page);
            let node = page.as_widget_mut().layout(
                &mut self.tree,
                &self.renderer,
                &layout::Limits::new(iced::Size::ZERO, iced::Size::new(1280.0, 1500.0)),
            );
            let mut controls = LiveControls {
                focus_width,
                ..Default::default()
            };
            page.as_widget_mut().operate(
                &mut self.tree,
                Layout::new(&node),
                &self.renderer,
                &mut controls,
            );
            controls
        }

        pub(crate) fn pointer(
            &mut self,
            mut page: Element<'_, Message>,
            event: iced::mouse::Event,
            offset: f32,
        ) -> Option<Message> {
            self.tree.diff(&mut page);
            let size = iced::Size::new(1280.0, 1500.0);
            let node = page.as_widget_mut().layout(
                &mut self.tree,
                &self.renderer,
                &layout::Limits::new(iced::Size::ZERO, size),
            );
            let mut controls = LiveControls::default();
            page.as_widget_mut().operate(
                &mut self.tree,
                Layout::new(&node),
                &self.renderer,
                &mut controls,
            );
            let bounds = controls.workspace_bounds.expect("Live viewer workspace");
            let position = iced::Point::new(bounds.center_x() + offset, bounds.center_y());
            let event = if matches!(event, iced::mouse::Event::CursorMoved { .. }) {
                iced::mouse::Event::CursorMoved { position }
            } else {
                event
            };
            let mut messages = Vec::new();
            page.as_widget_mut().update(
                &mut self.tree,
                &iced::Event::Mouse(event),
                Layout::new(&node),
                iced::mouse::Cursor::Available(position),
                &self.renderer,
                &mut iced::advanced::Shell::new(
                    &iced::window::Headless,
                    iced_runtime::core::shell::Waker::new(|| {}),
                    &mut messages,
                ),
                &iced::Rectangle::with_size(size),
            );
            messages
                .into_iter()
                .find(|m| matches!(m, Message::ImageGesture { .. }))
        }

        fn assert_workspace(&mut self, page: Element<'_, Message>, picker: bool) {
            let controls = self.visit(page, false);
            assert_eq!((controls.workspace, controls.aspect), (!picker, !picker));
            assert_eq!(controls.preview, picker);
            assert!(!controls.rectangle);
        }

        fn assert_focused_picker(&mut self, page: Element<'_, Message>, focus: bool) {
            let controls = self.visit(page, focus);
            assert!(controls.preview && controls.rectangle && controls.focused);
            assert!(!controls.workspace && !controls.aspect);
        }
    }

    #[test]
    fn admitted_click_settles_before_layer_edit_and_apply() {
        use crate::generated::*;
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut settings = crate::view::settings::installed_settings_model();
        let mut ui = Component::default();
        let mut layer = default_liveassistlayer().unwrap();
        layer.id.value = 3;
        model
            .settings_snapshot
            .as_mut()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy
            .layers
            .push(layer.clone());
        let state = model.live_snapshot.as_mut().unwrap();
        state.hold = LiveHoldPhase::Held;
        state.heldselection = 7;
        let click = LiveAssistClick {
            frame: state.frame.clone(),
            layer: layer.id.clone(),
            policyversion: 1,
            editrevision: 1,
            x: 2,
            y: 3,
            seed: Some(AssistSeedOperation::Add),
        };
        let binding = default_livepolicyregion().unwrap().binding;
        ui.update(
            &model,
            &mut settings,
            Message::Assist(assist::Action::Select(3)),
        )
        .unwrap();
        ui.admit_click(41, click.clone(), 7, binding);
        ui.click_reply(42, None);
        use crate::view::shared::image_assist::RecipeEdit;
        let color = RecipeEdit::ColorEnabled(true).into();
        ui.update(
            &model,
            &mut settings,
            Message::AssistLayer(3, assist::Action::Editor(color)),
        )
        .unwrap();
        ui.update(&model, &mut settings, Message::Assist(assist::Action::Add))
            .unwrap();
        for radius in [1, 2] {
            ui.update(
                &model,
                &mut settings,
                Message::AssistLayer(
                    3,
                    assist::Action::Editor(RecipeEdit::Smoothing(radius).into()),
                ),
            )
            .unwrap();
        }
        ui.update(
            &model,
            &mut settings,
            Message::Assist(assist::Action::Apply),
        )
        .unwrap();
        assert_eq!(ui.deferred_assist.actions.len(), 4);
        let state = model.live_snapshot.as_mut().unwrap();
        state.revision = 16;
        state.assistresult = Some(LiveAssistClickResult {
            request: click,
            swatch: None,
            eligible: true,
            detail: String::new(),
        });
        ui.sync_policy(&model);
        assert!(ui.next_policy(&model).is_none());
        ui.click_reply(41, Some(15));
        ui.sync_policy(&model);
        let edit = ui.next_policy(&model).unwrap();
        let classes::Mutation::LiveLayerEdit(m) = edit.mutation else {
            panic!("expected layer replacement")
        };
        let l = m.value.unwrap();
        assert!(l.recipe.color.enabled);
        assert_eq!(l.recipe.seeds.len(), 1);
        ui.policy_sent(Some(43));
        ui.policy_reply(43, true);
        let classes::Mutation::LiveLayerEdit(insert) = ui.next_policy(&model).unwrap().mutation
        else {
            panic!("missing layer insertion")
        };
        assert_eq!(insert.operation, LiveListOperation::Insert);
        assert_ne!(insert.value.unwrap().id.value, 3);
        ui.policy_sent(Some(44));
        ui.policy_reply(44, true);
        let classes::Mutation::LiveLayerEdit(replace) = ui.next_policy(&model).unwrap().mutation
        else {
            panic!("missing edit to original layer")
        };
        let edited = replace.value.unwrap();
        assert_eq!(edited.id.value, 3);
        assert_eq!(edited.recipe.seeds, l.recipe.seeds);
        assert!(edited.recipe.color.enabled);
        assert_eq!(edited.recipe.edge.smoothing, 2);
        ui.policy_sent(Some(45));
        ui.policy_reply(45, true);
        assert_eq!(
            ui.next_policy(&model).unwrap().delivery,
            LiveEditDelivery::Apply
        );
    }

    #[test]
    fn clean_pick_reserves_policy_on_the_first_deferred_edit() {
        use crate::generated::*;
        use crate::view::shared::image_assist::{Change, ClickTool, Message as Input, RecipeEdit};
        for class_delivery in [
            None,
            Some(LiveEditDelivery::Commit),
            Some(LiveEditDelivery::Preview),
        ] {
            let terminal_first = class_delivery == Some(LiveEditDelivery::Preview);
            for cancel in [false, true] {
                let mut model = crate::view_model::test_support::bootstrapped();
                let mut settings = crate::view::settings::installed_settings_model();
                let mut ui = Component::default();
                let mut layer = default_liveassistlayer().unwrap();
                layer.id.value = 3;
                let mut region = default_livepolicyregion().unwrap();
                region.id.value = 4;
                region.kind = LiveRuleKind::Background;
                let policy = &mut model
                    .settings_snapshot
                    .as_mut()
                    .unwrap()
                    .settingsstate
                    .workflows
                    .live
                    .policy;
                policy.layers.push(layer.clone());
                policy.regions.push(region.clone());
                if terminal_first {
                    let mut row = default_liveclassoverride().unwrap();
                    row.threshold = 0.25;
                    policy.classes.push(row);
                }
                let s = model.live_snapshot.as_mut().unwrap();
                s.hold = LiveHoldPhase::Held;
                s.heldselection = 7;
                let click = LiveAssistClick {
                    frame: s.frame.clone(),
                    layer: layer.id,
                    policyversion: 1,
                    editrevision: 1,
                    x: 2,
                    y: 3,
                    seed: None,
                };
                ui.admit_click(41, click.clone(), 7, region.binding.clone());

                let input = |edit| Message::AssistLayer(3, assist::Action::Editor(edit));
                for message in [
                    Message::Assist(assist::Action::Select(3)),
                    input(Input::ClickTool(ClickTool::Pick)),
                    input(Input::Finish),
                    Message::Assist(assist::Action::Preview(LiveAssistView::Off)),
                    input(Input::Edit(Change::Opacity(0.25))),
                    Message::AssistLayer(99, assist::Action::Enabled(false)),
                    Message::Assist(assist::Action::Apply),
                    Message::Assist(assist::Action::Cancel),
                ] {
                    ui.update(&model, &mut settings, message).unwrap();
                    assert!(!ui.editing_assist(&model) && !ui.can_settle_assist(&model));
                }
                ui.update(
                    &model,
                    &mut settings,
                    Message::Region(regions::Action::Select(4)),
                )
                .unwrap();
                let class = |threshold, delivery| {
                    Message::Policy(classes::Edit::Class(
                        default_liveclassoverride().unwrap().key,
                        Some(threshold),
                        delivery,
                    ))
                };
                if let Some(delivery) = class_delivery {
                    assert!(matches!(
                        ui.update(&model, &mut settings, class(0.5, delivery))
                            .unwrap(),
                        Some(Outcome::PolicyQueued)
                    ));
                }
                let class_draft = ui
                    .displayed_policy(
                        &model
                            .settings_snapshot
                            .as_ref()
                            .unwrap()
                            .settingsstate
                            .workflows
                            .live,
                    )
                    .clone();
                if terminal_first {
                    assert!(!ui.editing_assist(&model) && ui.can_settle_assist(&model));
                } else {
                    let smooth = |radius| input(RecipeEdit::Smoothing(radius).into());
                    ui.update(&model, &mut settings, smooth(1)).unwrap();
                    assert!(ui.editing_assist(&model) && ui.can_settle_assist(&model));
                    assert!(
                        ui.update(&model, &mut settings, class(0.8, LiveEditDelivery::Commit))
                            .unwrap()
                            .is_none()
                    );
                    assert!(
                        ui.update(
                            &model,
                            &mut settings,
                            Message::Region(regions::Action::Toggle)
                        )
                        .unwrap()
                        .is_none()
                    );
                    for message in [smooth(2), input(Input::Finish), smooth(3)] {
                        ui.update(&model, &mut settings, message).unwrap();
                    }
                }
                ui.update(
                    &model,
                    &mut settings,
                    Message::Assist(if cancel {
                        assist::Action::Cancel
                    } else {
                        assist::Action::Apply
                    }),
                )
                .unwrap();
                assert!(ui.editing_assist(&model));
                assert!(
                    ui.update(&model, &mut settings, class(0.8, LiveEditDelivery::Preview))
                        .unwrap()
                        .is_none()
                );
                assert!(
                    ui.update(
                        &model,
                        &mut settings,
                        Message::Region(regions::Action::Toggle)
                    )
                    .unwrap()
                    .is_none()
                );

                ui.click_reply(42, None);
                ui.sync_policy(&model);
                assert!(ui.next_policy(&model).is_none() && ui.editing_assist(&model));
                let s = model.live_snapshot.as_mut().unwrap();
                s.revision = 16;
                s.assistresult = Some(LiveAssistClickResult {
                    request: click,
                    swatch: Some(layer.recipe.color.swatch),
                    eligible: true,
                    detail: String::new(),
                });
                ui.click_reply(41, Some(15));
                ui.sync_policy(&model);
                if class_delivery == Some(LiveEditDelivery::Commit) {
                    let first = ui.next_policy(&model).unwrap();
                    assert_eq!(first.delivery, LiveEditDelivery::Commit);
                    assert!(matches!(
                        first.mutation,
                        classes::Mutation::LiveClassEdit(_)
                    ));
                    ui.policy_sent(Some(50));
                    ui.policy_reply(50, true);
                    assert!(ui.next_policy(&model).is_none());
                    let settings = model.settings_snapshot.as_mut().unwrap();
                    settings.livepolicyversion += 1;
                    settings.settingsstate.workflows.live.policy = class_draft.clone();
                    ui.sync_policy(&model);
                }
                if !cancel && terminal_first {
                    let next = ui.next_policy(&model).unwrap();
                    assert_eq!(next.delivery, LiveEditDelivery::Preview);
                    let classes::Mutation::LiveClassEdit(edit) = next.mutation else {
                        panic!("expected class preview")
                    };
                    assert_eq!(edit.value.unwrap().threshold, 0.5);
                    ui.policy_sent(Some(51));
                    ui.policy_reply(51, true);
                } else if !cancel {
                    for radius in [2, 3] {
                        let next = ui.next_policy(&model).unwrap();
                        assert_eq!(next.delivery, LiveEditDelivery::Preview);
                        let classes::Mutation::LiveLayerEdit(edit) = next.mutation else {
                            panic!("expected layer preview")
                        };
                        assert_eq!(edit.value.unwrap().recipe.edge.smoothing, radius);
                        ui.policy_sent(Some(51));
                        ui.policy_reply(51, true);
                    }
                }
                let terminal = ui.next_policy(&model).unwrap();
                assert_eq!(
                    terminal.delivery,
                    if cancel {
                        LiveEditDelivery::Cancel
                    } else {
                        LiveEditDelivery::Apply
                    }
                );
                let live = &model
                    .settings_snapshot
                    .as_ref()
                    .unwrap()
                    .settingsstate
                    .workflows
                    .live;
                let authored = ui.displayed_policy(live).clone();
                assert_eq!(authored.regions, class_draft.regions);
                if cancel {
                    assert_eq!(authored, live.policy);
                } else {
                    assert_eq!(authored.classes, class_draft.classes);
                }
                if terminal_first {
                    assert_eq!(
                        authored.classes[0].threshold,
                        if cancel { 0.25 } else { 0.5 }
                    );
                }
                ui.policy_sent(Some(52));
                ui.policy_reply(52, true);
                ui.sync_policy(&model);
                if !cancel {
                    assert!(ui.editing_assist(&model));
                    let native = model.settings_snapshot.as_mut().unwrap();
                    native.livepolicyversion += 1;
                    native.settingsstate.workflows.live.policy = authored;
                    ui.sync_policy(&model);
                }
                assert!(!ui.editing_assist(&model) && !ui.can_settle_assist(&model));
                assert!(matches!(
                    ui.update(&model, &mut settings, class(0.8, LiveEditDelivery::Preview))
                        .unwrap(),
                    Some(Outcome::PolicyQueued)
                ));
                assert!(matches!(
                    ui.update(
                        &model,
                        &mut settings,
                        Message::Region(regions::Action::Toggle)
                    )
                    .unwrap(),
                    Some(Outcome::PolicyQueued)
                ));
            }
        }
    }

    #[test]
    fn deferred_policy_availability_retires_with_the_pick_context() {
        use crate::generated::*;
        for replace_hold in [false, true] {
            let mut model = crate::view_model::test_support::bootstrapped();
            let mut settings = crate::view::settings::installed_settings_model();
            let mut ui = Component::default();
            let mut layer = default_liveassistlayer().unwrap();
            layer.id.value = 3;
            model
                .settings_snapshot
                .as_mut()
                .unwrap()
                .settingsstate
                .workflows
                .live
                .policy
                .layers
                .push(layer.clone());
            let state = model.live_snapshot.as_mut().unwrap();
            state.hold = LiveHoldPhase::Held;
            state.heldselection = 7;
            let click = LiveAssistClick {
                frame: state.frame.clone(),
                layer: layer.id,
                policyversion: 1,
                editrevision: 1,
                x: 2,
                y: 3,
                seed: None,
            };
            ui.admit_click(4, click, 7, default_livepolicyregion().unwrap().binding);
            ui.update(
                &model,
                &mut settings,
                Message::Assist(assist::Action::Gain(3.0)),
            )
            .unwrap();
            assert!(ui.editing_assist(&model) && ui.can_settle_assist(&model));
            if replace_hold {
                model.live_snapshot.as_mut().unwrap().heldselection += 1;
            } else {
                model.settings_snapshot.as_mut().unwrap().livepolicyversion += 1;
            }
            assert!(!ui.editing_assist(&model));
            ui.click_reply(4, None);
            ui.sync_policy(&model);
            assert!(!ui.can_settle_assist(&model) && !ui.edit_pending());
            assert!(ui.deferred_assist.actions.is_empty());
        }
    }

    #[test]
    fn pending_layer_previews_coalesce_only_adjacent_edits_of_one_slider() {
        use crate::generated::*;
        use crate::view::shared::image_assist::{Change, Message as Input, RecipeEdit};
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut settings = crate::view::settings::installed_settings_model();
        let mut ui = Component::default();
        for id in [3, 7] {
            let mut layer = default_liveassistlayer().unwrap();
            layer.id.value = id;
            model
                .settings_snapshot
                .as_mut()
                .unwrap()
                .settingsstate
                .workflows
                .live
                .policy
                .layers
                .push(layer);
        }
        model.live_snapshot.as_mut().unwrap().hold = LiveHoldPhase::Held;
        let smooth = |v| Input::from(RecipeEdit::Smoothing(v));
        for (layer, input) in [
            (3, smooth(1)),
            (3, smooth(2)),
            (3, RecipeEdit::Connected(true).into()),
            (3, smooth(3)),
            (7, smooth(1)),
            (3, smooth(4)),
            (3, RecipeEdit::High(0.9).into()),
            (3, smooth(5)),
            (3, Input::Finish),
            (3, smooth(6)),
            (3, Input::Edit(Change::Opacity(0.35))),
            (3, smooth(7)),
        ] {
            ui.update(
                &model,
                &mut settings,
                Message::AssistLayer(layer, assist::Action::Editor(input)),
            )
            .unwrap();
        }
        ui.update(
            &model,
            &mut settings,
            Message::Assist(assist::Action::Apply),
        )
        .unwrap();
        let high = default_imageassistrecipe().unwrap().edge.high;
        for (id, radius, connected, threshold) in [
            (3, 2, false, high),
            (3, 2, true, high),
            (3, 3, true, high),
            (7, 1, false, high),
            (3, 4, true, high),
            (3, 4, true, 0.9),
            (3, 5, true, 0.9),
            (3, 6, true, 0.9),
            (3, 7, true, 0.9),
        ] {
            let policy = ui.next_policy(&model).unwrap();
            assert_eq!(policy.delivery, LiveEditDelivery::Preview);
            let classes::Mutation::LiveLayerEdit(replace) = policy.mutation else {
                panic!("expected layer edit")
            };
            let layer = replace.value.unwrap();
            assert_eq!(
                (
                    layer.id.value,
                    layer.recipe.edge.smoothing,
                    layer.recipe.connected
                ),
                (id, radius, connected)
            );
            assert_eq!(layer.recipe.edge.high, threshold);
            ui.policy_sent(Some(1));
            ui.policy_reply(1, true);
        }
        assert_eq!(
            ui.next_policy(&model).unwrap().delivery,
            LiveEditDelivery::Apply
        );
    }

    #[test]
    fn queued_region_choices_follow_their_original_capture() {
        use crate::generated::*;
        use crate::presentation_surface as surface;
        use crate::view_model::test_support::{
            bootstrapped, draw_live_image, live_image, screen_editing,
        };

        for source in LIVE_SOURCE_VALUES {
            for (move_crop, new_session) in [(false, false), (true, false), (false, true)] {
                surface::reset_test_releases();
                let mut model = bootstrapped();
                let mut state = screen_editing();
                state.capture.source = *source;
                state.capture.mode = LiveCaptureMode::Processing;
                let first = live_image(&state, 5, false);
                let binding = first.capture.spatial_binding();
                let mut layer = default_liveassistlayer().unwrap();
                layer.id.value = 9;
                layer.binding = Some(binding.clone());
                layer.recipe.seeds.push(AssistSeed {
                    operation: AssistSeedOperation::Add,
                    x: 4,
                    y: 6,
                });
                let area = VisualRegion {
                    x: binding.sampled.x + 3,
                    y: binding.sampled.y + 5,
                    width: 15,
                    height: 17,
                };
                let installed = &mut model
                    .settings_snapshot
                    .as_mut()
                    .unwrap()
                    .settingsstate
                    .workflows
                    .live;
                installed.policy.layers.push(layer.clone());
                let mut region = default_livepolicyregion().unwrap();
                region.binding = binding.clone();
                region.area = area.clone();
                installed.policy.regions.push(region);
                state.frame = first.frame.clone();
                model.live_snapshot = Some(state.clone());
                let first_read = draw_live_image(&mut model, &first, 1);

                let mut ui = Component::default();
                let mut settings = crate::view::settings::installed_settings_model();
                let click = LiveAssistClick {
                    frame: first.frame.clone(),
                    layer: layer.id.clone(),
                    policyversion: 1,
                    editrevision: 1,
                    x: 2,
                    y: 3,
                    seed: None,
                };
                ui.admit_click(93, click, state.heldselection, binding.clone());
                let choice = |binding: &LiveSpatialBinding| {
                    Message::AssistLayer(
                        layer.id.value,
                        assist::Action::Domain(Some((binding.clone(), area.clone()))),
                    )
                };
                assert!(
                    ui.update(&model, &mut settings, choice(&binding))
                        .unwrap()
                        .is_none()
                );
                drop(first_read);
                if move_crop {
                    state.capture.committed.x += 1;
                }
                if new_session {
                    state.capture.identity.session += 1;
                }
                let later = live_image(&state, 6, false);
                state.frame = later.frame.clone();
                model.live_snapshot = Some(state);
                let later_read = draw_live_image(&mut model, &later, 2);
                ui.click_reply(93, None);
                ui.finish_deferred(&model);
                let live = &model
                    .settings_snapshot
                    .as_ref()
                    .unwrap()
                    .settingsstate
                    .workflows
                    .live;
                let edited = &ui.displayed_policy(live).layers[0];
                let unchanged_mapping = !move_crop && !new_session;
                if unchanged_mapping {
                    assert_eq!(edited.domain.as_ref(), Some(&area));
                    assert_eq!(edited.recipe.seeds, layer.recipe.seeds);
                    assert_eq!(edited.binding, layer.binding);
                    ui.update(
                        &model,
                        &mut settings,
                        Message::AssistLayer(layer.id.value, assist::Action::Domain(None)),
                    )
                    .unwrap();
                    assert_eq!(ui.displayed_policy(live).layers[0], layer);
                } else {
                    assert_eq!(edited, &layer);
                    // Even a freshly drawn region cannot relocate existing connected seeds.
                    assert!(
                        ui.update(
                            &model,
                            &mut settings,
                            choice(&later.capture.spatial_binding())
                        )
                        .unwrap()
                        .is_none()
                    );
                    assert_eq!(ui.displayed_policy(live).layers[0], layer);
                }
                drop(later_read);
                assert!(
                    ui.update(&model, &mut settings, choice(&binding))
                        .unwrap()
                        .is_none()
                );
            }
        }
        surface::reset_test_releases();
    }

    #[test]
    fn workspace_pointer_owns_region_release_and_assist_click_across_draw_changes() {
        use crate::generated::*;
        use crate::presentation_surface as surface;
        use crate::view::shared::image_assist::{ClickTool, Message as AssistInput};
        use crate::view_model::test_support::{
            bootstrapped, draw_live_image, live_image, live_upscale_surface, screen_editing,
        };
        use iced::mouse::{Button, Event as Mouse};

        surface::reset_test_releases();
        let mut model = bootstrapped();
        let mut state = screen_editing();
        state.capture.mode = LiveCaptureMode::Processing;
        let first = live_image(&state, 5, false);
        state.frame = first.frame.clone();
        model.live_snapshot = Some(state.clone());
        let first_read = draw_live_image(&mut model, &first, 1);
        let native = model.live_draw().unwrap().surface;
        let mut ui = Component::default();
        let mut settings = crate::view::settings::installed_settings_model();
        let mut tree = LiveTree::new();
        let press = || Mouse::ButtonPressed(Button::Left);
        let release = || Mouse::ButtonReleased(Button::Left);
        let motion = || Mouse::CursorMoved {
            position: iced::Point::ORIGIN,
        };
        let new_region = || Message::Region(regions::Action::New(LiveRuleKind::Background));
        // Every message below passes through the actual Iced shader, workspace mapper and page reducer.
        let pointer = |tree: &mut LiveTree,
                       ui: &mut Component,
                       model: &ApplicationModel,
                       settings: &mut crate::view::settings::SettingsModel,
                       displayed,
                       event,
                       offset| {
            let m = tree.pointer(
                ui.view(model, settings, Some(displayed), 1280.0),
                event,
                offset,
            )?;
            ui.update(model, settings, m).unwrap()
        };
        ui.update(&model, &mut settings, Message::Panel(Panel::Regions))
            .unwrap();
        ui.update(&model, &mut settings, new_region()).unwrap();
        let gate = model
            .begin_intent(ApplicationIntentEndpoint::LiveResume)
            .unwrap();
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                native,
                press(),
                0.0
            )
            .is_some()
        );
        let mut later = live_image(&state, 6, false);
        later.analyzed = true;
        state.frame = later.frame.clone();
        model.live_snapshot = Some(state.clone());
        let later_read = draw_live_image(&mut model, &later, 2);
        let current = model.live_draw().unwrap().surface;
        drop(first_read);
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                motion(),
                17.0
            )
            .is_some()
        );
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                release(),
                22.0
            )
            .is_some()
        );
        assert!(ui.regions.stroke_binding().is_none());
        let live = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .clone();
        let released = ui.displayed_policy(&live).clone();
        assert!(released.regions.last().unwrap().area.width > 1);
        assert!(ui.next_policy(&model).is_none());
        // Selecting a handle without moving it cannot apply or cancel the queued release.
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                press(),
                0.0
            )
            .is_none()
        );
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                release(),
                0.0
            )
            .is_none()
        );
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                press(),
                0.0
            )
            .is_none()
        );
        assert!(ui.regions.stroke_binding().is_some());
        let untouched = tree
            .pointer(
                ui.view(&model, &settings, Some(current), 1280.0),
                release(),
                0.0,
            )
            .unwrap();
        model.set_drawable_live(None);
        assert!(
            ui.update(&model, &mut settings, untouched)
                .unwrap()
                .is_none()
        );
        assert!(ui.regions.stroke_binding().is_none());
        model.set_drawable_live(Some(current));
        surface::record_workspace_draw(current, surface::Placement::Contain);

        ui.update(&model, &mut settings, new_region()).unwrap();
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                press(),
                0.0
            )
            .is_some()
        );
        assert_eq!(
            ui.displayed_policy(&live).regions.len(),
            released.regions.len() + 1
        );
        // The shader has finished this pointer before its release reaches the reducer.
        let terminal = tree
            .pointer(
                ui.view(&model, &settings, Some(current), 1280.0),
                release(),
                10.0,
            )
            .unwrap();
        drop(later_read);
        assert!(
            ui.update(&model, &mut settings, terminal)
                .unwrap()
                .is_some()
        );
        assert!(ui.regions.stroke_binding().is_none());
        assert_eq!(ui.displayed_policy(&live), &released);
        assert!(ui.next_policy(&model).is_none());
        model.reduce_reply(gate, Ok(ApplicationReply::LiveResume(state.clone())));
        for (id, delivery, operation) in [
            (61, LiveEditDelivery::Preview, LiveListOperation::Insert),
            (62, LiveEditDelivery::Preview, LiveListOperation::Replace),
            (63, LiveEditDelivery::Commit, LiveListOperation::Replace),
        ] {
            let command = ui.next_policy(&model).unwrap();
            assert_eq!(command.delivery, delivery);
            let classes::Mutation::LiveRegionEdit(edit) = command.mutation else {
                panic!("expected region")
            };
            assert_eq!(edit.index as usize, live.policy.regions.len());
            assert_eq!(edit.operation, operation);
            if delivery == LiveEditDelivery::Commit {
                assert_eq!(edit.value.as_ref(), released.regions.last());
            }
            ui.policy_sent(Some(id));
            ui.policy_reply(id - 1, true);
            assert!(ui.next_policy(&model).is_none());
            ui.policy_reply(id, true);
            assert_eq!(ui.displayed_policy(&live), &released);
        }
        assert!(ui.next_policy(&model).is_none());

        let read = draw_live_image(&mut model, &later, 3);
        let current = model.live_draw().unwrap().surface;
        // The earlier Commit is now acknowledged, but still awaits Settings.
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                press(),
                0.0
            )
            .is_some()
        );
        let terminal = tree
            .pointer(
                ui.view(&model, &settings, Some(current), 1280.0),
                release(),
                0.0,
            )
            .unwrap();
        model.set_drawable_live(None);
        ui.update(&model, &mut settings, terminal).unwrap();
        assert!(ui.edit_pending());
        assert_eq!(ui.displayed_policy(&live), &released);
        let mut snapshot = model.settings_snapshot.clone().unwrap();
        snapshot.revision += 1;
        snapshot.livepolicyversion += 1;
        snapshot.settingsstate.workflows.live.policy = released.clone();
        model.reduce_event(ApplicationEvent::SettingsSettingsChanged(SettingsChanged {
            snapshot,
        }));
        ui.sync_policy(&model);
        assert_eq!(
            model
                .settings_snapshot
                .as_ref()
                .unwrap()
                .settingsstate
                .workflows
                .live
                .policy,
            released
        );
        assert!(!ui.edit_pending());
        model.set_drawable_live(Some(current));
        surface::record_workspace_draw(current, surface::Placement::Contain);
        // Keep the original read alive. A different source or an equal-sized
        // crop at a new origin still invalidates the release.
        for (index, switch_source) in [false, true].into_iter().enumerate() {
            assert!(
                pointer(
                    &mut tree,
                    &mut ui,
                    &model,
                    &mut settings,
                    current,
                    press(),
                    0.0
                )
                .is_some()
            );
            let classes::Mutation::LiveRegionEdit(insert) =
                ui.next_policy(&model).unwrap().mutation
            else {
                panic!("expected insertion")
            };
            assert_eq!(insert.operation, LiveListOperation::Insert);
            assert_eq!(insert.index as usize, released.regions.len());
            let sent = 74 + index as u64;
            ui.policy_sent(Some(sent));
            let mut changed = state.clone();
            if switch_source {
                changed.capture.source = LiveSource::VideoDevice;
            } else {
                changed.capture.committed.x += 1;
            }
            let image = live_image(&changed, 7 + index as u64, false);
            changed.frame = image.frame.clone();
            model.live_snapshot = Some(changed);
            let other_read = draw_live_image(&mut model, &image, 4 + index as u64 * 2);
            let other = model.live_draw().unwrap().surface;
            assert!(
                pointer(
                    &mut tree,
                    &mut ui,
                    &model,
                    &mut settings,
                    other,
                    release(),
                    5.0
                )
                .is_some()
            );
            assert!(ui.regions.stroke_binding().is_none());
            assert_eq!(ui.displayed_policy(&live), &released);
            assert!(ui.next_policy(&model).is_none());
            ui.policy_reply(sent, true);
            assert_eq!(
                ui.next_policy(&model).unwrap().delivery,
                LiveEditDelivery::Cancel
            );
            let id = 80 + index as u64;
            ui.policy_sent(Some(id));
            ui.policy_reply(id, true);
            assert!(ui.next_policy(&model).is_none());
            drop(other_read);
            model.live_snapshot = Some(state.clone());
            model.set_drawable_live(Some(current));
            surface::record_workspace_draw(current, surface::Placement::Contain);
        }
        // Replacing the widget with the crop picker cancels the preview
        // even while the physical button remains down.
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                press(),
                0.0
            )
            .is_some()
        );
        ui.policy_sent(Some(70));
        ui.policy_reply(70, true);
        model.live_snapshot.as_mut().unwrap().capture.mode = LiveCaptureMode::Editing;
        ui.sync(&model);
        tree.visit(ui.view(&model, &settings, Some(current), 1280.0), false);
        assert!(ui.regions.stroke_binding().is_none());
        assert_eq!(
            ui.next_policy(&model).unwrap().delivery,
            LiveEditDelivery::Cancel
        );
        ui.policy_sent(Some(72));
        ui.policy_reply(72, true);
        model.live_snapshot.as_mut().unwrap().capture.mode = LiveCaptureMode::Processing;
        ui.sync(&model);
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                motion(),
                0.0
            )
            .is_none()
        );
        assert!(ui.next_policy(&model).is_none());

        // A derived product and its native input share viewer identity. A press
        // that started on the enlargement must stay ineligible on later motion.
        let derived = live_upscale_surface(&model, &later, 8);
        assert!(surface::accept_publication(derived.frame.unwrap()));
        let derived_read = surface::test_sample_read(derived.frame.unwrap());
        model.set_drawable_live(Some(derived));
        surface::record_workspace_draw(derived, surface::Placement::Contain);
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                derived,
                press(),
                0.0
            )
            .is_none()
        );
        model.set_drawable_live(Some(current));
        surface::record_workspace_draw(current, surface::Placement::Contain);
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                motion(),
                5.0
            )
            .is_none()
        );
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                release(),
                5.0
            )
            .is_none()
        );
        assert!(ui.regions.stroke_binding().is_none());
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                current,
                press(),
                0.0
            )
            .is_some()
        );
        // A same-input enlargement retires this region gesture on its real release.
        ui.policy_sent(Some(71));
        ui.policy_reply(71, true);
        model.set_drawable_live(Some(derived));
        surface::record_workspace_draw(derived, surface::Placement::Contain);
        assert!(
            pointer(
                &mut tree,
                &mut ui,
                &model,
                &mut settings,
                derived,
                release(),
                5.0
            )
            .is_some()
        );
        assert_eq!(
            ui.next_policy(&model).unwrap().delivery,
            LiveEditDelivery::Cancel
        );
        ui.policy_sent(Some(73));
        ui.policy_reply(73, true);

        let mut layer = default_liveassistlayer().unwrap();
        layer.id.value = 1;
        model
            .settings_snapshot
            .as_mut()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy
            .layers
            .push(layer);
        let state = model.live_snapshot.as_mut().unwrap();
        state.hold = LiveHoldPhase::Held;
        state.heldselection = 9;
        state.heldframe = Some(later.frame.clone());
        model.set_drawable_live(Some(current));
        surface::record_workspace_draw(current, surface::Placement::Contain);
        ui.sync(&model);
        ui.update(&model, &mut settings, Message::Panel(Panel::Assist))
            .unwrap();
        ui.update(
            &model,
            &mut settings,
            Message::Assist(assist::Action::Select(1)),
        )
        .unwrap();
        ui.update(
            &model,
            &mut settings,
            Message::AssistLayer(
                1,
                assist::Action::Editor(AssistInput::ClickTool(ClickTool::Pick)),
            ),
        )
        .unwrap();
        let picked = |out| matches!(out, Some(Outcome::Command(Command::AssistClick(..))));
        assert!(picked(pointer(
            &mut tree,
            &mut ui,
            &model,
            &mut settings,
            current,
            press(),
            0.0
        )));
        model.set_drawable_live(Some(derived));
        surface::record_workspace_draw(derived, surface::Placement::Contain);
        pointer(
            &mut tree,
            &mut ui,
            &model,
            &mut settings,
            derived,
            release(),
            0.0,
        );
        assert!(!picked(pointer(
            &mut tree,
            &mut ui,
            &model,
            &mut settings,
            derived,
            press(),
            0.0
        )));
        model.set_drawable_live(Some(current));
        surface::record_workspace_draw(current, surface::Placement::Contain);
        assert!(!picked(pointer(
            &mut tree,
            &mut ui,
            &model,
            &mut settings,
            current,
            motion(),
            2.0
        )));
        pointer(
            &mut tree,
            &mut ui,
            &model,
            &mut settings,
            current,
            release(),
            2.0,
        );
        assert!(picked(pointer(
            &mut tree,
            &mut ui,
            &model,
            &mut settings,
            current,
            press(),
            0.0
        )));
        assert!(ui.finish_spatial_input(&model).is_none());
        let mut returned = LiveTree::new();
        assert!(picked(pointer(
            &mut returned,
            &mut ui,
            &model,
            &mut settings,
            current,
            press(),
            0.0
        )));
        pointer(
            &mut returned,
            &mut ui,
            &model,
            &mut settings,
            current,
            release(),
            0.0,
        );
        ui.update(&model, &mut settings, Message::Panel(Panel::Regions))
            .unwrap();
        ui.update(&model, &mut settings, new_region()).unwrap();
        assert!(
            pointer(
                &mut returned,
                &mut ui,
                &model,
                &mut settings,
                current,
                press(),
                0.0
            )
            .is_some()
        );
        let old_release = returned
            .pointer(
                ui.view(&model, &settings, Some(current), 1280.0),
                release(),
                8.0,
            )
            .unwrap();
        let live = &model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live;
        let uncertain = ui.displayed_policy(live).clone();
        ui.policy_sent(Some(90));
        ui.disconnect_policy();
        assert!(ui.regions.stroke_binding().is_none());
        assert!(
            ui.update(&model, &mut settings, old_release)
                .unwrap()
                .is_none()
        );
        assert_eq!(ui.displayed_policy(live), &uncertain);
        assert!(!ui.edit_pending() && ui.next_policy(&model).is_none());
        drop((read, derived_read));
        surface::reset_test_releases();
    }

    #[test]
    fn assist_rows_and_recipe_controls_follow_the_layer_id_through_reorder() {
        let model = crate::view_model::test_support::bootstrapped();
        let mut settings = crate::view::settings::installed_settings_model();
        let mut component = Component::default();
        let mut tree = LiveTree::new();
        component
            .update(&model, &mut settings, Message::Panel(Panel::Assist))
            .unwrap();
        for _ in 0..2 {
            assert!(matches!(
                component.update(&model, &mut settings, Message::Assist(assist::Action::Add)),
                Ok(Some(Outcome::PolicyQueued))
            ));
        }
        let live = &model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live;
        let ids: Vec<_> = component
            .displayed_policy(live)
            .layers
            .iter()
            .map(|l| l.id.value)
            .collect();
        assert_eq!(ids.len(), 2);
        for moved in [false, true] {
            if moved {
                component
                    .update(
                        &model,
                        &mut settings,
                        Message::AssistLayer(ids[1], assist::Action::Move(-1)),
                    )
                    .unwrap();
            }
            let order: Vec<_> = component
                .displayed_policy(live)
                .layers
                .iter()
                .map(|l| l.id.value)
                .collect();
            let controls = tree.visit(component.view(&model, &settings, None, 1280.0), false);
            let position = |id| {
                controls
                    .ids
                    .iter()
                    .position(|seen| seen == &widget::Id::from(format!("live.assist.layer.{id}")))
                    .unwrap()
            };
            assert!(position(order[0]) < position(order[1]));
            assert_eq!(order[0], ids[usize::from(moved)]);
            assert!(controls.ids.contains(&widget::Id::from(format!(
                "live.assist.layer.{}.strength",
                ids[1]
            ))));
            assert!(controls.ids.contains(&widget::Id::from(format!(
                "live.assist.layer.{}.connected",
                ids[1]
            ))));
        }
    }

    #[test]
    fn empty_catalog_rows_and_writer_failures_remain_inspectable() {
        use crate::generated::*;
        let mut model = crate::view_model::test_support::bootstrapped();
        let settings = crate::view::settings::installed_settings_model();
        let mut component = Component::default();
        let mut tree = LiveTree::new();
        let mut key = default_liveclassoverride().unwrap().key;
        key.name.value = "flower".into();
        key.catalog = 3;
        model.live_catalog_rows.push(LiveCatalogPage {
            cursor: LiveCatalogCursor {
                revision: 5,
                row: 0,
                offset: 0,
            },
            next: None,
            key: Some(key),
            schema: ClassKeypointSchema {
                names: vec![],
                skeleton: vec![],
                horizontalflip: vec![],
                okssigmas: vec![],
            },
        });
        let classes = tree.visit(component.view(&model, &settings, None, 1280.0), false);
        assert!(
            classes
                .ids
                .contains(&widget::Id::from("live.class.5.0.threshold"))
        );
        for caption in [
            "flower",
            "Inherits global confidence",
            "No paired detections",
        ] {
            assert!(classes.labels.iter().any(|label| label == caption));
        }
        component.panel = Panel::Samples;
        let state = model.live_snapshot.as_mut().unwrap();
        state.collection.pressure = true;
        state.collection.pending = 2;
        state.collection.failed = 1;
        state.collection.detail = "Published directory unavailable".into();
        state.collection.segmentpath = "/published/live-pair".into();
        let samples = tree.visit(component.view(&model, &settings, None, 1280.0), false);
        for detail in [
            "2 pending",
            "1 failed",
            "Storage pressure",
            "Published directory unavailable",
            "/published/live-pair",
        ] {
            assert!(samples.labels.iter().any(|label| label.contains(detail)));
        }
    }

    #[test]
    fn video_inventory_keeps_saved_paths_and_guards_device_edits() {
        use crate::generated::{
            LiveVideoDevicesChanged, VideoDeviceAvailability, VideoDeviceFact, VideoDeviceInventory,
        };
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut settings = crate::view::settings::installed_settings_model();
        let mut component = Component::default();
        let mut tree = LiveTree::new();
        assert!(matches!(
            component.update(
                &model,
                &mut settings,
                Message::Source(LiveSource::VideoDevice)
            ),
            Ok(Some(Outcome::RefreshDevices))
        ));
        let original = settings
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .live
            .videodevicepath
            .clone();
        model.live_video_devices = Some(LiveVideoDevicesChanged {
            revision: 2,
            refreshing: false,
            inventory: VideoDeviceInventory {
                devices: vec![VideoDeviceFact {
                    name: "Camera".into(),
                    path: "/dev/video7".into(),
                    availability: VideoDeviceAvailability::Available,
                }],
                error: String::new(),
                truncated: false,
            },
        });
        model.window_width = 640;
        model.window_height = 480;
        assert!(!model.live_start_available(LiveSource::VideoDevice));
        assert_eq!(
            settings
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .live
                .videodevicepath,
            original
        );
        let controls = tree.visit(component.view(&model, &settings, None, 1280.0), false);
        assert!(controls.camera && controls.gpu && controls.refresh && controls.ttd);
        let select = || Message::VideoDevice("/dev/video7".into());
        model.live_snapshot.as_mut().unwrap().running = true;
        assert!(
            component
                .update(&model, &mut settings, select())
                .unwrap()
                .is_none()
        );
        model.live_snapshot.as_mut().unwrap().running = false;
        assert!(matches!(
            component.update(&model, &mut settings, select()),
            Ok(Some(Outcome::SettingsEdited(_)))
        ));
        assert_eq!(
            settings
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .live
                .videodevicepath,
            "/dev/video7"
        );
    }

    #[test]
    fn explicit_rate_entry_preserves_exact_fractional_caps() {
        for (text, numerator, denominator) in [
            ("60000/1001", 60000, 1001),
            ("29.97", 2997, 100),
            (".5", 5, 10),
            ("48", 48, 1),
        ] {
            assert_eq!(
                parse_rate(text),
                Some(SourceRate {
                    numerator,
                    denominator
                })
            );
        }
        for invalid in ["", "0", "0/1", "1/0", "-1", "NaN", "1.2.3"] {
            assert!(parse_rate(invalid).is_none());
        }
    }

    #[test]
    fn live_model_card_shows_the_admitted_custom_task_and_catalog_tasks() {
        use crate::generated::{FeatureId, RFDETR_PRESET_CATALOG};
        let mut card = crate::view::workflow::model_card::State::from_settings(
            FeatureId::Live,
            None,
            None,
            true,
            false,
            false,
        );
        let detection = RFDETR_PRESET_CATALOG
            .iter()
            .find(|p| p.task == ModelTask::Detection)
            .unwrap();
        let segmentation = RFDETR_PRESET_CATALOG
            .iter()
            .find(|p| p.task == ModelTask::Segmentation)
            .unwrap();
        assert!(card.task_summary(detection).starts_with("Detection · "));
        assert!(
            card.task_summary(segmentation)
                .starts_with("Segmentation · ")
        );
        card.source = ModelSelectionSource::Custom;
        let mut snapshot = crate::view_model::test_support::screen_editing();
        snapshot.running = true;
        let mut draft = crate::view_model::test_support::bootstrapped()
            .settings_snapshot
            .unwrap()
            .settingsstate;
        draft.workflows.live.modelsource = ModelSelectionSource::Custom;
        draft.workflows.live.enablemodel = true;
        draft.workflows.live.request.weightspath = "/custom/keypoints.pt".into();
        snapshot.admittedmodel = Some(crate::generated::LiveReadyModel {
            model: crate::generated::LiveModelSelection {
                selection: crate::generated::project_model_settings(&draft, FeatureId::Live)
                    .unwrap(),
                engine: draft.workflows.live.engine,
            },
            task: ModelTask::Keypoints,
            generation: 7,
            hasmasks: false,
            haskeypoints: false,
        });
        for phase in [
            LiveModelPhase::Preparing,
            LiveModelPhase::Ready,
            LiveModelPhase::Failed,
        ] {
            snapshot.modelphase = phase;
            card.admitted_task = ready_model(&snapshot, &draft).map(|ready| ready.task);
            assert_eq!(
                card.task_summary(detection),
                if phase == LiveModelPhase::Ready {
                    "Keypoints · Custom artifact"
                } else {
                    "Custom artifact"
                }
            );
        }
        snapshot.modelphase = LiveModelPhase::Ready;
        draft.workflows.live.display.confidence = 0.9;
        draft.workflows.live.ratecap.numerator = 30;
        card.admitted_task = ready_model(&snapshot, &draft).map(|ready| ready.task);
        assert_eq!(card.admitted_task, Some(ModelTask::Keypoints));
        card.source = ModelSelectionSource::Canonical;
        assert!(card.task_summary(detection).starts_with("Keypoints · "));

        let mut model = crate::view_model::test_support::bootstrapped();
        let component = Component::default();
        let mut tree = LiveTree::new();
        let mut settings = crate::view::settings::SettingsModel::default();
        settings.draft = Some(draft.clone());
        for (masks, skeletons) in [(false, false), (true, false), (false, true)] {
            let ready = snapshot.admittedmodel.as_mut().unwrap();
            ready.hasmasks = masks;
            ready.haskeypoints = skeletons;
            model.live_snapshot = Some(snapshot.clone());
            let controls = tree.visit(component.view(&model, &settings, None, 1280.0), false);
            assert_eq!(
                (controls.masks, controls.skeletons, controls.uncertainty),
                (masks, skeletons, skeletons)
            );
        }
        draft.workflows.live.engine = InferenceArtifactKind::TensorRt;
        assert!(ready_model(&snapshot, &draft).is_none());
        draft.workflows.live.engine = snapshot.admittedmodel.as_ref().unwrap().model.engine;
        draft.workflows.live.request.weightspath = "/replacement.pt".into();
        assert!(ready_model(&snapshot, &draft).is_none());
    }

    #[test]
    fn source_choice_uses_the_generated_default_and_is_editable_only_while_stopped() {
        let mut component = Component::default();
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut settings = crate::view::settings::SettingsModel::default();
        assert_eq!(
            component.source(),
            crate::generated::default_request_liveStartsource().unwrap()
        );
        assert!(model.live_start_available(LiveSource::Screen));
        assert!(!model.live_start_available(LiveSource::VideoDevice));
        component
            .update(
                &model,
                &mut settings,
                Message::Source(LiveSource::VideoDevice),
            )
            .unwrap();
        assert_eq!(component.source(), LiveSource::VideoDevice);
        model.live_snapshot.as_mut().unwrap().running = true;
        component
            .update(&model, &mut settings, Message::Source(LiveSource::Screen))
            .unwrap();
        assert_eq!(component.source(), LiveSource::VideoDevice);
    }

    #[test]
    fn camera_start_and_processing_slot_reuse_keep_the_workspace_and_aspect_controls() {
        use crate::presentation_surface::Placement;
        use crate::view_model::test_support::{
            bootstrapped, live_image, live_surface, screen_editing,
        };

        presentation_surface::reset_test_releases();
        let mut model = bootstrapped();
        model.set_foreground_feature(crate::generated::FeatureId::Live);
        let mut component = Component::default();
        let mut settings = crate::view::settings::SettingsModel::default();
        let mut tree = LiveTree::new();
        for source in crate::generated::LIVE_SOURCE_VALUES.iter().copied() {
            component
                .update(&model, &mut settings, Message::Source(source))
                .unwrap();
            let pending = model
                .begin_intent(ApplicationIntentEndpoint::LiveStart)
                .unwrap();
            tree.assert_workspace(component.view(&model, &settings, None, 1280.0), true);
            let stopped = model.live_snapshot.clone().unwrap();
            model.reduce_reply(
                pending,
                Ok(crate::generated::ApplicationReply::LiveStart(stopped)),
            );
        }

        let mut state = screen_editing();
        state.capture.mode = LiveCaptureMode::Processing;
        let preview_image = live_image(&state, 7, true);
        state.frame = preview_image.frame.clone();
        let preview = live_surface(&preview_image, 1);
        let frame = preview.frame.unwrap();
        assert!(presentation_surface::accept_publication(frame));
        model.set_drawable_live(Some(preview));
        model.live_snapshot = Some(state.clone());
        component.sync(&model);
        tree.assert_workspace(
            component.view(&model, &settings, Some(preview), 1280.0),
            true,
        );

        let preview_read = presentation_surface::test_sample_read(frame);
        presentation_surface::record_workspace_draw(preview, Placement::Fitted);
        let mut new_monitor = state.clone();
        new_monitor.capture.identity.session += 1;
        let mut new_geometry = state.clone();
        new_geometry.capture.identity.generation += 1;
        for changed in [new_monitor, new_geometry] {
            model.live_snapshot = Some(changed);
            component.sync(&model);
            tree.assert_workspace(
                component.view(&model, &settings, Some(preview), 1280.0),
                false,
            );
        }
        drop(preview_read);

        let crop = live_image(&state, 8, false);
        state.frame = crop.frame.clone();
        model.live_snapshot = Some(state.clone());
        component.sync(&model);
        let previous = live_surface(&crop, 2);
        assert!(presentation_surface::accept_publication(
            previous.frame.unwrap()
        ));
        let read = presentation_surface::test_sample_read(previous.frame.unwrap());
        model.set_drawable_live(Some(previous));
        presentation_surface::record_workspace_draw(previous, Placement::Contain);
        tree.assert_workspace(
            component.view(&model, &settings, Some(previous), 1280.0),
            false,
        );
        let replacement = live_surface(&live_image(&state, 9, false), 4);
        drop(read);
        assert!(presentation_surface::accept_publication(
            replacement.frame.unwrap()
        ));
        presentation_surface::invalidate_drawn_slot(replacement.frame.unwrap());
        model.set_drawable_live(Some(replacement));
        assert!(model.viewer_base_source().is_none());
        tree.assert_workspace(
            component.view(&model, &settings, Some(replacement), 1280.0),
            false,
        );
        presentation_surface::reset_test_releases();
    }

    #[test]
    fn recoverable_apply_preserves_draft_through_frame_and_graphics_changes() {
        use crate::generated::{ApplicationEvent, ApplicationReply, LiveChanged, LiveFailed};
        use crate::view_model::test_support::{
            bootstrapped, live_image, live_surface, screen_editing,
        };
        presentation_surface::reset_test_releases();
        let mut model = bootstrapped();
        let mut capture = screen_editing();
        let mut component = Component::default();
        let mut settings = crate::view::settings::SettingsModel::default();
        let message = |edit| Message::Crop(capture.capture.identity.clone(), edit);
        model.live_snapshot = Some(capture.clone());
        component.sync(&model);
        let preview = live_image(&capture, 3, true);
        let candidate = live_surface(&preview, 3);
        assert!(presentation_surface::accept_publication(
            candidate.frame.unwrap()
        ));
        model.set_drawable_live(Some(candidate));
        let apply = || message(CropEdit::Apply);

        // Initial offer mounts the shader. Missing, cropped and foreign draws
        // must all leave the draft and native command path untouched.
        assert!(
            component
                .update(&model, &mut settings, apply())
                .unwrap()
                .is_none()
        );
        let first_read = presentation_surface::test_sample_read(candidate.frame.unwrap());
        let mut foreign = live_image(&capture, 2, true);
        foreign.capture.identity.session += 1;
        for (image, transfer) in [(live_image(&capture, 1, false), 2), (foreign, 4)] {
            let other = live_surface(&image, transfer);
            assert!(presentation_surface::accept_publication(
                other.frame.unwrap()
            ));
            let _other_read = presentation_surface::test_sample_read(other.frame.unwrap());
            presentation_surface::record_workspace_draw(
                other,
                presentation_surface::Placement::Fitted,
            );
            assert!(
                component
                    .update(&model, &mut settings, apply())
                    .unwrap()
                    .is_none()
            );
        }
        component
            .update(
                &model,
                &mut settings,
                message(CropEdit::Width("299".into())),
            )
            .unwrap();

        presentation_surface::record_workspace_draw(
            candidate,
            presentation_surface::Placement::Fitted,
        );
        let Some(Outcome::Apply(initial)) =
            component.update(&model, &mut settings, apply()).unwrap()
        else {
            panic!("missing first draw");
        };
        assert_eq!(initial.region, capture.capture.committed);
        component
            .update(
                &model,
                &mut settings,
                message(CropEdit::Width("317".into())),
            )
            .unwrap();
        let next_image = live_image(&capture, 4, true);
        let next = live_surface(&next_image, 6);
        let next_read;
        {
            let mut tree = LiveTree::new();
            tree.assert_focused_picker(
                component.view(&model, &settings, Some(candidate), 1280.0),
                true,
            );
            assert!(presentation_surface::accept_publication(
                next.frame.unwrap()
            ));
            // A mere offer cannot borrow the previous draw's admission.
            assert!(!model.live_preview_for(next, &next_image));
            next_read = presentation_surface::test_sample_read(next.frame.unwrap());
            drop(first_read);
            assert!(presentation_surface::metadata::surface(candidate.frame.unwrap()).is_none());
            assert!(presentation_surface::drawn_live().is_none());
            model.set_drawable_live(Some(next));
            assert!(model.live_preview_matches());
            tree.assert_focused_picker(
                component.view(&model, &settings, Some(next), 1280.0),
                false,
            );
            component
                .update(
                    &model,
                    &mut settings,
                    message(CropEdit::Width("319".into())),
                )
                .unwrap();
            presentation_surface::record_workspace_draw(
                next,
                presentation_surface::Placement::Fitted,
            );
            tree.assert_focused_picker(
                component.view(&model, &settings, Some(next), 1280.0),
                false,
            );
        }
        model.set_drawable_live(None);
        capture.revision += 1;
        model.reduce_event(ApplicationEvent::LiveLiveChanged(LiveChanged {
            snapshot: capture.clone(),
        }));
        component.sync(&model);
        assert!(
            component
                .update(&model, &mut settings, apply())
                .unwrap()
                .is_none()
        );

        model.set_drawable_live(Some(next));
        let Some(Outcome::Apply(draft)) = component.update(&model, &mut settings, apply()).unwrap()
        else {
            panic!("same geometry lost draft");
        };
        assert_eq!(draft.region.width, 319);
        let apply = model
            .begin_intent(ApplicationIntentEndpoint::LiveApplyCrop)
            .unwrap();
        let mut admitted = capture.clone();
        admitted.revision += 1;
        admitted.croppending = true;
        let mut refused = admitted.clone();
        refused.revision += 1;
        refused.croppending = false;
        model.reduce_event(ApplicationEvent::LiveLiveFailed(LiveFailed {
            snapshot: refused,
            detail: "capture storage refused".into(),
        }));
        model.reduce_reply(apply, Ok(ApplicationReply::LiveApplyCrop(admitted)));
        component.sync(&model);
        assert_eq!(
            model.notices.latest().unwrap().error.detail,
            "capture storage refused"
        );
        let Some(Outcome::Apply(crop)) = component
            .update(&model, &mut settings, message(crop_editor::Edit::Apply))
            .unwrap()
        else {
            panic!("missing retry");
        };
        assert_eq!(crop.region.width, 319);
        assert_eq!(crop.identity, capture.capture.identity);
        drop(next_read);
        presentation_surface::reset_test_releases();
    }

    #[test]
    fn live_lifecycle_messages_are_distinct() {
        assert!(matches!(
            Component::default().update(
                &ApplicationModel::default(),
                &mut crate::view::settings::SettingsModel::default(),
                Message::StartRequested
            ),
            Ok(Some(Outcome::StartRequested))
        ));
        assert!(matches!(
            Component::default().update(
                &ApplicationModel::default(),
                &mut crate::view::settings::SettingsModel::default(),
                Message::StopRequested
            ),
            Ok(Some(Outcome::StopRequested))
        ));
    }
}
