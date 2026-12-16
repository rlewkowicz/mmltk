mod assist;
pub(crate) mod classes;
mod crop_editor;
mod performance;
mod profiles;
mod regions;
mod samples;
mod tracking;
pub(crate) mod video_devices;
pub use crop_editor::Edit as CropEdit;

use crate::fluent_theme::Element;
use crate::generated::{
    InferenceArtifactKind, LiveModelPhase, ModelSelectionSource, ModelTask, SourceRate,
};
use crate::generated::{LiveCaptureMode, LiveSource};
use crate::presentation_surface::{self, Surface};
use crate::view::settings::EditSchedule;
use crate::view::shared::{
    controls::{self, grid},
    status_text,
};
use crate::view::shared::{icons::Icon, tooltip::passive};
use crate::view::workflow::overlay_controls;
use crate::view_model::{ApplicationModel, LiveDraw};
use iced::widget::{column, container, row, text};

pub(crate) const VIDEO_DEVICE_ID: &str = "live.source.video_device";
const INPUT_DEBOUNCE_MS: u32 = 100;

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
        && ready.model.deployment == live.request.deployment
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
    AssistClick(crate::generated::LiveAssistClick),
}

#[derive(Debug, Clone)]
pub enum Message {
    FitRequested,
    Timing(performance::Preference, bool),
    Profile(profiles::Action),
    Deployment(crate::view::shared::deployment::Message),
    Panel(Panel),
    ClassSummary(crate::generated::LiveCatalogCursor),
    Policy(classes::Edit),
    PolicyDebounceElapsed(u64),
    PreviewDebounceElapsed(u64),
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
    NeonMasks(bool),
    MaskOpacity(f32),
    MaskOpacityFinished,
    Tracking(tracking::Edit),
    StartRequested,
    StopRequested,
    Workspace(crate::view::workspace::Message),
}

#[derive(Debug, Clone)]
pub enum Outcome {
    Profile(crate::generated::LiveProfileRequest),
    SourceEdited(EditSchedule),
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
    SettingsEdited(EditSchedule),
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
    scroll: crate::view::workflow::EditorScroll,
    timing: performance::Component,
    profiles: profiles::Editor,
    saved_source: Option<LiveSource>,
    panel: Panel,
    deferred_assist: DeferredAssist,
    assist_dirty: bool,
    class_summary: Option<crate::generated::LiveCatalogCursor>,
    class_open: bool,
    policy: classes::Draft,
    regions: regions::Editor,
    assist: assist::Editor,
    source: LiveSource,
    custom_rate: String,
    editor: Option<crop_editor::Editor>,
    fit_revision: u64,
    pub(crate) input: crate::workspace_input::Binding,
    model_card: crate::view::workflow::model_card::Component,
}

impl Default for Component {
    fn default() -> Self {
        Self {
            scroll: Default::default(),
            timing: Default::default(),
            profiles: Default::default(),
            saved_source: None,
            panel: Default::default(),
            deferred_assist: Default::default(),
            assist_dirty: false,
            class_summary: None,
            class_open: false,
            policy: Default::default(),
            regions: Default::default(),
            assist: Default::default(),
            source: crate::generated::default_request_liveStartsource()
                .expect("generated Live source default"),
            custom_rate: String::new(),
            editor: None,
            fit_revision: 0,
            input: Default::default(),
            model_card: crate::view::workflow::model_card::Component::new(
                crate::generated::FeatureId::Live,
            ),
        }
    }
}
// CLEANUP-IGNORE: Live owns its direct page view, input binding and Live model-card state.
impl Component {
    fn profiles_available(
        &self,
        model: &ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
    ) -> bool {
        model.settings_edit_available()
            && !model.native_settings_unsettled()
            && model.live_edit_dispatch_available()
            && !model.live_crop_changing()
            && model.live_snapshot.as_ref().is_some_and(|state| {
                !state.running || state.capture.mode != LiveCaptureMode::Editing
            })
            && !settings.has_local_edits()
            && !self.policy.pending()
            && !self.editing_assist(model)
    }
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
            || self.policy.click_current(model)
            || self.deferred_assist.reserves_policy
                && self.deferred_assist.context == DeferredAssist::context(model)
    }
    fn can_settle_assist(&self, model: &ApplicationModel) -> bool {
        self.policy.active() || self.editing_assist(model)
    }
    pub(crate) fn subscription(&self) -> iced::Subscription<Message> {
        iced::Subscription::batch([
            self.policy
                .debounce
                .subscription()
                .map(Message::PolicyDebounceElapsed),
            self.assist
                .debounce
                .subscription()
                .map(Message::PreviewDebounceElapsed),
        ])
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
        if self
            .class_summary
            .as_ref()
            .is_some_and(|cursor| !model.has_live_catalog_row(cursor))
        {
            self.policy.finish_class_drag();
            self.class_summary = None;
            self.class_open = false;
        }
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
        self.assist.reconcile(self.policy.policy(live));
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
            // These inputs already waited behind the pick and coalesced there.
            // They are ready to submit as soon as the pick settles.
            self.policy.debounce.disarm();
            self.assist.debounce.disarm();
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
        if self.policy.click_pending()
            && !matches!(
                action,
                assist::Action::Add
                    | assist::Action::AddFor(_)
                    | assist::Action::Select(_)
                    | assist::Action::Close
                    | assist::Action::ChooseRegion
            )
        {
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
        if matches!(
            action,
            assist::Action::Editor(crate::view::shared::image_assist::Message::Finish)
        ) {
            self.policy.debounce.disarm();
            self.policy.end_assist_slider();
            self.assist.debounce.disarm();
            return Some(Outcome::PolicyQueued);
        }
        if !self.policy.accepts_edits()
            && action.reserves_policy(owner, self.policy.policy(live))
            && !matches!(action, assist::Action::Cancel)
        {
            return None;
        }
        let slider = action.slider(owner);
        let outcome = match self
            .assist
            .update(model, self.policy.policy(live), owner, action)
        {
            Some(assist::Result::Edit(edit)) => {
                self.assist_dirty = true;
                return self
                    .policy
                    .queue_with_slider(edit, &live.policy, slider)
                    .is_none()
                    .then_some(Outcome::PolicyQueued);
            }
            Some(assist::Result::Preview) => {
                self.assist.debounce.disarm();
                Some(Outcome::PreviewQueued)
            }
            None => None,
        };
        self.policy.end_assist_slider();
        outcome
    }
    fn select_panel(&mut self, model: &ApplicationModel, panel: Panel) -> Option<Outcome> {
        if self.panel == panel {
            return None;
        }
        let settled = self.finish_editor_input(model);
        self.panel = panel;
        settled
    }

    pub(crate) fn finish_editor_input(&mut self, model: &ApplicationModel) -> Option<Outcome> {
        let spatial = self.finish_spatial_input(model);
        if self.policy.finish_class_drag() {
            Some(Outcome::PolicyQueued)
        } else {
            spatial
        }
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

    pub(crate) fn admit_click(&mut self, id: u64, request: crate::generated::LiveAssistClick) {
        self.policy.admit_click(id, request);
    }
    pub(crate) fn click_reply(&mut self, id: u64, admission: Option<u64>) {
        self.policy.click_reply(id, admission);
    }
    pub(crate) fn disconnect_policy(&mut self) {
        self.profile_reply(false);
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
        self.timing.sync(model.live_snapshot.as_ref());
        self.sync_policy(model);
        self.assist.sync(model);
        if let Some(saved) = model
            .settings_snapshot
            .as_ref()
            .map(|state| state.settingsstate.workflows.live.source)
            && self.saved_source != Some(saved)
        {
            self.saved_source = Some(saved);
            self.source = saved;
        }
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
            capture.filter(|capture| {
                matches!(
                    capture.mode,
                    LiveCaptureMode::Editing | LiveCaptureMode::Processing
                )
            }),
        );
    }

    pub(crate) fn profile_reply(&mut self, ok: bool) {
        if self.profiles.settle(ok) {
            self.assist.reset();
            self.regions = regions::Editor::default();
        }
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
        let active = model.primary_action_active(crate::generated::FeatureId::Live);
        let source_choices = crate::generated::LIVE_SOURCE_VALUES.iter().copied().fold(
            grid(70.0, 2),
            |choices, source| {
                let (id, label, hint) = match source {
                    LiveSource::Screen => (
                        "live.source.screen",
                        "Screen",
                        "Capture a monitor through the desktop screen chooser",
                    ),
                    LiveSource::VideoDevice => (
                        VIDEO_DEVICE_ID,
                        "Video",
                        "Capture from the selected video device",
                    ),
                };
                choices.push(
                    passive(
                        controls::selected_cell(
                            id,
                            label,
                            source == self.source,
                            (settings_edit_available && !active && model.live_snapshot.is_some())
                                .then_some(Message::Source(source)),
                        )
                        .padding([6, 4]),
                        text(hint),
                    )
                    .show_on_focus(),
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
        let rate_button =
            |id: &'static str, label: &'static str, hint: String, rate: SourceRate| {
                let selected = cap.map_or(rate.numerator == 0, |cap| {
                    u64::from(cap.numerator) * u64::from(rate.denominator)
                        == u64::from(rate.numerator) * u64::from(cap.denominator)
                });
                passive(
                    controls::selected_cell(
                        id,
                        label,
                        selected,
                        settings_edit_available.then_some(Message::Rate(rate)),
                    )
                    .padding([6, 4]),
                    text(hint),
                )
                .show_on_focus()
            };
        let mut rates = grid(66.0, 2).push(rate_button(
            "live.rate.source",
            "Source",
            "Use the source cadence without a requested cap".into(),
            SourceRate {
                numerator: 0,
                denominator: 1,
            },
        ));
        if let Some(rate) = source_rate {
            rates = rates.push(rate_button(
                "live.rate.preferred",
                "Full",
                format!("Use the full source rate · {}", rate_label(rate)),
                rate.clone(),
            ));
            if let Some(denominator) = rate.denominator.checked_mul(2) {
                let half = SourceRate {
                    numerator: rate.numerator,
                    denominator,
                };
                rates = rates.push(rate_button(
                    "live.rate.half",
                    "Half",
                    format!("Use half the source rate · {}", rate_label(&half)),
                    half,
                ));
            }
        }
        let custom = iced::widget::text_input("FPS or fraction", &self.custom_rate)
            .id("live.rate.custom")
            .width(iced::Length::Fill.max(crate::view::workflow::fields::NUMBER_WIDTH))
            .on_input_maybe(settings_edit_available.then_some(Message::CustomRate));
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
            .fold(grid(64.0, 3), |choices, &engine| {
                let (name, id) = match engine {
                    InferenceArtifactKind::Weights => ("Native", "live.engine.native"),
                    InferenceArtifactKind::Onnx => ("ONNX", "live.engine.onnx"),
                    InferenceArtifactKind::TensorRt => ("TensorRT", "live.engine.tensorrt"),
                };
                choices.push(
                    controls::selected_cell(
                        id,
                        name,
                        draft.is_some_and(|s| s.engine == engine),
                        settings_edit_available.then_some(Message::Engine(engine)),
                    )
                    .padding(iced::Padding::from([7, 10])),
                )
            });
        let mut options = column![
            status_text("Engine"),
            engine_choices,
            crate::view::shared::deployment::view(
                crate::generated::FeatureId::Live,
                settings,
                settings_edit_available,
            )
            .map(Message::Deployment),
            crate::view::workflow::fields::decimal_f32(
                "Minimum model confidence",
                draft.map_or_else(
                    || crate::generated::default_workflowslivedisplayconfidence()
                        .expect("native Live confidence default"),
                    |s| s.display.confidence,
                ),
                crate::generated::constraint_workflowslivedisplayconfidence(),
                settings_edit_available,
                Message::Confidence
            ),
        ]
        .spacing(6);
        let preparation = model.live_snapshot.as_ref().filter(|s| {
            s.running && !s.cancellationrequested && s.modelphase == LiveModelPhase::Preparing
        });
        let status = model
            .live_snapshot
            .as_ref()
            .filter(|s| s.running)
            .map_or("", |s| {
                if s.cancellationrequested {
                    "Stopping Live…"
                } else {
                    match s.modelphase {
                        LiveModelPhase::Disabled => "Model disabled",
                        LiveModelPhase::Preparing => "Preparing model…",
                        LiveModelPhase::Ready => "Model ready",
                        LiveModelPhase::Failed => "Model failed",
                    }
                }
            });
        let detail = preparation.map_or("", |s| s.modelprogress.activity.as_str());
        options = options.push(
            container(
                column![
                    status_text(status).style(if preparation.is_some() {
                        crate::fluent_theme::text_warning
                    } else {
                        crate::fluent_theme::text_secondary
                    }),
                    status_text(detail).size(12),
                ]
                .spacing(4),
            )
            .id("live.model.progress")
            .height(44)
            .clip(true),
        );
        let setup: Element<'a, Message> = column![
            self.profiles
                .view(model, self.profiles_available(model, settings)),
            crate::view::shared::identified(
                "live.card.capture",
                crate::view::shared::card(
                    "Live capture",
                    "",
                    column![
                        source_choices,
                        (self.source == LiveSource::VideoDevice).then(|| video_devices::view(
                            model,
                            draft.map(|live| live.videodevicepath.as_str()),
                            settings_edit_available && !active,
                        )),
                        (self.source == LiveSource::VideoDevice).then(|| video_devices::link(
                            model,
                            draft.map(|live| live.videodevicepath.as_str()),
                            capture.filter(|capture| capture.source == LiveSource::VideoDevice),
                        )),
                        status_text("Frame rate"),
                        rates,
                        row![
                            custom,
                            controls::icon_action(
                                "live.rate.apply",
                                Icon::Apply,
                                "Apply custom frame rate",
                                false,
                                apply_rate
                            )
                        ]
                        .spacing(4)
                        .align_y(iced::Center),
                        cap.map(|r| status_text(format!("Requested cap · {}", rate_label(r)))),
                        source_rate
                            .map(|r| status_text(format!("Source rate · {}", rate_label(r)))),
                        negotiated.map(|r| status_text(format!("Negotiated rate · {}", rate_label(r)))),
                        capture.filter(|c| c.source == LiveSource::VideoDevice && !c.pixelformat.is_empty()).map(|c|
                            crate::view::shared::identified("live.capture.format", status_text(format!("Capture format · {}", c.pixelformat)))
                        ),
                        capture.and_then(|_| model.live_snapshot.as_ref()).map(|state| {
                            let between = &state.performance.timing.between;
                            let measured = (between.samples > 0 && between.averagems > 0.0)
                                .then(|| format!("{:.1} FPS", 1000.0 / between.averagems))
                                .unwrap_or_else(|| "—".into());
                            passive(
                                crate::view::shared::identified("live.capture.delivered", status_text(format!("Delivered frames · {measured}"))),
                                "Measured usable frame arrivals before rate caps. A capture card may repeat HDMI images; delivery rate does not establish distinct HDMI frames.",
                            ).for_target("Delivered frames")
                        }),
                        status_text(match self.source {
                            LiveSource::Screen =>
                                capture.filter(|c| c.sourceextent.width > 0).map_or_else(
                                    || if active {
                                        "Choose a monitor in the desktop prompt"
                                    } else {
                                        "Choose a monitor at Start"
                                    }
                                    .to_owned(),
                                    |c| format!(
                                        "Screen · {} × {}",
                                        c.sourceextent.width, c.sourceextent.height
                                    ),
                                ),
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
                    ]
                    .spacing(8),
                )
            ),
            ready.map(|ready| crate::view::shared::status_text(
                crate::view::shared::deployment::provenance(ready.deployment.as_ref())
            )),
            crate::view::workflow::gpu::view(crate::generated::FeatureId::Live, model, settings)
                .map(Message::Gpu),
            self.model_card
                .view_with(card, options.into(), Message::Model),
            tracking::view(draft, settings_edit_available),
        ]
        .spacing(crate::view::workflow::SECTION_SPACING)
        .into();
        let paired = surface.and_then(presentation_surface::drawable_prediction);
        let surface = paired.as_ref().map(|(surface, _)| *surface).or(surface);
        let preview = paired.as_ref().and_then(|(surface, content)| {
            let image = content.live_metadata()?;
            let capture = capture?;
            model
                .live_preview_for(*surface, image)
                .then_some((*surface, capture))
        });
        let picker =
            preview.and_then(|(surface, capture)| Some((surface, capture, self.editor.as_ref()?)));
        let picker_workspace = paired
            .as_ref()
            .and_then(|(_, content)| content.live_metadata())
            .map_or_else(
                || model.live_picker_workspace(),
                |image| image.capture.preview,
            );
        let draw = model.live_draw();
        let controls = model.live_controls();
        let native_binding = if self.panel == Panel::Regions {
            model.live_region_mapping().map(|(binding, _)| binding)
        } else {
            draw.as_ref()
                .and_then(LiveDraw::native)
                .map(|image| image.capture.spatial_binding())
        };
        let repaint = model.live_processing_repaint(
            paired
                .as_ref()
                .and_then(|(_, content)| content.live_metadata())
                .map(AsRef::as_ref),
        ) || (surface.is_some_and(|surface| surface.frame.is_some())
            && model.viewer_upscale_busy());
        let workspace: Element<'_, Message> = if picker_workspace {
            let image = presentation_surface::labels::view(
                presentation_surface::Program {
                    live_capture: None,
                    surface: surface.unwrap_or_else(Surface::empty),
                    show_fps: crate::workspace_fps::enabled(settings),
                    input: None,
                    local: None,
                    publish: None,
                    placement: presentation_surface::Placement::Fitted,
                    role: presentation_surface::Role::Auxiliary,
                    control_id: crop_editor::PREVIEW_ID,
                },
                presentation_surface::labels::Source::Hidden,
                repaint,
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
                .width(iced::Fill)
                .height(iced::Fill)
                .style(crate::fluent_theme::container_workspace)
                .into()
        } else {
            let editor_on =
                (self.panel == Panel::Regions && !editing_assist && self.policy.accepts_edits())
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
                        if (self.panel == Panel::Regions || self.panel == Panel::Assist)
                            && let Some(live) = draft
                        {
                            let policy = self.policy.policy(live);
                            let selected = if self.panel == Panel::Assist {
                                policy
                                    .regions
                                    .iter()
                                    .find(|r| Some(&r.area) == self.assist.selected_domain(policy))
                                    .map(|r| r.id.value)
                            } else {
                                self.regions.selected(policy).map(|(_, r)| r.id.value)
                            };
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
                                resize_handles: self.panel == Panel::Regions
                                    && gesture_source.is_some(),
                                continue_drag,
                            };
                        }
                    }
                    presentation_surface::labels::Source::Prediction(objects)
                },
            );
            let image: Element<'static, crate::view::workspace::Message> =
                crate::view::workspace::image(
                    surface.map(|mut frame| {
                        frame.fit_revision = frame.fit_revision.wrapping_add(self.fit_revision);
                        frame
                    }),
                    labels,
                    if editor_on {
                        self.input.clone()
                    } else {
                        self.input.for_source(
                            crate::generated::PresentationSourceKind::Live,
                            0,
                            None,
                        )
                    },
                    crate::workspace_fps::enabled(settings),
                    repaint,
                )
                .into();
            image.map(move |message| {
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
            })
        };
        let typography = settings.typography(model.typography());
        let crop_strip = crop_editor::strip(
            model,
            self.editor.as_ref(),
            preview.is_some(),
            typography.text_input,
        );
        let mut overlays = overlay_controls::cells(
            draft.is_some_and(|s| s.display.labels),
            draft.is_some_and(|s| s.display.masks),
            draft.is_some_and(|s| s.display.boxes),
            draft.is_some_and(|s| s.display.skeletons),
            settings_edit_available,
            settings_edit_available,
            ["live.labels", "live.masks", "live.boxes", "live.keypoints"],
            [true, true],
            Message::Overlay,
        );
        let first = overlay_controls::toolbar(overlays.by_ref().take(3));
        let second = overlay_controls::toolbar(overlays).push(
            controls::toggle_cell(
                "Neon masks",
                draft.is_some_and(|s| s.display.neonmasks),
                settings_edit_available,
                Message::NeonMasks,
            )
            .id("live.neon-masks")
            .width(iced::Length::Shrink)
            .padding(0),
        );
        let opacity = draft.map(|live| {
            let range = crate::view::shared::image_assist::bounds(
                crate::generated::constraint_workflowslivedisplaymaskopacity(),
            );
            crate::view::shared::image_assist::scalar(
                "live.mask-opacity".into(),
                "Neon opacity (%)",
                live.display.maskopacity * 100.0,
                range.start() * 100.0..=range.end() * 100.0,
                1.0,
                |v| Message::MaskOpacity(v / 100.0),
                Message::MaskOpacityFinished,
            )
        });
        let [upscale, annotate] = crate::view::image_viewer::product_actions(
            crate::generated::FeatureId::Live,
            !picker_workspace
                && model.annotation_import_available()
                && !settings.has_local_edits()
                && controls.is_some(),
            controls.as_ref().and_then(|d| {
                let (source, document) = d.base_source();
                model.upscale_kernel_for_draw(source, document, d.surface)
            }),
            model.requested_upscale.as_ref().map(|r| r.kernel),
            !picker_workspace
                && model.upscale_available_for(controls.as_ref().map(|d| d.base_source().0)),
        );
        let display = column![
            row![
                container(first).center_x(iced::Fill),
                container(column![opacity]).center_x(iced::Fill)
            ]
            .align_y(iced::Center),
            row![
                container(second).center_x(iced::Fill),
                container(upscale.map(Message::Product)).center_x(iced::Fill)
            ]
            .align_y(iced::Center)
        ]
        .spacing(4)
        .width(iced::Fill);
        let secondary = column![
            row![
                annotate.map(Message::Product),
                controls::icon_action(
                    "live.fit",
                    Icon::Fit,
                    "Fit image",
                    false,
                    (!picker_workspace && surface.is_some()).then_some(Message::FitRequested)
                ),
                skeletons.then(|| crate::view::shared::identified(
                    "live.uncertainty",
                    crate::view::workflow::fields::toggle(
                        "Joint uncertainty",
                        draft.is_some_and(|s| s.display.uncertainty),
                        settings_edit_available,
                        Message::Uncertainty
                    )
                ))
            ]
            .spacing(8)
            .align_y(iced::Center),
            (!picker_workspace).then(|| samples::retention(model, controls.as_ref()))
        ]
        .spacing(4);
        let workspace = column![
            workspace,
            crop_strip,
            display,
            iced::widget::scrollable(secondary)
                .id("live.secondary.scroll")
                .height((typography.primary * 6.0 + 22.0).max(106.0))
                .width(iced::Fill)
                .direction(iced::widget::scrollable::Direction::Vertical(
                    super::compact_scrollbar().spacing(0)
                ))
                .style(crate::fluent_theme::scrollable_default),
        ]
        .spacing(4)
        .height(iced::Fill);
        let panels = [
            (Panel::Classes, "Classes"),
            (Panel::Regions, "Regions"),
            (Panel::Assist, "Assist"),
            (Panel::Samples, "Samples"),
        ]
        .into_iter()
        .fold(grid(70.0, 2), |r, (panel, label)| {
            r.push(controls::choice(
                format!("live.panel.{label}"),
                label,
                self.panel == panel,
                Some(Message::Panel(panel)),
            ))
        });
        let mut advanced = column![panels].spacing(8);
        if editing_assist && matches!(self.panel, Panel::Classes | Panel::Regions) {
            advanced = advanced.push(iced::widget::text(
                "Apply or cancel the pending Assist recipe before changing other policy settings.",
            ));
        }
        if let Some(live) = draft {
            let policy = self.policy.policy(live);
            advanced = advanced.push(
                if !self.policy.accepts_edits() && self.panel != Panel::Samples {
                    self.policy.recovery()
                } else {
                    match self.panel {
                        Panel::Classes => classes::view(
                            model,
                            policy,
                            live.display.confidence,
                            !editing_assist,
                            self.class_summary.as_ref(),
                            self.class_open,
                            controls.as_ref().and_then(|draw| {
                                let state = model.live_snapshot.as_ref()?;
                                if state.heldcatalog.is_some() {
                                    return draw.held();
                                }
                                let image = draw.native()?;
                                (image.analyzed
                                    && state.admittedmodel.as_ref().is_some_and(|model| {
                                        model.generation == image.modelgeneration
                                    }))
                                .then_some(image)
                            }),
                        ),
                        Panel::Regions => column![
                            self.regions.view(
                                policy,
                                &model.live_catalog_rows,
                                !editing_assist,
                                native_binding.as_ref(),
                                capture.map_or(&[], |capture| capture.regions.as_slice()),
                            ),
                            samples::save_fps(model, live)
                        ]
                        .spacing(10)
                        .into(),
                        Panel::Assist => self.assist.view(
                            model,
                            policy,
                            self.policy.pending(),
                            self.can_settle_assist(model),
                            controls.as_ref(),
                        ),
                        Panel::Samples => samples::view(model, live, settings_edit_available),
                    }
                },
            );
        }
        crate::view::workflow::Regions::new(
            crate::generated::FeatureId::Live,
            setup,
            workspace.into(),
            crate::view::shared::identified(
                "live.card.tools",
                crate::view::shared::card("Inspector", "", advanced),
            ),
            self.timing.view(model.live_snapshot.as_ref()),
        )
        .with_editor_footer(
            crate::view::workflow::primary_action(
                crate::generated::FeatureId::Live,
                if preparation.is_some() {
                    crate::view::workflow::PrimaryActivity::Preparing
                } else {
                    active.into()
                },
                (!settings.has_local_edits() && model.live_start_available(self.source))
                    .then_some(Message::StartRequested),
                model
                    .live_stop_available()
                    .then_some(Message::StopRequested),
            ),
            &self.scroll,
        )
        .render(width)
    }

    pub fn update(
        &mut self,
        model: &ApplicationModel,
        settings: &mut crate::view::settings::SettingsModel,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let outcome = match message {
            Message::Timing(preference, value) => {
                self.timing.set(preference, value);
                return Ok(None);
            }
            Message::FitRequested => {
                self.fit_revision = self.fit_revision.wrapping_add(1);
                return Ok(None);
            }
            Message::Profile(action) => {
                let available = self.profiles_available(model, settings)
                    && (!matches!(action, profiles::Action::Load)
                        || !model.primary_action_active(crate::generated::FeatureId::Live));
                return Ok(self.profiles.update(action, available));
            }
            Message::ClassSummary(cursor) => {
                if self.panel == Panel::Classes && model.has_live_catalog_row(&cursor) {
                    self.class_open =
                        self.class_summary.as_ref() != Some(&cursor) || !self.class_open;
                    self.class_summary = Some(cursor);
                    return Ok(self
                        .policy
                        .finish_class_drag()
                        .then_some(Outcome::PolicyQueued));
                }
                return Ok(None);
            }
            Message::Panel(panel) => return Ok(self.select_panel(model, panel)),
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
            Message::Policy(
                classes::Edit::Class(..)
                | classes::Edit::Maximum(..)
                | classes::Edit::MaskOrder(..)
                | classes::Edit::ReleaseClass(_),
            ) if self.editing_assist(model) => {
                return Ok(None);
            }
            Message::Policy(e) => {
                if let Some(s) = &model.settings_snapshot {
                    self.deferred_assist.last_slider = None;
                    if self
                        .policy
                        .queue(e, &s.settingsstate.workflows.live.policy)
                        .is_some()
                    {
                        return Ok(None);
                    }
                }
                Outcome::PolicyQueued
            }
            Message::PolicyDebounceElapsed(generation) => {
                return Ok(self
                    .policy
                    .debounce
                    .expire(generation)
                    .then_some(Outcome::PolicyQueued));
            }
            Message::PreviewDebounceElapsed(generation) => {
                return Ok(self
                    .assist
                    .debounce
                    .expire(generation)
                    .then_some(Outcome::PreviewQueued));
            }
            Message::Region(a)
                if self.editing_assist(model)
                    && !matches!(a, regions::Action::Select(_) | regions::Action::Close) =>
            {
                return Ok(None);
            }
            Message::Region(action) => {
                #[cfg(target_arch = "wasm32")]
                if presentation_surface::surface_trace_enabled() {
                    presentation_surface::emit_surface_trace(&format!(
                        "{{\"event\":\"iced.live.region_input\",\"new\":{},\"active\":{},\"policy_pending\":{}}}",
                        matches!(action, regions::Action::New(_)),
                        self.regions.active(),
                        self.policy.pending(),
                    ));
                }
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
            Message::Assist(action) => {
                let settled = if matches!(action, assist::Action::AddFor(_)) {
                    self.select_panel(model, Panel::Assist)
                } else {
                    None
                };
                return Ok(self.assist_input(model, None, action).or(settled));
            }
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
                #[cfg(target_arch = "wasm32")]
                if gesture.kind != Viewport && presentation_surface::surface_trace_enabled() {
                    presentation_surface::emit_surface_trace(&format!(
                        "{{\"event\":\"iced.live.spatial_input\",\"panel_matches\":{},\"mapping\":{},\"begin\":{},\"kind\":\"{:?}\",\"pressed\":{},\"x\":{},\"y\":{},\"region_active\":{},\"stroke\":{},\"editing_assist\":{},\"accepts_edits\":{}}}",
                        self.panel == panel,
                        mapping.is_some(),
                        begin,
                        gesture.kind,
                        gesture.sample.pressed,
                        gesture.sample.content_x,
                        gesture.sample.content_y,
                        self.regions.active(),
                        self.regions.stroke_binding().is_some(),
                        self.editing_assist(model),
                        self.policy.accepts_edits(),
                    ));
                }
                if self.panel != panel || gesture.kind == Viewport {
                    return Ok(None);
                }
                if gesture.kind == Cancel || (panel == Panel::Assist && !gesture.sample.pressed) {
                    return Ok(self.finish_spatial_input(model));
                }
                // Only the physical button press can start editing. A later motion
                // retains this stroke, even if the accepted image revision changes.
                if !begin
                    && if panel == Panel::Assist {
                        !self.assist.continues_paint()
                    } else {
                        self.regions.stroke_binding().is_none()
                    }
                {
                    return Ok(None);
                }
                let Some((binding, _frame)) = mapping.as_ref() else {
                    return Ok(self.finish_spatial_input(model));
                };
                let Some(settings) = &model.settings_snapshot else {
                    return Ok(None);
                };
                let live = &settings.settingsstate.workflows.live;
                match panel {
                    Panel::Regions => {
                        if self.editing_assist(model)
                            || !self.policy.accepts_edits()
                            || model
                                .live_region_mapping()
                                .is_none_or(|(current, _)| current != *binding)
                        {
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
                    Panel::Assist if !self.policy.pending() || self.assist.choosing_region() => {
                        let Some(draw) = model.live_draw().filter(|draw| {
                            draw.native()
                                .is_some_and(|image| image.capture.spatial_binding() == *binding)
                        }) else {
                            return Ok(self.finish_spatial_input(model));
                        };
                        let clicked =
                            self.assist
                                .click(model, self.policy.policy(live), &draw, gesture);
                        return Ok(match clicked {
                            Some(assist::ClickResult::Command(command)) => {
                                Some(Outcome::Command(command))
                            }
                            Some(assist::ClickResult::Domain(layer, binding, area)) => self
                                .assist_input(
                                    model,
                                    Some(layer),
                                    assist::Action::Domain(Some((binding, area))),
                                ),
                            None => None,
                        });
                    }
                    _ => return Ok(None),
                }
            }
            Message::Source(source) => {
                if !model.primary_action_active(crate::generated::FeatureId::Live)
                    && model.live_snapshot.is_some()
                    && model.settings_edit_available()
                {
                    self.source = source;
                    return Ok(Some(Outcome::SourceEdited(settings.edit(
                        crate::view::settings::EditCadence::Immediate,
                        |draft| crate::generated::edit_workflowslivesource(draft, source),
                    )?)));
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
            Message::Deployment(crate::view::shared::deployment::Message::Browse(id)) => {
                Outcome::Dialog(id)
            }
            Message::Deployment(message) => {
                Outcome::SettingsEdited(crate::view::shared::deployment::update(
                    crate::generated::FeatureId::Live,
                    settings,
                    message,
                )?)
            }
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
            Message::Engine(value) => Outcome::SettingsEdited(settings.edit_group(
                crate::view::settings::EditCadence::Immediate,
                |draft| {
                    let mut edits = vec![crate::generated::edit_workflowsliveengine(draft, value)];
                    if value == InferenceArtifactKind::Weights
                        && draft.workflows.live.request.deployment.is_some()
                    {
                        edits.push(crate::generated::edit_workflowsliverequestdeployment(
                            draft, false,
                        ));
                    }
                    edits
                },
            )?),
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
            Message::Tracking(edit) => Outcome::SettingsEdited(tracking::update(settings, edit)?),
            Message::NeonMasks(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                    crate::generated::edit_workflowslivedisplayneonmasks(draft, value)
                })?,
            ),
            Message::MaskOpacity(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowslivedisplaymaskopacity(draft, value)
                })?,
            ),
            Message::MaskOpacityFinished => Outcome::SettingsEdited(EditSchedule::FlushNow),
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
        if let Outcome::SettingsEdited(EditSchedule::Debounce(generation)) = outcome {
            settings.debounce.set_delay(generation, INPUT_DEBOUNCE_MS);
        }
        Ok(Some(outcome))
    }
}

#[cfg(test)]
pub(crate) use tests::LiveTree;

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::ApplicationIntentEndpoint;

    use iced::advanced::{Layout, layout, renderer::Headless, widget};
    use iced::keyboard::{
        self, Key,
        key::{Code, Named},
    };

    fn key_press(key: Key, code: Code) -> iced::Event {
        let text = match &key {
            Key::Character(s) => Some(s.clone()),
            _ => None,
        };
        iced::Event::Keyboard(keyboard::Event::KeyPressed {
            modified_key: key.clone(),
            key,
            physical_key: keyboard::key::Physical::Code(code),
            location: keyboard::Location::Standard,
            modifiers: keyboard::Modifiers::empty(),
            text,
            repeat: false,
        })
    }

    #[derive(Default)]
    struct LiveControls {
        ids: Vec<widget::Id>,
        bounds: std::collections::HashMap<widget::Id, iced::Rectangle>,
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
            if let Some(id) = id {
                self.bounds.insert(id.clone(), bounds);
            }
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
        width: f32,
        renderer: iced::Renderer,
        tree: widget::Tree,
    }

    impl LiveTree {
        pub(crate) fn new() -> Self {
            Self {
                width: 1280.0,
                renderer: iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
                    Default::default(),
                    Some("wgpu"),
                ))
                .unwrap(),
                tree: widget::Tree::empty(),
            }
        }

        fn visit(&mut self, page: Element<'_, Message>, focus_width: bool) -> LiveControls {
            self.visit_width(page, focus_width, 1280.0)
        }
        fn visit_width(
            &mut self,
            page: Element<'_, Message>,
            focus_width: bool,
            width: f32,
        ) -> LiveControls {
            let mut controls = LiveControls {
                focus_width,
                ..Default::default()
            };
            self.operate(page, width, &mut controls);
            controls
        }

        fn operate(
            &mut self,
            mut page: Element<'_, Message>,
            width: f32,
            operation: &mut dyn widget::Operation,
        ) {
            self.operate_page(&mut page, width, operation);
        }

        fn operate_page(
            &mut self,
            page: &mut Element<'_, Message>,
            width: f32,
            operation: &mut dyn widget::Operation,
        ) {
            self.tree.diff(&mut *page);
            let node = page.as_widget_mut().layout(
                &mut self.tree,
                &self.renderer,
                &layout::Limits::new(iced::Size::ZERO, iced::Size::new(width, 1500.0)),
            );
            page.as_widget_mut().operate(
                &mut self.tree,
                Layout::new(&node),
                &self.renderer,
                operation,
            );
        }

        pub(crate) fn pointer(
            &mut self,
            mut page: Element<'_, Message>,
            event: iced::mouse::Event,
            offset: f32,
        ) -> Option<Message> {
            self.input(&mut page, iced::Event::Mouse(event), |controls| {
                let bounds = controls.workspace_bounds.expect("Live viewer workspace");
                iced::Point::new(bounds.center_x() + offset, bounds.center_y())
            })
            .into_iter()
            .find(|m| matches!(m, Message::ImageGesture { .. }))
        }

        fn input(
            &mut self,
            page: &mut Element<'_, Message>,
            event: iced::Event,
            position: impl FnOnce(&LiveControls) -> iced::Point,
        ) -> Vec<Message> {
            self.tree.diff(&mut *page);
            let size = iced::Size::new(self.width, 1500.0);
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
            let position = position(&controls);
            let event = if matches!(
                event,
                iced::Event::Mouse(iced::mouse::Event::CursorMoved { .. })
            ) {
                iced::Event::Mouse(iced::mouse::Event::CursorMoved { position })
            } else {
                event
            };
            let mut messages = Vec::new();
            page.as_widget_mut().update(
                &mut self.tree,
                &event,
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
        }

        fn click(&mut self, mut page: Element<'_, Message>, id: &str) -> Message {
            use crate::view::shared::scroll::{FindControl, measure_control, reveal_measured};
            use iced::advanced::widget::Operation;
            use iced::futures::{StreamExt, executor::block_on};
            let target = widget::Id::from(id.to_owned());
            let reveal = measure_control(target.clone()).and_then(move |bounds| {
                reveal_measured::<Message>(target.clone(), &bounds, |b| Some(b.target))
            });
            if let Some(mut stream) = iced_runtime::task::into_stream(reveal) {
                while let Some(action) = block_on(stream.next()) {
                    if let iced_runtime::Action::Widget(mut operation) = action {
                        loop {
                            self.operate_page(&mut page, self.width, &mut *operation);
                            match operation.finish() {
                                widget::operation::Outcome::Chain(next) => operation = next,
                                _ => break,
                            }
                        }
                    }
                }
            }
            let mut find = FindControl::new(widget::Id::from(id.to_owned()));
            self.operate_page(
                &mut page,
                self.width,
                &mut widget::operation::black_box(&mut find),
            );
            let widget::operation::Outcome::Some(Some(bounds)) = find.finish() else {
                panic!("missing Live control {id}")
            };
            let point = bounds.visible().expect("revealed Live control").center();
            // Keep the same element and tree through press/release, just like a mounted row.
            let mut messages = Vec::new();
            for event in [
                iced::mouse::Event::ButtonPressed(iced::mouse::Button::Left),
                iced::mouse::Event::ButtonReleased(iced::mouse::Button::Left),
            ] {
                messages.extend(self.input(&mut page, iced::Event::Mouse(event), |_| point));
            }
            assert_eq!(messages.len(), 1, "one activation for {id}: {messages:?}");
            messages.pop().unwrap()
        }

        fn click_and_enter<'a>(
            &mut self,
            view: impl Fn() -> Element<'a, Message>,
            id: &'static str,
        ) -> [Message; 2] {
            let pointer = self.click(view(), id);
            self.operate(
                view(),
                self.width,
                &mut widget::operation::focusable::focus(id.into()),
            );
            let mut keys = self.input(
                &mut view(),
                key_press(Key::Named(Named::Enter), Code::Enter),
                |_| iced::Point::ORIGIN,
            );
            assert_eq!(keys.len(), 1, "keyboard activation of {id}");
            [pointer, keys.pop().unwrap()]
        }

        fn focused_class_threshold(
            model: &ApplicationModel,
            settings: &mut crate::view::settings::SettingsModel,
        ) -> (Component, Self) {
            let mut editor = Component::default();
            let mut mounted = Self::new();
            let open = mounted.click(editor.view(model, settings, None, 1280.0), "live.class.5.0");
            editor.update(model, settings, open).unwrap();
            mounted.operate(
                editor.view(model, settings, None, 1280.0),
                1280.0,
                &mut widget::operation::focusable::focus("live.class.5.0.threshold.value".into()),
            );
            (editor, mounted)
        }

        fn assert_workspace(&mut self, page: Element<'_, Message>, picker: bool) {
            let controls = self.visit(page, false);
            assert_eq!((controls.workspace, controls.aspect), (!picker, false));
            assert_eq!(controls.preview, picker);
            assert!(!controls.rectangle);
        }

        fn assert_focused_picker(&mut self, page: Element<'_, Message>, focus: bool) {
            let controls = self.visit(page, focus);
            assert!(controls.preview && controls.rectangle && controls.focused);
            assert!(!controls.workspace && !controls.aspect);
        }
    }

    fn install_layer(model: &mut ApplicationModel, id: u32) -> crate::generated::LiveAssistLayer {
        let mut layer = crate::generated::default_liveassistlayer().unwrap();
        layer.id.value = id;
        // CLEANUP-IGNORE: This test fixture mutates the canonical settings field directly; repeated field paths are not duplicated behavior.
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
        layer
    }

    fn held_pick_model(
        seed: Option<crate::generated::AssistSeedOperation>,
    ) -> (ApplicationModel, crate::generated::LiveAssistClick) {
        use crate::generated::*;
        let mut model = crate::view_model::test_support::bootstrapped();
        let layer = install_layer(&mut model, 3);
        let state = model.live_snapshot.as_mut().unwrap();
        state.hold = LiveHoldPhase::Held;
        state.heldselection = 7;
        let click = LiveAssistClick {
            frame: crate::view_model::test_support::visual_frame(PresentationSourceKind::Live, 1),
            layer: layer.id.clone(),
            policyversion: 1,
            editrevision: 1,
            x: 2,
            y: 3,
            seed,
            shape: AssistSeedShape::Connected,
            binding: default_livepolicyregion().unwrap().binding,
            heldselection: state.heldselection,
        };
        (model, click)
    }

    struct LivePage {
        component: Component,
        settings: crate::view::settings::SettingsModel,
        tree: LiveTree,
    }

    impl LivePage {
        fn new() -> Self {
            Self {
                component: Component::default(),
                settings: crate::view::settings::installed_settings_model(),
                tree: LiveTree::new(),
            }
        }

        // Dispatch real workspace input through the rendered widget and page reducer.
        fn pointer(
            &mut self,
            model: &ApplicationModel,
            displayed: Surface,
            event: iced::mouse::Event,
            offset: f32,
        ) -> Option<Outcome> {
            let message = self.tree.pointer(
                self.component
                    .view(model, &self.settings, Some(displayed), 1280.0),
                event,
                offset,
            )?;
            self.component
                .update(model, &mut self.settings, message)
                .unwrap()
        }
    }

    #[test]
    fn interleaved_sliders_rearm_only_their_own_trailing_timer() {
        use crate::generated::{LiveEditDelivery, default_liveclassoverride};
        use crate::message::Message as AppMessage;
        use crate::view::settings::SettingsModel;
        use crate::view::shared::image_assist::{Change, Message as Input};
        use crate::view::{router, settings};
        use iced::advanced::subscription::into_recipes;
        use iced::futures::FutureExt;

        let (model, _) = held_pick_model(None);
        let mut settings = crate::view::settings::installed_settings_model();
        let mut editor = Component::default();
        let mut tracker = iced_runtime::futures::subscription::Tracker::new();
        let (sender, mut received) = iced::futures::channel::mpsc::channel(8);
        let mut workers = Vec::new();
        let mut reconcile =
            |ui: &Component, draft: &SettingsModel, started: usize, active: usize| {
                let subscriptions = iced::Subscription::batch([
                    ui.subscription()
                        .map(router::Message::Live)
                        .map(AppMessage::Workspace),
                    draft.subscription().map(AppMessage::Settings),
                ]);
                let new = tracker.update(into_recipes(subscriptions).into_iter(), sender.clone());
                assert_eq!(new.len(), started);
                workers.extend(new);
                workers.retain_mut(|worker| worker.as_mut().now_or_never().is_none());
                assert_eq!(workers.len(), active);
                assert!(
                    received.try_recv().is_err(),
                    "cancelled timers must not deliver"
                );
            };
        let preference = |settings: &mut SettingsModel| {
            let message = settings::Message::DarkModeChanged(true);
            let Some(settings::Outcome::SettingsEdited(EditSchedule::Debounce(generation))) =
                settings::update(settings, message).unwrap()
            else {
                panic!("expected a settings deadline");
            };
            assert_eq!(settings.debounce.pending(), Some((generation, 450)));
            generation
        };
        let first = preference(&mut settings);
        reconcile(&editor, &settings, 1, 1);
        let key = default_liveclassoverride().unwrap().key;
        let input = |editor: &mut Component, settings: &mut SettingsModel, message| {
            editor.update(&model, settings, message).unwrap()
        };
        let expire_settings = |settings: &mut SettingsModel, generation| {
            settings::update(settings, settings::Message::DebounceElapsed(generation)).unwrap()
        };
        for (index, value) in [0.25, 0.5, 0.75].into_iter().enumerate() {
            let edit = classes::Edit::Class(key.clone(), Some(value), LiveEditDelivery::Preview);
            assert!(input(&mut editor, &mut settings, Message::Policy(edit)).is_none());
            reconcile(&editor, &settings, 1, if index == 0 { 2 } else { 3 });
            let opacity = assist::Action::Editor(Input::Edit(Change::Opacity(value)));
            let preview = Message::AssistLayer(3, opacity);
            assert!(input(&mut editor, &mut settings, preview).is_none());
            reconcile(&editor, &settings, 1, 3);
            if index == 1 {
                assert!(matches!(
                    input(&mut editor, &mut settings, Message::Confidence(value)),
                    Some(Outcome::SettingsEdited(EditSchedule::Debounce(2)))
                ));
                for deadline in [
                    &editor.policy.debounce,
                    &editor.assist.debounce,
                    &settings.debounce,
                ] {
                    assert_eq!(deadline.pending(), Some((2, 100)));
                }
                reconcile(&editor, &settings, 1, 3);
            }
            let unrelated = Message::CustomRate(value.to_string());
            assert!(input(&mut editor, &mut settings, unrelated).is_none());
            reconcile(&editor, &settings, 0, 3);
        }
        let current = preference(&mut settings);
        reconcile(&editor, &settings, 1, 3);
        for generation in [first, 2] {
            assert!(expire_settings(&mut settings, generation).is_none());
            for message in [
                Message::PolicyDebounceElapsed(generation),
                Message::PreviewDebounceElapsed(generation),
            ] {
                assert!(input(&mut editor, &mut settings, message).is_none());
            }
        }
        reconcile(&editor, &settings, 0, 3);
        assert!(matches!(
            input(
                &mut editor,
                &mut settings,
                Message::PreviewDebounceElapsed(3)
            ),
            Some(Outcome::PreviewQueued)
        ));
        reconcile(&editor, &settings, 0, 2);
        assert!(matches!(
            input(
                &mut editor,
                &mut settings,
                Message::PolicyDebounceElapsed(3)
            ),
            Some(Outcome::PolicyQueued)
        ));
        reconcile(&editor, &settings, 0, 1);
        let live = &model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live;
        assert_eq!(
            editor
                .displayed_policy(live)
                .classes
                .last()
                .unwrap()
                .threshold,
            0.75
        );
        settings.settle_failure(None);
        reconcile(&editor, &settings, 0, 0);
        settings.install(model.settings_snapshot.as_ref().unwrap());
        let fresh = preference(&mut settings);
        reconcile(&editor, &settings, 1, 1);
        assert!(expire_settings(&mut settings, current).is_none());
        assert!(matches!(
            expire_settings(&mut settings, fresh),
            Some(settings::Outcome::DebounceElapsed)
        ));
        reconcile(&editor, &settings, 0, 0);
    }

    #[test]
    fn cancelled_assist_pick_releases_controls_without_a_terminal_result() {
        for stopped in [false, true] {
            let (mut model, mut click) = held_pick_model(None);
            model.live_snapshot.as_mut().unwrap().heldselection = 0;
            click.heldselection = 0;
            let mut settings = crate::view::settings::installed_settings_model();
            let mut ui = Component::default();
            ui.admit_click(41, click);
            ui.click_reply(41, Some(10));
            assert!(matches!(
                ui.update(&model, &mut settings, Message::Assist(assist::Action::Add)),
                Ok(Some(Outcome::PolicyQueued))
            ));
            assert!(ui.next_policy(&model).is_none());
            ui.update(
                &model,
                &mut settings,
                Message::AssistLayer(3, assist::Action::Name("Recovered layer".into())),
            )
            .unwrap();
            let state = model.live_snapshot.as_mut().unwrap();
            state.revision = 11;
            state.running = !stopped;
            state.assistpending = false;
            state.assistresult = None;
            state.viewfailure = "Live mask refinement exceeds device byte budget".into();
            ui.sync_policy(&model);
            assert!(!ui.policy.click_pending());
            assert!(ui.deferred_assist.actions.is_empty());
            let live = &model
                .settings_snapshot
                .as_ref()
                .unwrap()
                .settingsstate
                .workflows
                .live;
            assert_eq!(ui.displayed_policy(live).layers.len(), 2);
            assert_eq!(ui.displayed_policy(live).layers[0].name, "Recovered layer");
            assert!(ui.next_policy(&model).is_some());
        }
    }

    #[test]
    fn admitted_click_settles_before_layer_edit_and_apply() {
        use crate::generated::*;
        let (mut model, click) = held_pick_model(Some(AssistSeedOperation::Add));
        let mut settings = crate::view::settings::installed_settings_model();
        let mut ui = Component::default();

        ui.update(
            &model,
            &mut settings,
            Message::Assist(assist::Action::Select(3)),
        )
        .unwrap();
        ui.admit_click(41, click.clone());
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
        assert_eq!(ui.deferred_assist.actions.len(), 3);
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
        let classes::Mutation::LiveLayerEdit(insert) = ui.next_policy(&model).unwrap().mutation
        else {
            panic!("missing independently added layer")
        };
        assert_eq!(insert.operation, LiveListOperation::Insert);
        assert_ne!(insert.value.unwrap().id.value, 3);
        ui.policy_sent(Some(43));
        ui.policy_reply(43, true);
        let edit = ui.next_policy(&model).unwrap();
        let classes::Mutation::LiveLayerEdit(m) = edit.mutation else {
            panic!("expected layer replacement")
        };
        let l = m.value.unwrap();
        assert!(l.recipe.color.enabled);
        assert_eq!(l.recipe.seeds.len(), 1);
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
    fn color_pick_applies_once_before_deferred_edits_and_apply_or_cancel() {
        use crate::generated::*;
        use crate::view::shared::image_assist::{Message as Input, RecipeEdit};
        for cancel in [false, true] {
            let (mut model, click) = held_pick_model(None);
            let mut settings = crate::view::settings::installed_settings_model();
            let mut ui = Component::default();
            ui.admit_click(41, click.clone());
            assert!(ui.editing_assist(&model) && ui.can_settle_assist(&model));
            let unrelated = || {
                Message::Policy(classes::Edit::Class(
                    default_liveclassoverride().unwrap().key,
                    Some(0.8),
                    LiveEditDelivery::Commit,
                ))
            };
            assert!(
                ui.update(&model, &mut settings, unrelated())
                    .unwrap()
                    .is_none()
            );
            for radius in [1, 2, 3] {
                ui.update(
                    &model,
                    &mut settings,
                    Message::AssistLayer(
                        3,
                        assist::Action::Editor(RecipeEdit::Smoothing(radius).into()),
                    ),
                )
                .unwrap();
                if radius == 2 {
                    ui.update(
                        &model,
                        &mut settings,
                        Message::AssistLayer(3, assist::Action::Editor(Input::Finish)),
                    )
                    .unwrap();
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
            ui.click_reply(42, None);
            ui.sync_policy(&model);
            assert!(ui.next_policy(&model).is_none());
            let color = AnnotationColor {
                hue: 32.0,
                saturation: 0.5,
                value: 0.8,
            };
            let state = model.live_snapshot.as_mut().unwrap();
            state.revision = 16;
            state.assistresult = Some(LiveAssistClickResult {
                request: click,
                swatch: Some(color.clone()),
                eligible: false,
                detail: String::new(),
            });
            ui.click_reply(41, Some(15));
            ui.sync_policy(&model);
            if !cancel {
                for radius in [2, 3] {
                    let next = ui.next_policy(&model).unwrap();
                    assert_eq!(next.delivery, LiveEditDelivery::Preview);
                    let classes::Mutation::LiveLayerEdit(edit) = next.mutation else {
                        panic!("expected layer preview");
                    };
                    let layer = edit.value.unwrap();
                    assert_eq!(layer.recipe.edge.smoothing, radius);
                    assert!(layer.recipe.color.enabled);
                    assert_eq!(layer.recipe.color.swatch, color);
                    assert!(layer.recipe.seeds.is_empty());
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
            if cancel {
                assert_eq!(authored, live.policy);
            } else {
                assert_eq!(authored.layers[0].recipe.color.swatch, color);
                assert!(authored.layers[0].recipe.color.enabled);
                assert_eq!(authored.classes, live.policy.classes);
                assert_eq!(authored.regions, live.policy.regions);
            }
            ui.policy_sent(Some(52));
            ui.policy_reply(52, true);
            ui.sync_policy(&model);
            if !cancel {
                let native = model.settings_snapshot.as_mut().unwrap();
                native.livepolicyversion += 1;
                native.settingsstate.workflows.live.policy = authored;
                ui.sync_policy(&model);
            }
            assert!(!ui.editing_assist(&model) && !ui.can_settle_assist(&model));
            assert!(matches!(
                ui.update(&model, &mut settings, unrelated()).unwrap(),
                Some(Outcome::PolicyQueued)
            ));
        }
    }

    #[test]
    fn deferred_policy_availability_retires_with_the_pick_context() {
        for replace_hold in [false, true] {
            let (mut model, click) = held_pick_model(None);
            let mut settings = crate::view::settings::installed_settings_model();
            let mut ui = Component::default();

            ui.admit_click(4, click);
            ui.update(
                &model,
                &mut settings,
                Message::AssistLayer(3, assist::Action::Name("Queued name".into())),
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
            install_layer(&mut model, id);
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
                    shape: AssistSeedShape::Connected,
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
                    shape: AssistSeedShape::Connected,
                    binding: binding.clone(),
                    heldselection: state.heldselection,
                };
                ui.admit_click(93, click);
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
                // A region choice consumes retained geometry, not the current
                // renderer read. Only a changed mapping invalidates the choice.
                let result = ui.update(&model, &mut settings, choice(&binding)).unwrap();
                assert_eq!(result.is_some(), unchanged_mapping);
            }
        }
        surface::reset_test_releases();
    }

    #[test]
    fn assist_region_selection_uses_geometry_while_analysis_is_pending() {
        use crate::generated::*;
        use crate::presentation_surface::{
            self as surface, SurfaceGesture, SurfaceGestureKind, SurfaceSample,
        };
        use crate::view_model::test_support::{
            bootstrapped, draw_live_image, live_image, screen_editing,
        };
        surface::reset_test_releases();
        let mut model = bootstrapped();
        install_layer(&mut model, 3);
        let mut state = screen_editing();
        state.capture.mode = LiveCaptureMode::Processing;
        state.assistpending = true;
        let image = live_image(&state, 5, false);

        model.live_snapshot = Some(state);
        let _read = draw_live_image(&mut model, &image, 1);
        let binding = image.capture.spatial_binding();
        let mut region = default_livepolicyregion().unwrap();
        region.id.value = 1;
        region.kind = LiveRuleKind::Background;
        region.binding = binding.clone();
        region.area = binding.sampled.clone();
        // CLEANUP-IGNORE: This scenario borrows and clones canonical installed policy; the field path carries no duplicate algorithm.
        let mut policy = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy
            .clone();
        policy.regions.push(region);
        let _pending = model
            .begin_intent(ApplicationIntentEndpoint::LiveResume)
            .unwrap();
        let mut editor = assist::Editor::default();
        editor.update(&model, &policy, None, assist::Action::Select(3));
        editor.update(&model, &policy, Some(3), assist::Action::ChooseRegion);
        let result = editor.click(
            &model,
            &policy,
            &model.live_draw().unwrap(),
            SurfaceGesture {
                kind: SurfaceGestureKind::Pointer,
                sample: SurfaceSample {
                    width: 100,
                    height: 100,
                    x: 8,
                    y: 8,
                    content_x: 8.0,
                    content_y: 8.0,
                    pressed: true,
                },
            },
        );
        assert!(
            matches!(result, Some(assist::ClickResult::Domain(3, chosen, area)) if chosen == binding && area == binding.sampled)
        );
        surface::reset_test_releases();
    }

    #[test]
    fn drawn_class_regions_move_and_resize_from_the_workspace() {
        use crate::generated::*;
        use crate::presentation_surface as surface;
        use crate::view_model::test_support::{
            bootstrapped, draw_live_image, live_image, screen_editing,
        };
        use iced::mouse::{Button, Event as Mouse};
        surface::reset_test_releases();
        let mut model = bootstrapped();
        let mut state = screen_editing();
        state.capture.mode = LiveCaptureMode::Processing;
        let image = live_image(&state, 5, false);

        model.live_snapshot = Some(state);
        let read = draw_live_image(&mut model, &image, 1);
        let displayed = model.live_draw().unwrap().surface;
        let live = &model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live;
        let mut class = default_liveclassoverride().unwrap().key;
        class.catalog = 1;
        class.name.value = "Class rectangle".into();
        let motion = || Mouse::CursorMoved {
            position: iced::Point::ORIGIN,
        };
        let input = |page: &mut LivePage, event: Mouse, x: f32, y: f32| {
            let width = page.tree.width;
            let messages = page.tree.input(
                &mut page
                    .component
                    .view(&model, &page.settings, Some(displayed), width),
                iced::Event::Mouse(event),
                |controls| {
                    let bounds = controls.workspace_bounds.unwrap();
                    iced::Point::new(bounds.center_x() + x, bounds.center_y() + y)
                },
            );
            for message in messages {
                page.component
                    .update(&model, &mut page.settings, message)
                    .unwrap();
            }
        };
        let select = |page: &mut LivePage, action| {
            page.component
                .update(&model, &mut page.settings, Message::Region(action))
                .unwrap();
        };
        for (width, zoom) in [(1500.0, false), (1020.0, true)] {
            let mut page = LivePage::new();
            page.tree.width = width;
            page.component
                .update(&model, &mut page.settings, Message::Panel(Panel::Regions))
                .unwrap();
            if zoom {
                page.tree.input(
                    &mut page
                        .component
                        .view(&model, &page.settings, Some(displayed), width),
                    iced::Event::Keyboard(iced::keyboard::Event::ModifiersChanged(
                        iced::keyboard::Modifiers::CTRL,
                    )),
                    |_| iced::Point::ORIGIN,
                );
                input(
                    &mut page,
                    Mouse::WheelScrolled {
                        delta: iced::mouse::ScrollDelta::Lines { x: 0.0, y: 2.0 },
                    },
                    0.0,
                    0.0,
                );
                input(&mut page, Mouse::ButtonPressed(Button::Right), 0.0, 0.0);
                input(&mut page, motion(), 14.0, 9.0);
                input(&mut page, Mouse::ButtonReleased(Button::Right), 14.0, 9.0);
            }
            let draw = |page: &mut LivePage, dx: f32, dy: f32| {
                select(page, regions::Action::New(LiveRuleKind::Allowed));
                select(page, regions::Action::Target(Some(class.clone())));
                input(page, Mouse::ButtonPressed(Button::Left), -dx, -dy);
                input(page, motion(), dx, dy);
                input(page, Mouse::ButtonReleased(Button::Left), dx, dy);
                page.component
                    .displayed_policy(live)
                    .regions
                    .last()
                    .unwrap()
                    .clone()
            };
            let outer = draw(&mut page, 77.0, 62.0);
            let inner = draw(&mut page, 23.0, 17.0);
            select(&mut page, regions::Action::Select(outer.id.value));
            input(&mut page, Mouse::ButtonPressed(Button::Left), 0.0, 0.0);
            input(&mut page, Mouse::ButtonReleased(Button::Left), 0.0, 0.0);
            let regions = page.component.displayed_policy(live);
            assert_eq!(
                page.component.regions.selected(regions).unwrap().1.id,
                inner.id
            );
            assert_eq!(regions.regions, [outer.clone(), inner.clone()]);
            select(&mut page, regions::Action::Select(outer.id.value));
            input(&mut page, Mouse::ButtonPressed(Button::Left), 0.0, 0.0);
            input(&mut page, motion(), 12.0, 8.0);
            input(&mut page, Mouse::ButtonReleased(Button::Left), 12.0, 8.0);
            let regions = &page.component.displayed_policy(live).regions;
            assert_eq!(regions[0], outer);
            let moved = regions[1].area.clone();
            assert!(moved.x > inner.area.x && moved.y > inner.area.y);
            assert_eq!(
                (moved.width, moved.height),
                (inner.area.width, inner.area.height)
            );
            select(&mut page, regions::Action::Select(outer.id.value));
            input(&mut page, Mouse::ButtonPressed(Button::Left), 35.0, 8.0);
            input(&mut page, motion(), 46.0, 8.0);
            input(&mut page, Mouse::ButtonReleased(Button::Left), 46.0, 8.0);
            let regions = &page.component.displayed_policy(live).regions;
            assert_eq!(regions[0], outer);
            assert!(regions[1].area.width > moved.width);
            assert_eq!(
                (regions[1].area.x, regions[1].area.y, regions[1].area.height),
                (moved.x, moved.y, moved.height)
            );
            select(&mut page, regions::Action::Delete);
            select(&mut page, regions::Action::Select(outer.id.value));
            select(&mut page, regions::Action::Delete);
            for (hx, hy) in [
                (0, 0),
                (-1, 0),
                (1, 0),
                (0, -1),
                (0, 1),
                (-1, -1),
                (1, -1),
                (-1, 1),
                (1, 1),
            ] {
                let original = draw(&mut page, 59.0, 47.0);
                assert_eq!(original.target.as_ref(), Some(&class));
                if hx <= 0 {
                    select(&mut page, regions::Action::Close);
                }
                let (x, y) = (hx as f32 * 59.0, hy as f32 * 47.0);
                input(&mut page, Mouse::ButtonPressed(Button::Left), x, y);
                assert!(page.component.regions.stroke_binding().is_some());
                input(&mut page, motion(), x + 15.0, y + 10.0);
                input(
                    &mut page,
                    Mouse::ButtonReleased(Button::Left),
                    x + 15.0,
                    y + 10.0,
                );
                let edited = page
                    .component
                    .displayed_policy(live)
                    .regions
                    .last()
                    .unwrap();
                assert_eq!(
                    (&edited.binding, &edited.target),
                    (&original.binding, &original.target)
                );
                let (a, b) = (&original.area, &edited.area);
                assert_eq!(b.x > a.x, hx < 0 || (hx, hy) == (0, 0));
                assert_eq!(b.y > a.y, hy < 0 || (hx, hy) == (0, 0));
                assert_eq!(b.width.cmp(&a.width), hx.cmp(&0));
                assert_eq!(b.height.cmp(&a.height), hy.cmp(&0));
                assert!(page.component.regions.stroke_binding().is_none());
                select(&mut page, regions::Action::Delete);
            }
            let chosen = draw(&mut page, 59.0, 47.0);
            select(&mut page, regions::Action::Select(chosen.id.value));
            if zoom {
                // Refusal displays the recovery controls and retains the draft.
                page.component.policy_sent(None);
            } else {
                // The Regions page keeps selection during an active Assist edit.
                page.component
                    .update(&model, &mut page.settings, Message::Panel(Panel::Assist))
                    .unwrap();
                page.component
                    .update(
                        &model,
                        &mut page.settings,
                        Message::Assist(assist::Action::Add),
                    )
                    .unwrap();
                page.component
                    .update(&model, &mut page.settings, Message::Panel(Panel::Regions))
                    .unwrap();
                assert!(page.component.editing_assist(&model));
            }
            input(&mut page, Mouse::ButtonPressed(Button::Left), 0.0, 0.0);
            input(&mut page, motion(), 16.0, 12.0);
            input(&mut page, Mouse::ButtonReleased(Button::Left), 16.0, 12.0);
            let current = page.component.displayed_policy(live);
            assert_eq!(page.component.regions.selected(current).unwrap().1, &chosen);
            assert!(page.component.regions.stroke_binding().is_none());
        }
        drop(read);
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

        model.live_snapshot = Some(state.clone());
        let first_read = draw_live_image(&mut model, &first, 1);
        let native = model.live_draw().unwrap().surface;
        let mut page = LivePage::new();
        let press = || Mouse::ButtonPressed(Button::Left);
        let release = || Mouse::ButtonReleased(Button::Left);
        let motion = || Mouse::CursorMoved {
            position: iced::Point::ORIGIN,
        };
        let new_region = || Message::Region(regions::Action::New(LiveRuleKind::Background));
        page.component
            .update(&model, &mut page.settings, Message::Panel(Panel::Regions))
            .unwrap();
        page.component
            .update(&model, &mut page.settings, new_region())
            .unwrap();
        let gate = model
            .begin_intent(ApplicationIntentEndpoint::LiveResume)
            .unwrap();
        assert!(page.pointer(&model, native, press(), 0.0).is_some());
        let mut later = live_image(&state, 6, false);
        later.analyzed = true;

        model.live_snapshot = Some(state.clone());
        let later_read = draw_live_image(&mut model, &later, 2);
        let current = model.live_draw().unwrap().surface;
        // Receiving the next publication does not change the coordinates of
        // the image already on screen, or interrupt a geometry-only gesture.
        surface::record_workspace_draw(native, surface::Placement::Contain);
        assert_eq!(
            model.live_region_mapping().unwrap().0,
            first.capture.spatial_binding()
        );
        drop(first_read);
        assert!(page.pointer(&model, current, motion(), 17.0).is_some());
        assert!(page.component.regions.stroke_binding().is_some());
        assert!(page.pointer(&model, current, release(), 22.0).is_some());
        surface::record_workspace_draw(current, surface::Placement::Contain);
        assert!(page.component.regions.stroke_binding().is_none());
        let live = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .clone();
        let released = page.component.displayed_policy(&live).clone();
        assert!(released.regions.last().unwrap().area.width > 1);
        assert!(page.component.next_policy(&model).is_none());
        // Selecting a handle without moving it cannot apply or cancel the queued release.
        assert!(page.pointer(&model, current, press(), 0.0).is_none());
        assert!(page.pointer(&model, current, release(), 0.0).is_none());
        assert!(page.pointer(&model, current, press(), 0.0).is_none());
        assert!(page.component.regions.stroke_binding().is_some());
        let untouched = page
            .tree
            .pointer(
                page.component
                    .view(&model, &page.settings, Some(current), 1280.0),
                release(),
                0.0,
            )
            .unwrap();
        model.set_drawable_live(None);
        assert!(
            page.component
                .update(&model, &mut page.settings, untouched)
                .unwrap()
                .is_none()
        );
        assert!(page.component.regions.stroke_binding().is_none());
        model.set_drawable_live(Some(current));
        surface::record_workspace_draw(current, surface::Placement::Contain);

        page.component
            .update(&model, &mut page.settings, new_region())
            .unwrap();
        // Reusing the physical slot retires pixel authority, not geometry.
        let next = surface::FrameReady {
            content_sequence: current.frame.unwrap().content_sequence + 1,
            presentation_revision: current.frame.unwrap().presentation_revision + 1,
            ..current.frame.unwrap()
        };
        surface::invalidate_drawn_slot(next);
        assert!(surface::drawn_detail().is_none());
        assert!(model.live_region_mapping().is_some());
        assert!(page.pointer(&model, current, press(), 0.0).is_some());
        surface::record_workspace_draw(current, surface::Placement::Contain);
        assert_eq!(
            page.component.displayed_policy(&live).regions.len(),
            released.regions.len() + 1
        );
        // Losing the drawn publication cancels the pending region even though
        // retiring only the physical GPU read preserves its geometry.
        let terminal = page
            .tree
            .pointer(
                page.component
                    .view(&model, &page.settings, Some(current), 1280.0),
                release(),
                10.0,
            )
            .unwrap();
        drop(later_read);
        assert!(model.live_region_mapping().is_some());
        surface::clear_drawn_detail();
        assert!(
            page.component
                .update(&model, &mut page.settings, terminal)
                .unwrap()
                .is_some()
        );
        assert!(page.component.regions.stroke_binding().is_none());
        assert_eq!(page.component.displayed_policy(&live), &released);
        assert!(page.component.next_policy(&model).is_none());
        model.reduce_reply(gate, Ok(ApplicationReply::LiveResume(state.clone())));
        for (id, delivery, operation) in [
            (61, LiveEditDelivery::Preview, LiveListOperation::Insert),
            (62, LiveEditDelivery::Preview, LiveListOperation::Replace),
            (63, LiveEditDelivery::Commit, LiveListOperation::Replace),
        ] {
            let command = page.component.next_policy(&model).unwrap();
            assert_eq!(command.delivery, delivery);
            let classes::Mutation::LiveRegionEdit(edit) = command.mutation else {
                panic!("expected region")
            };
            assert_eq!(edit.index as usize, live.policy.regions.len());
            assert_eq!(edit.operation, operation);
            if delivery == LiveEditDelivery::Commit {
                assert_eq!(edit.value.as_ref(), released.regions.last());
            }
            page.component.policy_sent(Some(id));
            page.component.policy_reply(id - 1, true);
            assert!(page.component.next_policy(&model).is_none());
            page.component.policy_reply(id, true);
            assert_eq!(page.component.displayed_policy(&live), &released);
        }
        assert!(page.component.next_policy(&model).is_none());

        let read = draw_live_image(&mut model, &later, 3);
        let current = model.live_draw().unwrap().surface;
        // The earlier Commit is now acknowledged, but still awaits Settings.
        assert!(page.pointer(&model, current, press(), 0.0).is_some());
        let terminal = page
            .tree
            .pointer(
                page.component
                    .view(&model, &page.settings, Some(current), 1280.0),
                release(),
                0.0,
            )
            .unwrap();
        model.set_drawable_live(None);
        page.component
            .update(&model, &mut page.settings, terminal)
            .unwrap();
        assert!(page.component.edit_pending());
        assert_eq!(page.component.displayed_policy(&live), &released);
        let mut snapshot = model.settings_snapshot.clone().unwrap();
        snapshot.revision += 1;
        snapshot.livepolicyversion += 1;
        snapshot.settingsstate.workflows.live.policy = released.clone();
        model.reduce_event(ApplicationEvent::SettingsSettingsChanged(SettingsChanged {
            snapshot,
        }));
        page.component.sync_policy(&model);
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
        assert!(!page.component.edit_pending());
        model.set_drawable_live(Some(current));
        surface::record_workspace_draw(current, surface::Placement::Contain);
        // Keep the original read alive. A different source or an equal-sized
        // crop at a new origin still invalidates the release.
        for (index, switch_source) in [false, true].into_iter().enumerate() {
            assert!(page.pointer(&model, current, press(), 0.0).is_some());
            let classes::Mutation::LiveRegionEdit(insert) =
                page.component.next_policy(&model).unwrap().mutation
            else {
                panic!("expected insertion")
            };
            assert_eq!(insert.operation, LiveListOperation::Insert);
            assert_eq!(insert.index as usize, released.regions.len());
            let sent = 74 + index as u64;
            page.component.policy_sent(Some(sent));
            let mut changed = state.clone();
            if switch_source {
                changed.capture.source = LiveSource::VideoDevice;
            } else {
                changed.capture.committed.x += 1;
            }
            let image = live_image(&changed, 7 + index as u64, false);

            model.live_snapshot = Some(changed);
            let other_read = draw_live_image(&mut model, &image, 4 + index as u64 * 2);
            let other = model.live_draw().unwrap().surface;
            assert!(page.pointer(&model, other, release(), 5.0).is_some());
            assert!(page.component.regions.stroke_binding().is_none());
            assert_eq!(page.component.displayed_policy(&live), &released);
            assert!(page.component.next_policy(&model).is_none());
            page.component.policy_reply(sent, true);
            assert_eq!(
                page.component.next_policy(&model).unwrap().delivery,
                LiveEditDelivery::Cancel
            );
            let id = 80 + index as u64;
            page.component.policy_sent(Some(id));
            page.component.policy_reply(id, true);
            assert!(page.component.next_policy(&model).is_none());
            drop(other_read);
            model.live_snapshot = Some(state.clone());
            model.set_drawable_live(Some(current));
            surface::record_workspace_draw(current, surface::Placement::Contain);
        }
        // Replacing the widget with the crop picker cancels the preview
        // even while the physical button remains down.
        assert!(page.pointer(&model, current, press(), 0.0).is_some());
        page.component.policy_sent(Some(70));
        page.component.policy_reply(70, true);
        model.live_snapshot.as_mut().unwrap().capture.mode = LiveCaptureMode::Editing;
        page.component.sync(&model);
        page.tree.visit(
            page.component
                .view(&model, &page.settings, Some(current), 1280.0),
            false,
        );
        assert!(page.component.regions.stroke_binding().is_none());
        assert_eq!(
            page.component.next_policy(&model).unwrap().delivery,
            LiveEditDelivery::Cancel
        );
        page.component.policy_sent(Some(72));
        page.component.policy_reply(72, true);
        model.live_snapshot.as_mut().unwrap().capture.mode = LiveCaptureMode::Processing;
        page.component.sync(&model);
        assert!(page.pointer(&model, current, motion(), 0.0).is_none());
        assert!(page.component.next_policy(&model).is_none());

        // A derived product and its native input share viewer identity. A press
        // that started on the enlargement must stay ineligible on later motion.
        let derived = live_upscale_surface(&model, &later, 8);
        assert!(surface::accept_publication(derived.frame.unwrap()));
        let derived_read = surface::test_sample_read(derived.frame.unwrap());
        model.set_drawable_live(Some(derived));
        surface::record_workspace_draw(derived, surface::Placement::Contain);
        assert!(page.pointer(&model, derived, press(), 0.0).is_none());
        model.set_drawable_live(Some(current));
        surface::record_workspace_draw(current, surface::Placement::Contain);
        assert!(page.pointer(&model, current, motion(), 5.0).is_none());
        assert!(page.pointer(&model, current, release(), 5.0).is_none());
        assert!(page.component.regions.stroke_binding().is_none());
        assert!(page.pointer(&model, current, press(), 0.0).is_some());
        // A same-input enlargement retires this region gesture on its real release.
        page.component.policy_sent(Some(71));
        page.component.policy_reply(71, true);
        model.set_drawable_live(Some(derived));
        surface::record_workspace_draw(derived, surface::Placement::Contain);
        assert!(page.pointer(&model, derived, release(), 5.0).is_some());
        assert_eq!(
            page.component.next_policy(&model).unwrap().delivery,
            LiveEditDelivery::Cancel
        );
        page.component.policy_sent(Some(73));
        page.component.policy_reply(73, true);

        install_layer(&mut model, 1);
        let state = model.live_snapshot.as_mut().unwrap();
        state.hold = LiveHoldPhase::Held;
        state.heldselection = 9;
        state.heldframe = Some(later.frame.clone());
        model.set_drawable_live(Some(current));
        surface::record_workspace_draw(current, surface::Placement::Contain);
        page.component.sync(&model);
        page.component
            .update(&model, &mut page.settings, Message::Panel(Panel::Assist))
            .unwrap();
        page.component
            .update(
                &model,
                &mut page.settings,
                Message::Assist(assist::Action::Select(1)),
            )
            .unwrap();
        page.component
            .update(
                &model,
                &mut page.settings,
                Message::AssistLayer(
                    1,
                    assist::Action::Editor(AssistInput::ClickTool(ClickTool::Pick)),
                ),
            )
            .unwrap();
        let picked = |out| matches!(out, Some(Outcome::Command(Command::AssistClick(..))));
        assert!(picked(page.pointer(&model, current, press(), 0.0)));
        model.set_drawable_live(Some(derived));
        surface::record_workspace_draw(derived, surface::Placement::Contain);
        page.pointer(&model, derived, release(), 0.0);
        assert!(!picked(page.pointer(&model, derived, press(), 0.0)));
        model.set_drawable_live(Some(current));
        surface::record_workspace_draw(current, surface::Placement::Contain);
        assert!(!picked(page.pointer(&model, current, motion(), 2.0)));
        page.pointer(&model, current, release(), 2.0);
        assert!(picked(page.pointer(&model, current, press(), 0.0)));
        assert!(page.component.finish_spatial_input(&model).is_none());
        let _original_tree = std::mem::replace(&mut page.tree, LiveTree::new());
        assert!(picked(page.pointer(&model, current, press(), 0.0)));
        page.pointer(&model, current, release(), 0.0);
        page.component
            .update(&model, &mut page.settings, Message::Panel(Panel::Regions))
            .unwrap();
        page.component
            .update(&model, &mut page.settings, new_region())
            .unwrap();
        assert!(page.pointer(&model, current, press(), 0.0).is_some());
        let old_release = page
            .tree
            .pointer(
                page.component
                    .view(&model, &page.settings, Some(current), 1280.0),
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
        let uncertain = page.component.displayed_policy(live).clone();
        page.component.policy_sent(Some(90));
        page.component.disconnect_policy();
        assert!(page.component.regions.stroke_binding().is_none());
        assert!(
            page.component
                .update(&model, &mut page.settings, old_release)
                .unwrap()
                .is_none()
        );
        assert_eq!(page.component.displayed_policy(live), &uncertain);
        assert!(!page.component.edit_pending() && page.component.next_policy(&model).is_none());
        drop((read, derived_read));
        surface::reset_test_releases();
    }

    #[test]
    fn assist_delivery_recovery_keeps_the_draft_and_restores_controls() {
        for reconnect in [false, true] {
            let model = crate::view_model::test_support::bootstrapped();
            let mut settings = crate::view::settings::installed_settings_model();
            let mut ui = Component::default();
            let mut tree = LiveTree::new();
            ui.update(&model, &mut settings, Message::Panel(Panel::Assist))
                .unwrap();
            let add = tree.click(ui.view(&model, &settings, None, 1280.0), "live.assist.add");
            ui.update(&model, &mut settings, add).unwrap();
            let live = &model
                .settings_snapshot
                .as_ref()
                .unwrap()
                .settingsstate
                .workflows
                .live;
            let draft = ui.displayed_policy(live).clone();
            if reconnect {
                ui.disconnect_policy();
            } else {
                ui.policy_sent(None);
            }
            let controls = tree.visit(ui.view(&model, &settings, None, 1280.0), false);
            assert!(
                !controls
                    .bounds
                    .contains_key(&widget::Id::from("live.assist.add"))
            );
            assert_eq!(ui.displayed_policy(live), &draft);
            let action = tree.click(
                ui.view(&model, &settings, None, 1280.0),
                if reconnect {
                    "live.policy.cancel"
                } else {
                    "live.policy.retry"
                },
            );
            ui.update(&model, &mut settings, action).unwrap();
            assert!(ui.next_policy(&model).is_some());
            ui.policy_sent(Some(81));
            ui.policy_reply(81, true);
            ui.sync(&model);
            let add = tree.click(ui.view(&model, &settings, None, 1280.0), "live.assist.add");
            assert!(matches!(
                ui.update(&model, &mut settings, add),
                Ok(Some(Outcome::PolicyQueued))
            ));
            assert_eq!(
                ui.displayed_policy(live).layers.len(),
                if reconnect { 1 } else { 2 }
            );
        }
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
        let policy = component.displayed_policy(live);
        let layer = ids[1];
        for (id, enabled) in [
            (format!("live.assist.layer.{layer}.color"), true),
            ("live.assist.view.EdgesBlackWhite".into(), false),
        ] {
            crate::view::shared::image_assist::check_toggle_input(
                component.assist.view(&model, policy, false, false, None),
                id,
                910.0,
                enabled,
                |message| matches!(message, Message::AssistLayer(id, assist::Action::Editor(crate::view::shared::image_assist::Message::Edit(crate::view::shared::image_assist::Change::Recipe(crate::view::shared::image_assist::RecipeEdit::ColorEnabled(_))))) if *id == layer),
            );
        }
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
                "live.assist.{}.mask.Add",
                ids[1]
            ))));
            assert!(controls.ids.contains(&widget::Id::from(format!(
                "live.assist.layer.{}.connected",
                ids[1]
            ))));
        }
        for id in [ids[0], ids[1]] {
            let message = tree.click(
                component.view(&model, &settings, None, 1280.0),
                &format!("live.assist.layer.{id}"),
            );
            assert!(
                matches!(message, Message::Assist(assist::Action::Select(selected)) if selected == id)
            );
            component.update(&model, &mut settings, message).unwrap();
            let controls = tree.visit(component.view(&model, &settings, None, 1280.0), false);
            assert!(controls.ids.contains(&widget::Id::from(format!(
                "live.assist.layer.{id}.connected"
            ))));
        }
    }

    #[test]
    fn assist_layer_navigation_is_local_while_a_pixel_pick_settles() {
        let (mut model, click) = held_pick_model(None);
        install_layer(&mut model, 4);
        let mut page = LivePage::new();
        page.settings.draft = Some(
            model
                .settings_snapshot
                .as_ref()
                .unwrap()
                .settingsstate
                .clone(),
        );
        page.component.panel = Panel::Assist;
        page.component.sync(&model);
        page.component.admit_click(41, click);
        let message = page.tree.click(
            page.component.view(&model, &page.settings, None, 1280.0),
            "live.assist.layer.4",
        );
        page.component
            .update(&model, &mut page.settings, message)
            .unwrap();
        let controls = page.tree.visit(
            page.component.view(&model, &page.settings, None, 1280.0),
            false,
        );
        assert!(
            controls
                .ids
                .contains(&widget::Id::from("live.assist.layer.4.connected"))
        );
        assert!(page.component.policy.click_pending());
        assert!(page.component.deferred_assist.actions.is_empty());
        let message = page.tree.click(
            page.component.view(&model, &page.settings, None, 1280.0),
            "live.assist.close",
        );
        page.component
            .update(&model, &mut page.settings, message)
            .unwrap();
        let controls = page.tree.visit(
            page.component.view(&model, &page.settings, None, 1280.0),
            false,
        );
        assert!(
            !controls
                .labels
                .iter()
                .any(|label| label == "Layer settings")
        );
        assert!(page.component.policy.click_pending());
        assert!(page.component.deferred_assist.actions.is_empty());
    }

    #[test]
    fn assist_layer_selection_reconciles_with_installed_profiles() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let layer = install_layer(&mut model, 3);
        let mut page = LivePage::new();
        page.component.panel = Panel::Assist;
        page.component
            .update(
                &model,
                &mut page.settings,
                Message::Assist(assist::Action::Select(3)),
            )
            .unwrap();
        // CLEANUP-IGNORE: This scenario removes an installed layer before reconciliation; sharing a field path with insertion does not duplicate behavior.
        model
            .settings_snapshot
            .as_mut()
            .unwrap()
            .settingsstate
            .workflows
            .live
            .policy
            .layers
            .clear();
        page.component.sync(&model);
        // CLEANUP-IGNORE: This scenario restores the installed layer after reconciliation; its field path is the canonical data owner.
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
        page.settings.draft = Some(
            model
                .settings_snapshot
                .as_ref()
                .unwrap()
                .settingsstate
                .clone(),
        );
        page.component.sync(&model);
        let controls = page.tree.visit(
            page.component.view(&model, &page.settings, None, 1280.0),
            false,
        );
        assert!(
            !controls
                .labels
                .iter()
                .any(|label| label == "Layer settings")
        );
        page.component
            .profiles
            .update(profiles::Action::Select("Saved layers".into()), true);
        let message = page.tree.click(
            page.component.view(&model, &page.settings, None, 1280.0),
            "live.assist.layer.3",
        );
        page.component
            .update(&model, &mut page.settings, message)
            .unwrap();
        for (operation, ok) in [
            (profiles::Action::Save, true),
            (profiles::Action::Load, false),
            (profiles::Action::Load, true),
        ] {
            let loaded = matches!(operation, profiles::Action::Load) && ok;
            assert!(matches!(
                page.component.profiles.update(operation, true),
                Some(Outcome::Profile(_))
            ));
            page.component.profile_reply(ok);
            page.tree.visit(
                page.component.view(&model, &page.settings, None, 1280.0),
                false,
            );
            crate::view::shared::transition::tests::settle(&mut page.tree.tree);
            let controls = page.tree.visit(
                page.component.view(&model, &page.settings, None, 1280.0),
                false,
            );
            assert_eq!(
                controls
                    .labels
                    .iter()
                    .any(|label| label == "Layer settings"),
                !loaded
            );
        }
        let message = page.tree.click(
            page.component.view(&model, &page.settings, None, 1280.0),
            "live.assist.layer.3",
        );
        page.component
            .update(&model, &mut page.settings, message)
            .unwrap();
        page.tree.visit(
            page.component.view(&model, &page.settings, None, 1280.0),
            false,
        );
        crate::view::shared::transition::tests::settle(&mut page.tree.tree);
        let message = page.tree.click(
            page.component.view(&model, &page.settings, None, 1280.0),
            "live.assist.3.delete",
        );
        assert!(matches!(
            page.component.update(&model, &mut page.settings, message),
            Ok(Some(Outcome::PolicyQueued))
        ));
        let controls = page.tree.visit(
            page.component.view(&model, &page.settings, None, 1280.0),
            false,
        );
        assert!(
            !controls
                .labels
                .iter()
                .any(|label| label == "Layer settings")
        );
    }

    fn class_model() -> ApplicationModel {
        use crate::generated::*;
        let mut model = crate::view_model::test_support::bootstrapped();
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
            color: Some(AnnotationColor {
                hue: 120.0,
                saturation: 1.0,
                value: 1.0,
            }),
            schema: ClassKeypointSchema {
                names: vec![],
                skeleton: vec![],
                horizontalflip: vec![],
                okssigmas: vec![],
            },
        });
        model
    }

    #[test]
    fn typed_class_confidence_submits_the_preview_and_applies_it_once() {
        use crate::generated::LiveEditDelivery;
        let mut model = class_model();
        let mut settings = crate::view::settings::installed_settings_model();
        let (mut editor, mut mounted) = LiveTree::focused_class_threshold(&model, &mut settings);
        for event in [
            key_press(Key::Character("7".into()), Code::Digit7),
            key_press(Key::Named(Named::Enter), Code::Enter),
            key_press(Key::Named(Named::Enter), Code::Enter),
        ] {
            let messages = mounted.input(
                &mut editor.view(&model, &settings, None, 1280.0),
                event,
                |_| iced::Point::ORIGIN,
            );
            assert_eq!(messages.len(), 1);
            editor
                .update(&model, &mut settings, messages.into_iter().next().unwrap())
                .unwrap();
        }
        let typed = editor.next_policy(&model).expect("submitted class preview");
        assert_eq!(typed.delivery, LiveEditDelivery::Preview);
        let classes::Mutation::LiveClassEdit(edit) = typed.mutation else {
            panic!("class threshold")
        };
        let typed = edit.value.unwrap();
        assert_eq!(Some(&typed.key), model.live_catalog_rows[0].key.as_ref());
        assert_eq!(typed.threshold, 0.257);
        editor.policy_sent(Some(11));
        editor.policy_reply(11, true);
        assert_eq!(
            editor.next_policy(&model).unwrap().delivery,
            LiveEditDelivery::Apply
        );
        editor.policy_sent(Some(12));
        editor.policy_reply(12, true);
        let snapshot = model.settings_snapshot.as_mut().unwrap();
        snapshot.livepolicyversion += 1;
        snapshot
            .settingsstate
            .workflows
            .live
            .policy
            .classes
            .push(typed);
        editor.sync_policy(&model);
        assert!(editor.next_policy(&model).is_none());
    }

    #[test]
    fn empty_catalog_rows_and_writer_failures_remain_inspectable() {
        use crate::generated::*;
        let mut model = class_model();
        let settings = crate::view::settings::installed_settings_model();
        let mut component = Component::default();
        let mut tree = LiveTree::new();
        for index in 1..6 {
            let mut page = model.live_catalog_rows[0].clone();
            page.cursor.row = index;
            page.key.as_mut().unwrap().name.value = if index == 1 {
                "A long class name that wraps across the summary".repeat(3)
            } else {
                format!("Class {index}")
            };
            model.live_catalog_rows.push(page);
        }
        let bounds =
            |controls: &LiveControls, id: &str| controls.bounds[&widget::Id::from(id.to_owned())];
        let initial = tree.visit_width(
            component.view(&model, &settings, None, 1500.0),
            false,
            1500.0,
        );
        let canvas = initial.workspace_bounds.unwrap();
        assert_eq!(canvas.width, 910.0);
        assert!(
            canvas.height > 1000.0,
            "Live uses the available editor height"
        );
        let first = bounds(&initial, "live.class.5.0");
        for index in 0..6 {
            let cell = bounds(&initial, &format!("live.class.5.{index}"));
            assert_eq!(cell.y == first.y, index == 0);
            assert!(cell.x >= canvas.x + canvas.width);
            assert!((cell.width - first.width).abs() < 0.01);
        }
        for ids in [
            &["live.labels", "live.boxes", "live.masks"][..],
            &["live.keypoints", "live.neon-masks"][..],
            &["live.panel.Classes", "live.panel.Regions"][..],
            &["live.panel.Assist", "live.panel.Samples"][..],
        ] {
            let first = bounds(&initial, ids[0]);
            let mut previous = first;
            for id in &ids[1..] {
                let cell = bounds(&initial, id);
                assert!(cell.x >= previous.x + previous.width);
                previous = cell;
                assert_eq!(cell.y, first.y);
                if id.starts_with("live.panel.") {
                    assert!((cell.width - first.width).abs() < 0.01);
                }
            }
        }
        assert!(bounds(&initial, "live.keypoints").y > bounds(&initial, "live.labels").y);
        assert!(bounds(&initial, "live.panel.Assist").y > bounds(&initial, "live.panel.Classes").y);
        assert!(
            !initial
                .ids
                .contains(&widget::Id::from("live.class.5.0.threshold"))
        );
        let mut settings = settings;
        let open = tree.click(
            component.view(&model, &settings, None, 1280.0),
            "live.class.5.0",
        );
        assert!(
            component
                .update(&model, &mut settings, open.clone())
                .unwrap()
                .is_none()
        );
        assert!(!component.policy.pending());
        let classes = tree.visit_width(
            component.view(&model, &settings, None, 1500.0),
            false,
            1500.0,
        );
        let editor = bounds(&classes, "live.class.5.0.editor");
        assert_eq!(classes.workspace_bounds.unwrap(), canvas);
        assert_eq!(editor.width, bounds(&classes, "live.class.5.0").width);
        let selected = bounds(&classes, "live.class.5.0");
        assert!(editor.y >= selected.y + selected.height);
        assert!(bounds(&classes, "live.class.5.3").y >= editor.y + editor.height);
        let narrow = tree.visit_width(
            component.view(&model, &settings, None, 1020.0),
            false,
            1020.0,
        );
        assert!(bounds(&narrow, "live.class.5.1").y > bounds(&narrow, "live.class.5.0.editor").y);
        assert!(bounds(&narrow, "live.class.5.2").y > bounds(&narrow, "live.class.5.0.editor").y);
        assert!(
            classes
                .ids
                .contains(&widget::Id::from("live.class.5.0.threshold"))
        );
        for caption in ["flower", "Inherits global confidence"] {
            assert!(classes.labels.iter().any(|label| label == caption));
        }
        // The focused summary retains its identity as the inspector narrows.
        let close = tree.input(
            &mut component.view(&model, &settings, None, 1280.0),
            key_press(Key::Named(Named::Enter), Code::Enter),
            |_| iced::Point::ORIGIN,
        );
        assert_eq!(close.len(), 1);
        assert!(
            matches!(&close[0], Message::ClassSummary(cursor) if cursor == &model.live_catalog_rows[0].cursor)
        );
        assert!(
            component
                .update(&model, &mut settings, close.into_iter().next().unwrap())
                .unwrap()
                .is_none()
        );
        let closed = tree.visit(component.view(&model, &settings, None, 1280.0), false);
        assert!(
            !closed
                .ids
                .contains(&widget::Id::from("live.class.5.0.threshold"))
        );
        assert!(!component.policy.pending());
        assert!(
            component
                .update(&model, &mut settings, open.clone())
                .unwrap()
                .is_none()
        );
        let key = model.live_catalog_rows[0].key.clone().unwrap();
        let drag = Message::Policy(classes::Edit::Class(
            key,
            Some(0.7),
            LiveEditDelivery::Preview,
        ));
        assert!(
            component
                .update(&model, &mut settings, drag)
                .unwrap()
                .is_none()
        );
        assert!(component.policy.debounce.pending().is_some());
        assert!(matches!(
            component.update(&model, &mut settings, open).unwrap(),
            Some(Outcome::PolicyQueued)
        ));
        assert!(component.finish_editor_input(&model).is_none());
        for refused in [false, true] {
            let mut editor = Component::default();
            let mut mounted = LiveTree::new();
            let original = model.live_catalog_rows.clone();
            let selected = Message::ClassSummary(original[0].cursor.clone());
            assert!(
                editor
                    .update(&model, &mut settings, selected.clone())
                    .unwrap()
                    .is_none()
            );
            let mut pointer = |editor: &mut Component,
                               model: &ApplicationModel,
                               settings: &mut crate::view::settings::SettingsModel,
                               event: iced::mouse::Event,
                               fraction: f32| {
                let inputs = mounted.input(
                    &mut editor.view(model, settings, None, 1280.0),
                    iced::Event::Mouse(event),
                    |controls| {
                        controls
                            .bounds
                            .get(&widget::Id::from("live.class.5.0.threshold"))
                            .map_or(iced::Point::ORIGIN, |bounds| {
                                iced::Point::new(
                                    bounds.x + bounds.width * fraction,
                                    bounds.center_y(),
                                )
                            })
                    },
                );
                inputs
                    .into_iter()
                    .filter_map(|message| editor.update(model, settings, message).unwrap())
                    .collect::<Vec<_>>()
            };
            assert!(matches!(
                pointer(
                    &mut editor,
                    &model,
                    &mut settings,
                    iced::mouse::Event::ButtonPressed(iced::mouse::Button::Left),
                    0.45
                )
                .as_slice(),
                []
            ));
            assert!(editor.policy.debounce.pending().is_some());
            editor.sync_policy(&model);
            let moved = pointer(
                &mut editor,
                &model,
                &mut settings,
                iced::mouse::Event::CursorMoved {
                    position: iced::Point::ORIGIN,
                },
                0.70,
            );
            assert!(moved.is_empty());
            let (generation, _) = editor
                .policy
                .debounce
                .pending()
                .expect("confidence drag retained across snapshot");
            editor
                .update(
                    &model,
                    &mut settings,
                    Message::PolicyDebounceElapsed(generation),
                )
                .unwrap();
            let preview = editor.next_policy(&model).unwrap();
            assert_eq!(preview.delivery, LiveEditDelivery::Preview);
            let classes::Mutation::LiveClassEdit(edit) = &preview.mutation else {
                panic!("expected a class confidence edit")
            };
            let value = edit.value.as_ref().unwrap();
            assert_eq!(Some(&value.key), original[0].key.as_ref());
            assert_eq!(value.threshold, 0.70);
            editor.policy_sent(Some(101));
            editor.policy_reply(101, !refused);
            if !refused {
                model.live_catalog_rows.clear();
            }
            editor.sync_policy(&model);
            assert!(
                pointer(
                    &mut editor,
                    &model,
                    &mut settings,
                    iced::mouse::Event::ButtonReleased(iced::mouse::Button::Left),
                    0.7
                )
                .is_empty()
            );
            if refused {
                assert!(editor.next_policy(&model).is_none());
                editor
                    .update(&model, &mut settings, Message::Policy(classes::Edit::Retry))
                    .unwrap();
                assert_eq!(editor.next_policy(&model).unwrap(), preview);
                editor.policy_sent(Some(102));
                editor.policy_reply(102, true);
            }
            assert_eq!(
                editor.next_policy(&model).unwrap().delivery,
                LiveEditDelivery::Apply
            );
            editor.policy_sent(Some(103));
            editor.policy_reply(103, true);
            model.live_catalog_rows = original;
            assert!(
                editor
                    .update(
                        &model,
                        &mut settings,
                        Message::ClassSummary(model.live_catalog_rows[1].cursor.clone())
                    )
                    .unwrap()
                    .is_none()
            );
            assert!(editor.next_policy(&model).is_none());
        }
        let (mut editor, mut mounted) = LiveTree::focused_class_threshold(&model, &mut settings);
        let inputs = mounted.input(
            &mut editor.view(&model, &settings, None, 1280.0),
            key_press(Key::Named(Named::ArrowUp), Code::ArrowUp),
            |controls| bounds(controls, "live.class.5.0.threshold").center(),
        );
        let [change] = inputs.as_slice() else {
            panic!("one slider edit")
        };
        assert!(
            editor
                .update(&model, &mut settings, change.clone())
                .unwrap()
                .is_none()
        );
        assert!(editor.policy.debounce.pending().is_some());
        let installed = &model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live;
        let class_only = editor.displayed_policy(installed).clone();
        let add = mounted.click(
            editor.view(&model, &settings, None, 1280.0),
            "live.class.5.0.assist",
        );
        assert!(matches!(
            editor.update(&model, &mut settings, add).unwrap(),
            Some(Outcome::PolicyQueued)
        ));
        let preview = editor.next_policy(&model).unwrap();
        assert_eq!(preview.delivery, LiveEditDelivery::Preview);
        let classes::Mutation::LiveClassEdit(edit) = preview.mutation else {
            panic!("class confidence preview")
        };
        let value = edit.value.unwrap();
        assert_eq!(value.threshold, 0.26);
        assert_eq!(Some(&value.key), model.live_catalog_rows[0].key.as_ref());
        editor.policy_sent(Some(104));
        editor.policy_reply(104, true);
        assert_eq!(
            editor.next_policy(&model).unwrap().delivery,
            LiveEditDelivery::Apply
        );
        editor.policy_sent(Some(105));
        editor.policy_reply(105, true);
        assert!(editor.next_policy(&model).is_none());
        let snapshot = model.settings_snapshot.as_mut().unwrap();
        snapshot.livepolicyversion += 1;
        snapshot.settingsstate.workflows.live.policy = class_only.clone();
        editor.sync_policy(&model);
        let layer = editor.next_policy(&model).unwrap();
        assert_eq!(layer.delivery, LiveEditDelivery::Preview);
        let classes::Mutation::LiveLayerEdit(edit) = layer.mutation else {
            panic!("targeted layer preview")
        };
        assert_eq!(edit.value.unwrap().target, Some(value.key));
        editor.policy_sent(Some(106));
        editor.policy_reply(106, true);
        for panel in [Panel::Samples, Panel::Assist] {
            assert!(
                editor
                    .update(&model, &mut settings, Message::Panel(panel))
                    .unwrap()
                    .is_none()
            );
            assert!(editor.next_policy(&model).is_none());
        }
        editor
            .update(
                &model,
                &mut settings,
                Message::Assist(assist::Action::Cancel),
            )
            .unwrap();
        assert_eq!(
            editor.next_policy(&model).unwrap().delivery,
            LiveEditDelivery::Cancel
        );
        editor.policy_sent(Some(107));
        editor.policy_reply(107, true);
        let installed = &model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .live;
        assert_eq!(editor.displayed_policy(installed), &class_only);
        assert!(editor.next_policy(&model).is_none());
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
            Ok(Some(Outcome::SourceEdited(_)))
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
                    link: crate::generated::VideoDeviceLink {
                        usbpath: "2-4".into(),
                        speedmbps: Some(5000.0),
                    },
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
        assert!(
            controls.bounds[&widget::Id::from("live.card.ttd")].y
                < controls.bounds[&widget::Id::from("live.card.tools")].y
        );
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
        let controls = tree.visit(component.view(&model, &settings, None, 1280.0), false);
        assert!(
            controls
                .labels
                .iter()
                .any(|label| label == "USB 2-4 · 5 Gb/s")
        );
        let snapshot = model.live_snapshot.as_mut().unwrap();
        snapshot.running = true;
        snapshot.capture.source = LiveSource::VideoDevice;
        snapshot.capture.pixelformat = "BGR3".into();
        snapshot.capture.link = crate::generated::VideoDeviceLink {
            usbpath: "2-4".into(),
            speedmbps: Some(10000.0),
        };
        snapshot.performance.timing.between.samples = 119;
        snapshot.performance.timing.between.averagems = 1000.0 / 120.0;
        let controls = tree.visit(component.view(&model, &settings, None, 1280.0), false);
        for label in [
            "USB 2-4 · 10 Gb/s",
            "Capture format · BGR3",
            "Delivered frames · 120.0 FPS",
        ] {
            assert!(
                controls.labels.iter().any(|value| value == label),
                "{label}"
            );
        }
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
    fn timing_card_guides_a_connected_idle_page_and_retains_stopped_capture_values() {
        let mut tree = LiveTree::new();
        let mut snapshot = crate::view_model::test_support::bootstrapped()
            .live_snapshot
            .unwrap();
        let mut timing = performance::Component::default();
        let idle = tree.visit(timing.view(Some(&snapshot)), false);
        assert!(
            idle.labels
                .iter()
                .any(|s| s == "Start Live to measure frame timing")
        );

        snapshot.running = true;
        snapshot.performance.timing.displayframesbehind = Some(0);
        let running = tree.visit_width(timing.view(Some(&snapshot)), false, 190.0);
        let labels = [
            "Time between frames",
            "Time before detect",
            "Time to detect",
            "Time to post process",
            "Time to screen",
            "Frame budget post detect",
            "Frame budget post processing",
            "Frame budget post display",
            "Display frames behind",
        ];
        let visible: Vec<_> = running
            .labels
            .iter()
            .map(String::as_str)
            .filter(|label| labels.contains(label))
            .collect();
        assert_eq!(visible, labels);
        assert!(!running.labels.iter().any(|label| label == "Consumer drops"));
        assert!(running.labels.iter().any(|label| label == "0"));
        let average = running.bounds[&widget::Id::from("live.ttd.average")];
        let compact = running.bounds[&widget::Id::from("live.ttd.compact")];
        assert!(average.width > 18.0 && compact.width > 18.0);
        assert!(average.x + average.width <= compact.x && compact.x + compact.width <= 190.0);
        assert_eq!(average.y, compact.y);
        assert!(running.labels.iter().any(|label| label == "2s update"));
        assert!(running.labels.iter().any(|label| label == "Compact"));
        let mut projected = snapshot.clone();
        let metric = |ms, averageestimated, latestestimated| crate::generated::LiveTimingValue {
            latestms: Some(ms),
            averagems: ms,
            samples: 2,
            latestestimated,
            averageestimated,
        };
        let span = &mut projected.performance.timing;
        span.between = metric(20.0, false, false);
        span.meanintervalms = Some(20.0);
        span.before = metric(1.0, true, false);
        span.detector = metric(2.0, false, false);
        span.post = metric(3.0, true, false);
        span.sourcetodetector = metric(3.0, true, false);
        span.sourcetoproduct = metric(6.0, false, false);
        span.screen = metric(4.0, false, true);
        span.sourcetodisplay = metric(10.0, false, true);
        let mut quality = performance::Component::default();
        for (average, expected) in [
            (
                true,
                [
                    "≈ 1.00 ms",
                    "2.00 ms",
                    "≈ 3.00 ms",
                    "4.00 ms",
                    "≈ 17.00 ms",
                    "14.00 ms",
                    "10.00 ms",
                ],
            ),
            (
                false,
                [
                    "1.00 ms",
                    "2.00 ms",
                    "3.00 ms",
                    "≈ 4.00 ms",
                    "17.00 ms",
                    "14.00 ms",
                    "≈ 10.00 ms",
                ],
            ),
        ] {
            quality.set(performance::Preference::Average, average);
            let observed = tree.visit(quality.view(Some(&projected)), false);
            for value in expected {
                assert!(observed.labels.iter().any(|s| s == value), "{value}");
            }
        }
        projected
            .performance
            .timing
            .sourcetodetector
            .latestestimated = true;
        projected.performance.timing.sourcetodetector.latestms = None;
        let missing = tree.visit(quality.view(Some(&projected)), false);
        assert!(missing.labels.iter().any(|s| s == "—"));
        assert!(
            !missing
                .labels
                .iter()
                .any(|s| s == "≈ —" || s.contains("17.00 ms"))
        );
        snapshot.performance.timing.screen.samples = 1;
        snapshot.performance.timing.screen.averagems = 73.25;
        snapshot.performance.timing.screen.averageestimated = true;
        for width in [174.0, 265.0] {
            let layout = tree.visit_width(timing.view(Some(&snapshot)), false, width);
            let title = layout.bounds[&widget::Id::from("live.ttd.title")];
            let average = layout.bounds[&widget::Id::from("live.ttd.average")];
            let compact = layout.bounds[&widget::Id::from("live.ttd.compact")];
            assert!(title.width >= 24.0 && title.x + title.width <= width);
            assert!(average.x + average.width <= compact.x);
            assert!(compact.x + compact.width <= width);
            assert_eq!(average.y, compact.y);
            assert!(layout.labels.iter().any(|label| label == "TTD"));
            assert!(layout.labels.iter().any(|label| label == "≈ 73.25 ms"));
        }
        let mut coalesced = performance::Component::default();
        snapshot.performance.timing.windowendns = 2_000_000_000;
        timing.sync(Some(&snapshot));
        snapshot.performance.timing.between.samples = 3;
        snapshot.performance.timing.between.averagems = 4.5;
        snapshot.performance.timing.windowendns += 2_000_000_000;
        snapshot.performance.timing.displayframesbehind = Some(2);
        timing.sync(Some(&snapshot));
        coalesced.sync(Some(&snapshot));
        let consecutive = tree.visit(timing.view(Some(&snapshot)), false);
        let skipped = tree.visit(coalesced.view(Some(&snapshot)), false);
        assert_eq!(consecutive.labels, skipped.labels);
        assert!(skipped.labels.iter().any(|label| label == "4.50 ms"));
        assert!(skipped.labels.iter().any(|label| label == "2"));
        snapshot.performance.timing.windowendns += 2_000_000_000;
        snapshot.performance.timing.between.samples = 0;
        assert!(
            !tree
                .visit(coalesced.view(Some(&snapshot)), false)
                .labels
                .iter()
                .any(|s| s == "4.50 ms")
        );
        snapshot.running = false;
        snapshot.capture.identity.session = 1;
        snapshot.performance.capturesamples = 1;
        snapshot.performance.capturems = 1.25;
        timing.set(performance::Preference::Compact, false);
        let stopped = tree.visit(timing.view(Some(&snapshot)), false);
        assert!(stopped.labels.iter().any(|s| s == "1.25 ms"));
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
        assert!(
            card.task_summary(Some(detection))
                .starts_with("Detection · ")
        );
        assert!(
            card.task_summary(Some(segmentation))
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
            dispatch: None,
            deployment: None,
            model: crate::generated::LiveModelSelection {
                deployment: None,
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
                card.task_summary(Some(detection)),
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
        assert!(
            card.task_summary(Some(detection))
                .starts_with("Keypoints · ")
        );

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
                (true, true, skeletons)
            );
        }
        draft.workflows.live.engine = InferenceArtifactKind::Weights;
        assert!(ready_model(&snapshot, &draft).is_none());
        draft.workflows.live.engine = snapshot.admittedmodel.as_ref().unwrap().model.engine;
        draft.workflows.live.request.weightspath = "/replacement.pt".into();
        assert!(ready_model(&snapshot, &draft).is_none());
    }

    #[test]
    fn source_choice_uses_the_generated_default_and_is_editable_only_while_stopped() {
        let mut component = Component::default();
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut settings = crate::view::settings::installed_settings_model();
        assert_eq!(
            component.source(),
            crate::generated::default_request_liveStartsource().unwrap()
        );
        assert!(model.live_start_available(LiveSource::Screen));
        assert!(!model.live_start_available(LiveSource::VideoDevice));
        let mut tree = LiveTree::new();
        component.custom_rate = "60000/1001".into();
        let view = || component.view(&model, &settings, None, 1280.0);
        for input in tree.click_and_enter(view, "live.rate.apply") {
            assert!(matches!(
                input,
                Message::Rate(SourceRate {
                    numerator: 60000,
                    denominator: 1001
                })
            ));
        }
        for input in tree.click_and_enter(view, "live.rate.source") {
            assert!(matches!(
                input,
                Message::Rate(SourceRate {
                    numerator: 0,
                    denominator: 1
                })
            ));
        }
        for input in tree.click_and_enter(view, "live.engine.onnx") {
            assert!(matches!(
                input,
                Message::Engine(InferenceArtifactKind::Onnx)
            ));
        }
        for input in tree.click_and_enter(view, VIDEO_DEVICE_ID) {
            assert!(matches!(input, Message::Source(LiveSource::VideoDevice)));
            component.update(&model, &mut settings, input).unwrap();
        }
        assert_eq!(component.source(), LiveSource::VideoDevice);
        model.live_snapshot.as_mut().unwrap().running = true;
        component
            .update(&model, &mut settings, Message::Source(LiveSource::Screen))
            .unwrap();
        assert_eq!(component.source(), LiveSource::VideoDevice);
        let mut live = crate::view_model::test_support::screen_editing();
        live.capture.cadence.source = SourceRate {
            numerator: 60,
            denominator: 1,
        };
        live.capture.previouscrop = Some(live.capture.committed.clone());
        model.live_snapshot = Some(live);
        component.sync(&model);
        // The menu owns its overlay. Drive the mounted strip's keyboard focus
        // through the selector and its final Discard row.
        let mut ui = iced_runtime::UserInterface::build(
            component.view(&model, &settings, None, 1280.0),
            iced::Size::new(1280.0, 1500.0),
            Default::default(),
            &mut tree.renderer,
        );
        ui.operate(
            &tree.renderer,
            &mut widget::operation::focusable::focus("live.crop.select".into()),
        );
        let cursor = iced::mouse::Cursor::Unavailable;
        let mut messages = Vec::new();
        for (key, code) in [
            (Named::Enter, Code::Enter),
            (Named::ArrowDown, Code::ArrowDown),
            (Named::Enter, Code::Enter),
        ] {
            ui.update(
                &iced::window::Headless,
                &iced_runtime::core::shell::Waker::noop(),
                &[(key_press(Key::Named(key), code), cursor)],
                cursor,
                &mut tree.renderer,
                &mut messages,
            );
        }
        assert!(matches!(messages.as_slice(), [Message::CancelCrop]));
        drop(ui);
        model.live_snapshot.as_mut().unwrap().capture.mode = LiveCaptureMode::Processing;
        component.sync(&model);
        let view = || component.view(&model, &settings, None, 1280.0);
        for input in tree.click_and_enter(view, "live.crop.begin") {
            assert!(matches!(input, Message::BeginCrop));
        }
        for input in tree.click_and_enter(view, "live.crop.undo") {
            assert!(matches!(input, Message::UndoCrop));
        }
        for (id, d) in [("live.rate.preferred", 1), ("live.rate.half", 2)] {
            for input in tree.click_and_enter(view, id) {
                assert!(
                    matches!(input, Message::Rate(rate) if rate.numerator == 60 && rate.denominator == d)
                );
            }
        }
    }

    #[test]
    fn a_constrained_crop_menu_reveals_keyboard_selection_and_activates_the_pointer_row() {
        use crate::view::shared::scroll::FindControl;
        use iced::advanced::widget::Operation;
        use iced_runtime::UserInterface;
        type Menu<'a> = UserInterface<'a, Message, crate::fluent_theme::Theme, iced::Renderer>;

        fn measure(
            ui: &mut Menu<'_>,
            renderer: &iced::Renderer,
            id: &str,
        ) -> crate::view::shared::scroll::ControlBounds {
            let mut find = FindControl::new(widget::Id::from(id.to_owned()));
            ui.operate(renderer, &mut widget::operation::black_box(&mut find));
            let widget::operation::Outcome::Some(Some(bounds)) = find.finish() else {
                panic!("missing {id}")
            };
            bounds
        }
        fn send<const N: usize>(
            ui: &mut Menu<'_>,
            renderer: &mut iced::Renderer,
            events: [(iced::Event, iced::Point); N],
        ) -> Vec<Message> {
            let events =
                events.map(|(event, point)| (event, iced::mouse::Cursor::Available(point)));
            let mut messages = Vec::new();
            ui.update(
                &iced::window::Headless,
                &iced_runtime::core::shell::Waker::noop(),
                &events,
                events.last().unwrap().1,
                renderer,
                &mut messages,
            );
            messages
        }

        let mut model = crate::view_model::test_support::bootstrapped();
        let mut live = crate::view_model::test_support::screen_editing();
        live.capture.regions = vec![live.capture.committed.clone(); 16];
        model.live_snapshot = Some(live);
        let mut editor = None;
        crop_editor::Editor::sync(
            &mut editor,
            Some(&model.live_snapshot.as_ref().unwrap().capture),
        );
        let size = iced::Size::new(620., 144.);
        let mut renderer = LiveTree::new().renderer;
        let strip = |ready| {
            container(crop_editor::strip(&model, editor.as_ref(), ready, 14.))
                .width(iced::Fill)
                .height(iced::Fill)
        };
        let mut ui = UserInterface::build(strip(true), size, Default::default(), &mut renderer);
        ui.operate(
            &renderer,
            &mut widget::operation::focusable::focus("live.crop.select".into()),
        );
        let enter = || key_press(Key::Named(Named::Enter), Code::Enter);
        let down = || key_press(Key::Named(Named::ArrowDown), Code::ArrowDown);
        let press =
            || iced::Event::Mouse(iced::mouse::Event::ButtonPressed(iced::mouse::Button::Left));
        let away = iced::Point::new(600., 130.);
        assert!(send(&mut ui, &mut renderer, [(enter(), away)]).is_empty());
        for _ in 0..16 {
            assert!(send(&mut ui, &mut renderer, [(down(), away)]).is_empty());
        }
        ui = UserInterface::build(strip(true), size, ui.into_cache(), &mut renderer);
        let discard = measure(&mut ui, &renderer, "live.crop.cancel");
        let visible = discard.visible().expect("revealed Discard row");
        assert!((visible.height - discard.target.height).abs() < 1.0);
        let mut label: Element<'_, Message> = text("Discard draft").into();
        let mut tree = widget::Tree::new(&label);
        tree.diff(&mut label);
        let label = label.as_widget_mut().layout(
            &mut tree,
            &renderer,
            &layout::Limits::new(iced::Size::ZERO, size),
        );
        assert!(
            visible.width + 1.0 >= label.size().width + 8.0,
            "popup must display the label and horizontal padding"
        );
        let last = measure(&mut ui, &renderer, "live.crop.select.15")
            .visible()
            .unwrap()
            .center();
        assert!(
            send(
                &mut ui,
                &mut renderer,
                [(
                    iced::Event::Mouse(iced::mouse::Event::CursorMoved { position: last }),
                    last,
                )],
            )
            .is_empty()
        );
        assert!(send(&mut ui, &mut renderer, [(down(), last)]).is_empty());
        let clicked = send(
            &mut ui,
            &mut renderer,
            [(press(), last), (press(), visible.center())],
        );
        assert!(matches!(
            clicked.as_slice(),
            [Message::Crop(_, CropEdit::Select(15))]
        ));

        ui.operate(
            &renderer,
            &mut widget::operation::focusable::focus("live.crop.select".into()),
        );
        assert!(send(&mut ui, &mut renderer, [(enter(), away)]).is_empty());
        // Crop 1 and Discard can occupy the same row across a same-source preview loss.
        assert!(
            measure(&mut ui, &renderer, "live.crop.select.0")
                .visible()
                .is_some()
        );
        ui = UserInterface::build(strip(false), size, ui.into_cache(), &mut renderer);
        let space = || key_press(Key::Named(Named::Space), Code::Space);
        assert!(send(&mut ui, &mut renderer, [(space(), away)]).is_empty());
        assert!(
            measure(&mut ui, &renderer, "live.crop.cancel")
                .visible()
                .is_some()
        );
        assert!(matches!(
            send(&mut ui, &mut renderer, [(enter(), away)]).as_slice(),
            [Message::CancelCrop]
        ));
    }

    #[test]
    fn crop_selector_uses_keyboard_and_a_full_list_retires_add_focus() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut live = crate::view_model::test_support::screen_editing();
        live.capture.maximumregions = 2;
        live.capture.regions = vec![live.capture.committed.clone()];
        model.live_snapshot = Some(live);
        let capture = &model.live_snapshot.as_ref().unwrap().capture;
        let mut draft = None;
        crop_editor::Editor::sync(&mut draft, Some(capture));
        let mut editor = draft.unwrap();
        let mut picker = LiveTree::new();
        let add = picker.click(
            crop_editor::strip(&model, Some(&editor), true, 14.0),
            "live.crop.add",
        );
        let Message::Crop(identity, edit @ CropEdit::Add) = add else {
            panic!("add crop")
        };
        editor.edit(&identity, edit, capture);
        let view = || crop_editor::strip(&model, Some(&editor), true, 14.0);
        let press = |picker: &mut LiveTree, key, code| {
            picker.input(&mut view(), key_press(Key::Named(key), code), |_| {
                iced::Point::ORIGIN
            })
        };
        assert!(press(&mut picker, Named::Enter, Code::Enter).is_empty());
        picker.operate(
            view(),
            1020.0,
            &mut widget::operation::focusable::focus("live.crop.select".into()),
        );
        assert!(press(&mut picker, Named::Enter, Code::Enter).is_empty());
        assert!(press(&mut picker, Named::ArrowUp, Code::ArrowUp).is_empty());
        assert!(
            matches!(press(&mut picker, Named::Enter, Code::Enter).as_slice(),
                [Message::Crop(owner, CropEdit::Select(0))] if owner == &identity)
        );
        for _ in 0..2 {
            let message = picker.click(
                crop_editor::strip(&model, Some(&editor), true, 14.0),
                "live.crop.remove",
            );
            let Message::Crop(owner, edit @ CropEdit::Remove) = message else {
                panic!("remove crop")
            };
            assert_eq!(owner, identity);
            editor.edit(&owner, edit, capture);
        }
        let strip = || crop_editor::strip(&model, Some(&editor), true, 14.0);
        let empty = picker.visit(strip(), false);
        for id in ["live.crop.width", "live.crop.height", "live.crop.center"] {
            assert!(!empty.bounds.contains_key(&widget::Id::new(id)));
        }
        assert!(
            empty
                .bounds
                .contains_key(&widget::Id::new("live.crop.apply"))
        );
        let Message::Crop(owner, edit @ CropEdit::Add) = picker.click(strip(), "live.crop.add")
        else {
            panic!("add to empty draft")
        };
        editor.edit(&owner, edit, capture);
        let strip = || crop_editor::strip(&model, Some(&editor), true, 14.0);
        let apply =
            picker.visit(strip(), false).bounds[&widget::Id::new("live.crop.apply")].center();
        let mouse = |pressed| {
            iced::Event::Mouse(if pressed {
                iced::mouse::Event::ButtonPressed(iced::mouse::Button::Left)
            } else {
                iced::mouse::Event::ButtonReleased(iced::mouse::Button::Left)
            })
        };
        assert!(
            picker
                .input(&mut strip(), mouse(true), |_| apply)
                .is_empty()
        );
        let mut blocked_strip = crop_editor::strip(&model, Some(&editor), false, 14.0);
        assert!(
            picker
                .input(&mut blocked_strip, mouse(false), |_| apply)
                .is_empty()
        );
        drop(blocked_strip);
        let Message::Crop(owner, edit @ CropEdit::Apply) = picker.click(strip(), "live.crop.apply")
        else {
            panic!("apply restored draft")
        };
        let saved = editor.edit(&owner, edit, capture).unwrap();
        assert_eq!(
            saved.regions.as_slice(),
            std::slice::from_ref(&capture.defaultcrop)
        );
        let mut strip = crop_editor::strip(&model, Some(&editor), true, 14.0);
        assert!(picker.input(&mut strip, mouse(true), |_| apply).is_empty());
        drop(strip);
        let capture = &mut model.live_snapshot.as_mut().unwrap().capture;
        capture.mode = LiveCaptureMode::Processing;
        capture.previouscrop = Some(capture.committed.clone());
        let processing = || crop_editor::strip(&model, None, false, 14.0);
        let begin =
            picker.visit(processing(), false).bounds[&widget::Id::new("live.crop.begin")].center();
        assert!(
            picker
                .input(&mut processing(), mouse(false), |_| begin)
                .is_empty()
        );
        assert!(matches!(
            picker.click(processing(), "live.crop.begin"),
            Message::BeginCrop
        ));
        assert!(matches!(
            picker.click(processing(), "live.crop.undo"),
            Message::UndoCrop
        ));
    }

    #[test]
    fn region_toggles_submit_the_selected_crop_and_cutoff() {
        use crate::generated::*;
        let mut policy = crate::view::settings::installed_settings_model()
            .draft
            .unwrap()
            .workflows
            .live
            .policy;
        let mut region = default_livepolicyregion().unwrap();
        region.id.value = 3;
        region.allowcutoff = false;
        policy.regions.push(region);
        policy.crops = vec![LiveCropRule {
            background: true,
            savefalsepositives: false,
        }];
        let crops = [crate::view_model::test_support::screen_editing()
            .capture
            .committed];
        let mut editor = regions::Editor::default();
        editor.update(&policy, regions::Action::Select(3));
        let view = || editor.view(&policy, &[], true, None, &crops);
        let mut tree = LiveTree::new();
        for input in tree.click_and_enter(view, "live.crop.0.background") {
            assert!(
                matches!(input, Message::Region(regions::Action::Crop(0, rule)) if !rule.background && !rule.savefalsepositives)
            );
        }
        for input in tree.click_and_enter(view, "live.crop.0.save") {
            assert!(
                matches!(input, Message::Region(regions::Action::Crop(0, rule)) if rule.background && rule.savefalsepositives)
            );
        }
        for input in tree.click_and_enter(view, "live.region.allow-cutoff") {
            assert!(matches!(
                input,
                Message::Region(regions::Action::AllowCutoff(true))
            ));
        }
    }

    #[test]
    fn camera_start_and_processing_slot_reuse_keep_the_full_height_workspace() {
        use crate::presentation_surface::Placement;
        use crate::view_model::test_support::{
            bootstrapped, live_image, live_surface, screen_editing,
        };

        presentation_surface::reset_test_releases();
        let mut model = bootstrapped();
        model.set_foreground_feature(crate::generated::FeatureId::Live);
        let mut component = Component::default();
        let mut settings = crate::view::settings::installed_settings_model();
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
                true,
            );
        }
        drop(preview_read);

        let crop = live_image(&state, 8, false);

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
        assert_eq!(initial.regions, [capture.capture.committed.clone()]);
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
        assert_eq!(draft.regions[0].width, 319);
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
        assert_eq!(crop.regions[0].width, 319);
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
