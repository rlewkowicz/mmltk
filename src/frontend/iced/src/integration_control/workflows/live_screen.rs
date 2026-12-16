//! Packaged screen acceptance. Pointer coordinates come from the mounted Iced
//! widgets; capture identity and pixel receipts come from the submitted GPU draw.
use super::{Step, control, primary};
use crate::generated::*;
use crate::integration_control::{Driver, Phase, ProbeOutcome, probe, widget_ops};
use crate::message::Message as RootMessage;
use crate::presentation_surface::{self as surface, Surface};
use crate::view::settings::SettingsModel;
use crate::view_model::ApplicationModel;
use iced::{Rectangle, Task};

#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen(module = "/src/presentation_surface/graphics.mjs")]
extern "C" {
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = settleRetainedWorkspace)]
    fn settle_retained_workspace(session: u64, completed: &wasm_bindgen::JsValue);
}

const IMAGE: &str = "live.crop.image";
const RECT: &str = "live.crop.rectangle";
const PREVIEW: &str = "live.crop.preview";
use crate::view::workspace::STABLE_ID as WORKSPACE;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Check {
    Initial,
    Refreshed,
    Center,
    Native,
    Onnx,
    TensorRt,
    MaskOff,
    Reopened,
    Moved,
    Edge,
    Corner,
    Centered,
    Width,
    Typed,
    Reset,
    Applied,
    Undone,
    EditingApplied,
    Resized,
    ChangedDraft,
    Cancelled,
    Leaving,
    Navigated,
    Restarted,
    RestartedRefreshed,
    RestartedApplied,
    Retained,
    RawAnnotation,
    Upscale,
    DerivedAnnotation,
}
impl Check {
    fn engine(self) -> Option<InferenceArtifactKind> {
        match self {
            Self::Native => Some(InferenceArtifactKind::Weights),
            Self::Onnx => Some(InferenceArtifactKind::Onnx),
            Self::TensorRt => Some(InferenceArtifactKind::TensorRt),
            _ => None,
        }
    }

    fn admits_image(self, ready: &LiveReadyModel, image: &LiveImageMetadata) -> bool {
        image.analyzed
            && image.modelgeneration != 0
            && image.modelgeneration == ready.generation
            && self
                .engine()
                .is_none_or(|engine| ready.model.engine == engine)
    }

    fn preview(self) -> bool {
        matches!(
            self,
            Self::Initial
                | Self::Refreshed
                | Self::Restarted
                | Self::RestartedRefreshed
                | Self::Reopened
                | Self::Moved
                | Self::Edge
                | Self::Corner
                | Self::Centered
                | Self::Width
                | Self::Typed
                | Self::Reset
                | Self::EditingApplied
                | Self::Resized
                | Self::ChangedDraft
                | Self::Leaving
        )
    }
    fn annotation(self) -> bool {
        matches!(self, Self::RawAnnotation | Self::DerivedAnnotation)
    }
}
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Stage {
    Page,
    TimingPreferences(u8),
    #[cfg(target_arch = "wasm32")]
    TimingCard(bool),
    TimingReload,
    OpenPresets,
    Preset,
    CustomArtifact,
    PickArtifact,
    ConfirmArtifact,
    ArtifactSelected,
    ToggleMasks(bool),
    Enable,
    Tracking,
    Smoothing,
    Engine(Check),
    Rate(bool),
    Start,
    Initial,
    RefusalApplied,
    SignedChanged,
    SignedEditing,
    SignedCancelDraft,
    SignedCancelled,
    FullApplied,
    FullReopened,
    SeedDraft,
    SeedApplied,
    AwaitFixture(u32),
    FixtureReady,
    Reveal(Check),
    Measure(Check),
    CropWheel(u8),
    DraftStart,
    DraftApplied,
    DraftRestored,
    DraftReopened,
    Settle(Check),
    Settling(Check),
    Sample(Check),
    Pending(Check),
    Begin(Check),
    Drag(Check),
    Field(Check),
    FieldPending(Check),
    Reset(Check),
    Center,
    Undo,
    Apply,
    CropMenu(Check),
    Cancel(Check),
    Leave,
    Return,
    Stop,
    Stopped,
    RetainedRedraw,
    RetainedQuiet,
    RestoreCompact,
    LoadProfile,
    ProfileSaved,
    ProfileLoaded,
    ProfileLayer,
    ProfileClose,
    ProfileReopen,
    ProfileGrid,
    ProfileDetails,
    ProfileEditor,
    Receiver(Check),
    AfterRaw,
}
#[derive(Default)]
pub(in crate::integration_control) struct State {
    image: Rectangle,
    rect: Rectangle,
    extent: [u32; 2],
    expected: [f32; 4],
    sampled: [u32; 4],
    skeleton_bounds: Vec<f64>,
    box_bounds: Vec<[f32; 4]>,
    session: u64,
    coordinates: u64,
    generation: u64,
    sampling_generation: u64,
    live_frame: Option<VisualFrame>,
    derived: Option<VisualFrame>,
    reset_done: bool,
    restarted: bool,
    refresh_after: u64,
    after_measurement: Option<Stage>,
    original_crop: Option<LiveCaptureFacts>,
    saved_regions: Vec<LiveCropPlacement>,
    retries: u8,
    expected_open: Option<AnnotationOpen>,
    profile_layer: u32,
    profile_grid: Rectangle,
    pub(in crate::integration_control) annotation_open: Option<(AnnotationOpen, u64)>,
}
fn phase(stage: Stage) -> Phase {
    Phase::Workflows(Step::Screen(stage))
}
fn region(r: &VisualRegion) -> [u32; 4] {
    [r.x, r.y, r.width, r.height]
}
fn bounds(r: Rectangle) -> [f32; 4] {
    [r.x, r.y, r.width, r.height]
}
// CLEANUP-OFF: Scenario entry-point signature; the state machine body is specific to Live screen capture.
impl State {
    pub(super) fn advance(
        &mut self,
        widgets: &mut widget_ops::RevealState,
        driver: &mut Driver,
        stage: Stage,
        model: &ApplicationModel,
        settings: &SettingsModel,
        active: FeatureId,
        requested: Option<Surface>,
    ) -> Task<RootMessage> {
        // CLEANUP-ON
        let full = driver.viewer_scenario == "live-screen";
        let refused = driver.viewer_scenario == "live-screen-refused";
        let masks = driver.viewer_scenario == "live-screen-masks";
        let dma = driver.viewer_scenario == "live-screen-dma";
        let analysis = full
            || masks
            || driver.viewer_scenario == "live-screen-host"
            || (dma && matches!(stage, Stage::Sample(check) if check.engine().is_some()));
        let host = driver.viewer_scenario == "live-screen-host";
        let permission = driver.viewer_scenario == "live-screen-permission";
        let nav = crate::view::navigation::stable_id;
        let next = |driver: &mut Driver, stage| driver.advance_to(phase(stage));
        let live = model.live_snapshot.as_ref();
        let settled = !settings.has_local_edits();
        match stage {
            Stage::Page => control(widgets, driver, nav(FeatureId::Live)),
            Stage::TimingPreferences(step) if active == FeatureId::Live => {
                #[cfg(target_arch = "wasm32")]
                {
                    let window = web_sys::window().expect("browser window");
                    let (Ok(Some(saved)), Ok(Some(session))) =
                        (window.local_storage(), window.session_storage())
                    else {
                        driver.fail("Packaged timing preferences require browser storage");
                        return Task::none();
                    };
                    const RESUME: &str = "mmltk.acceptance.ttd.reload";
                    if step == 0 {
                        match session.get_item(RESUME).ok().flatten().as_deref() {
                            Some("average-off") => return next(driver, Stage::TimingCard(false)),
                            Some("compact-off") => return next(driver, Stage::TimingCard(true)),
                            None => {}
                            _ => {
                                driver.fail("Unexpected timing preference reload checkpoint");
                                return Task::none();
                            }
                        }
                    }
                    let expected = match step {
                        1 | 6 => Some(("mmltk.live.ttd.average", "false")),
                        3 | 8 => Some(("mmltk.live.ttd.average", "true")),
                        4 => Some(("mmltk.live.ttd.compact", "false")),
                        7 => Some(("mmltk.live.ttd.compact", "true")),
                        _ => None,
                    };
                    if let Some((key, value)) = expected
                        && saved.get_item(key).ok().flatten().as_deref() != Some(value)
                    {
                        return Task::none();
                    }
                    if step == 1 || step == 4 {
                        driver.phase = phase(Stage::TimingReload);
                        if session
                            .set_item(
                                RESUME,
                                if step == 1 {
                                    "average-off"
                                } else {
                                    "compact-off"
                                },
                            )
                            .is_err()
                        {
                            driver.fail("Could not save the timing remount checkpoint");
                        }
                        return Task::none();
                    }
                    if step == 8 {
                        if saved
                            .get_item("mmltk.live.ttd.compact")
                            .ok()
                            .flatten()
                            .as_deref()
                            != Some("true")
                        {
                            driver.fail("Final timing preferences did not restore Compact");
                            return Task::none();
                        }
                        if session.remove_item(RESUME).is_err() {
                            driver.fail("Could not clear the timing preference checkpoint");
                            return Task::none();
                        }
                        return next(driver, Stage::CustomArtifact);
                    }
                }
                control(
                    widgets,
                    driver,
                    if matches!(step, 3 | 6) {
                        "live.ttd.compact"
                    } else {
                        "live.ttd.average"
                    },
                )
            }
            #[cfg(target_arch = "wasm32")]
            Stage::TimingCard(_)
                if active == FeatureId::Live && live.is_some() && widgets.begin_location() =>
            {
                widget_ops::locate("live.ttd.details".into(), driver.generation)
            }
            Stage::Return if active == FeatureId::Predict => {
                control(widgets, driver, nav(FeatureId::Live))
            }
            Stage::AfterRaw if active == FeatureId::Annotate => {
                control(widgets, driver, nav(FeatureId::Live))
            }
            Stage::CustomArtifact if active == FeatureId::Live && settled => {
                control(widgets, driver, "live.model.custom_weights")
            }
            Stage::PickArtifact => super::picker_entry(
                widgets,
                driver,
                model,
                if masks {
                    "uniform-mask.pt"
                } else {
                    "screen-weights.pt"
                },
            ),
            Stage::ConfirmArtifact if model.dialog_browse_available() => {
                control(widgets, driver, "dialog.file.select")
            }
            Stage::ArtifactSelected
                if settled
                    && settings.draft.as_ref().is_some_and(|s| {
                        s.workflows.live.modelsource
                            == crate::generated::ModelSelectionSource::Custom
                            && !s.workflows.live.request.weightspath.is_empty()
                    }) =>
            {
                next(
                    driver,
                    if dma {
                        Stage::Start
                    } else if full {
                        Stage::Tracking
                    } else {
                        Stage::Enable
                    },
                )
            }
            Stage::ToggleMasks(enabled)
                if settled
                    && settings
                        .draft
                        .as_ref()
                        .is_some_and(|s| s.workflows.live.display.masks != enabled) =>
            {
                control(widgets, driver, "live.masks")
            }
            Stage::OpenPresets if active == FeatureId::Live && settled => control(
                widgets,
                driver,
                crate::view::workflow::model_card::chooser_id(FeatureId::Live),
            ),
            Stage::Preset if active == FeatureId::Live && settled => {
                let preset = RFDETR_PRESET_CATALOG
                    .iter()
                    .find(|preset| preset.task == ModelTask::Segmentation)
                    .unwrap();
                control(
                    widgets,
                    driver,
                    crate::view::workflow::model_card::preset_id(FeatureId::Live, preset),
                )
            }
            Stage::Engine(check)
                if settled
                    && (!full
                        || check == Check::Native
                        || live.is_some_and(|s| {
                            let source = &s.capture.cadence.source;
                            let negotiated = &s.capture.cadence.negotiated;
                            let scale = if check == Check::Onnx { 2 } else { 1 };
                            source.numerator > 0
                                && negotiated.numerator > 0
                                && u128::from(negotiated.numerator)
                                    * u128::from(source.denominator)
                                    * scale
                                    == u128::from(source.numerator)
                                        * u128::from(negotiated.denominator)
                        })) =>
            {
                control(
                    widgets,
                    driver,
                    match check {
                        Check::Native => "live.engine.native",
                        Check::Onnx => "live.engine.onnx",
                        Check::TensorRt => "live.engine.tensorrt",
                        _ => unreachable!(),
                    },
                )
            }
            Stage::Rate(half) if settled => control(
                widgets,
                driver,
                if half {
                    "live.rate.half"
                } else {
                    "live.rate.source"
                },
            ),
            Stage::Enable if active == FeatureId::Live && settled => {
                control(widgets, driver, "live.analysis.enabled")
            }
            Stage::Tracking if active == FeatureId::Live && settled => {
                control(widgets, driver, "live.tracking.enabled")
            }
            Stage::Smoothing if active == FeatureId::Live && settled => {
                control(widgets, driver, "live.tracking.smooth")
            }
            Stage::Start
                if active == FeatureId::Live
                    && settled
                    && model.live_start_available(LiveSource::Screen)
                    && settings
                        .draft
                        .as_ref()
                        .is_some_and(|draft| draft.workflows.live.enablemodel == analysis) =>
            {
                control(widgets, driver, primary(FeatureId::Live))
            }
            Stage::Initial if permission && model.live_stop_available() => {
                next(driver, Stage::AwaitFixture(0))
            }
            Stage::Initial if refused && model.live_preview_matches() => {
                let capture = &live.unwrap().capture;
                if self.restarted {
                    self.after_measurement = Some(Stage::Reveal(Check::Restarted));
                    return next(driver, Stage::AwaitFixture(4));
                }
                let placements = &capture.rejectedplacements;
                if capture.croprefusal.is_none()
                    || model.live_cancel_available()
                    || model.live_undo_available()
                    || placements
                        .iter()
                        .map(|p| (p.x, p.y, p.extent.width, p.extent.height))
                        .collect::<Vec<_>>()
                        != [
                            (i32::MIN, -100, 256, 256),
                            (-288, 205, 256, 256),
                            (i32::MAX, 205, 256, 256),
                        ]
                {
                    driver.fail("Saved signed crop refusal lost its exact placements or admitted invalid history");
                    return Task::none();
                }
                self.saved_regions = placements.clone();
                self.saved_regions[0].x = 0;
                self.saved_regions[2].x = 288;
                self.original_crop = Some(capture.clone());
                self.after_measurement = Some(Stage::RefusalApplied);
                next(driver, Stage::AwaitFixture(0))
            }
            Stage::RefusalApplied if model.live_crop_available(LiveCaptureMode::Processing) => {
                let capture = &live.unwrap().capture;
                let expected: Vec<_> = self
                    .saved_regions
                    .iter()
                    .map(|p| VisualRegion {
                        x: (((capture.sourceextent.width - p.extent.width) / 2) as i64
                            + i64::from(p.x)) as u32,
                        y: (((capture.sourceextent.height - p.extent.height) / 2) as i64
                            + i64::from(p.y)) as u32,
                        width: p.extent.width,
                        height: p.extent.height,
                    })
                    .collect();
                if capture.identity != self.original_crop.as_ref().unwrap().identity
                    || capture.croprefusal.is_some()
                    || !capture.rejectedplacements.is_empty()
                    || capture.fullsource
                    || capture.regions != expected
                    || capture.previouscrop.is_some()
                    || !capture.previousregions.is_empty()
                {
                    driver.fail("Corrected signed crops changed identity, order or retained an invalid Undo layout");
                    return Task::none();
                }
                self.expected = region(&capture.regions[0]).map(|v| v as f32);
                self.original_crop = Some(capture.clone());
                next(driver, Stage::Reveal(Check::Center))
            }
            Stage::SignedChanged if model.live_undo_available() => {
                let original = self.original_crop.as_ref().unwrap();
                let capture = &live.unwrap().capture;
                let mut expected = original.regions.clone();
                expected[0].x += 64;
                if capture.identity != original.identity
                    || capture.regions != expected
                    || capture.previousregions != original.regions
                    || capture.previouscrop.as_ref() != Some(&original.committed)
                {
                    driver.fail(
                        "Second valid layout did not retain the corrected ordered crops for Undo",
                    );
                    return Task::none();
                }
                next(driver, Stage::Reveal(Check::Applied))
            }
            Stage::SignedEditing | Stage::SignedCancelled
                if model.live_crop_available(LiveCaptureMode::Processing) =>
            {
                let original = self.original_crop.as_ref().unwrap();
                let capture = &live.unwrap().capture;
                if capture.previouscrop.is_some() {
                    return Task::none();
                }
                if capture.identity != original.identity
                    || capture.regions != original.regions
                    || capture.committed != original.committed
                    || capture.croprefusal.is_some()
                    || !capture.rejectedplacements.is_empty()
                {
                    driver.fail("Undo or Cancel did not preserve the corrected signed crop layout");
                    return Task::none();
                }
                if stage == Stage::SignedEditing {
                    control(widgets, driver, "live.crop.begin")
                } else {
                    next(driver, Stage::Reveal(Check::Cancelled))
                }
            }
            Stage::SignedCancelDraft if model.live_preview_matches() => {
                self.after_measurement = Some(Stage::SignedCancelled);
                next(driver, Stage::AwaitFixture(2))
            }
            Stage::Initial if masks && model.live_preview_matches() => {
                let capture = &live.unwrap().capture;
                if !capture.fullsource
                    || capture.croprefusal.is_some()
                    || !capture.defaultregions.is_empty()
                    || !capture.rejectedplacements.is_empty()
                    || capture.regions.as_slice() != std::slice::from_ref(&capture.committed)
                    || region(&capture.committed) != [0, 0, 1024, 768]
                {
                    driver.fail("Unset Live crops did not select the entire monitor");
                    return Task::none();
                }
                control(widgets, driver, "live.crop.apply")
            }
            Stage::FullApplied if model.live_crop_available(LiveCaptureMode::Processing) => {
                let capture = &live.unwrap().capture;
                let Some((_, content)) = requested.and_then(surface::drawable_prediction) else {
                    return Task::none();
                };
                let Some(image) = content.live_metadata() else {
                    return Task::none();
                };
                if image.capture.preview || !image.analyzed {
                    return Task::none();
                }
                if !capture.fullsource
                    || capture.croprefusal.is_some()
                    || image.capture.identity != capture.identity
                    || image.capture.sampled != capture.committed
                    || image.capture.cropregions != capture.regions
                    || region(&image.capture.sampled) != [0, 0, 1024, 768]
                {
                    driver.fail(
                        "Empty Apply did not publish full-source detections with the monitor",
                    );
                    return Task::none();
                }
                control(widgets, driver, "live.crop.begin")
            }
            Stage::FullReopened if model.live_preview_matches() => {
                control(widgets, driver, "live.crop.add")
            }
            Stage::SeedDraft if model.live_preview_matches() => {
                control(widgets, driver, "live.crop.apply")
            }
            Stage::SeedApplied if model.live_crop_available(LiveCaptureMode::Processing) => {
                let capture = &live.unwrap().capture;
                if capture.fullsource
                    || capture.croprefusal.is_some()
                    || capture.committed != capture.defaultcrop
                    || capture.regions.as_slice() != std::slice::from_ref(&capture.defaultcrop)
                {
                    driver.fail("The centered edit seed did not replace full-source processing");
                    return Task::none();
                }
                control(widgets, driver, "live.crop.begin")
            }
            Stage::Initial if !permission && model.live_preview_matches() => next(
                driver,
                Stage::Reveal(if self.restarted {
                    Check::Restarted
                } else {
                    Check::Initial
                }),
            ),
            Stage::FixtureReady if dma || self.after_measurement.is_some() => {
                if let Some(after) = self.after_measurement.take() {
                    next(driver, after)
                } else {
                    driver.fail("Missing continuation after screen measurement");
                    Task::none()
                }
            }
            Stage::FixtureReady if permission => next(driver, Stage::Stop),
            Stage::FixtureReady if masks => driver.advance_to(super::live_review::start()),
            Stage::FixtureReady
                if analysis
                    && live.is_some_and(|s| {
                        s.capture.identity.session == self.session
                            && s.capture.identity.generation > self.coordinates
                            && (s.capture.sourceextent.width, s.capture.sourceextent.height)
                                == (864, 704)
                    }) =>
            {
                next(driver, Stage::Reveal(Check::Resized))
            }
            Stage::Reveal(check) if check.preview() && model.live_preview_matches() => {
                control(widgets, driver, IMAGE)
            }
            Stage::Measure(_) if widgets.begin_location() => {
                widget_ops::locate(RECT.into(), driver.generation)
            }
            Stage::Reveal(check) if !check.preview() => {
                if check.annotation() {
                    if active != FeatureId::Annotate
                        || !model
                            .annotation
                            .snapshot
                            .as_ref()
                            .is_some_and(|s| s.ready && !s.busy)
                    {
                        return Task::none();
                    }
                } else if active != FeatureId::Live
                    || model.live_picker_workspace()
                    || requested.and_then(surface::drawable_prediction).is_none()
                {
                    return Task::none();
                }
                control(widgets, driver, WORKSPACE)
            }
            Stage::Settle(check) => {
                driver.phase = phase(Stage::Settling(check));
                #[cfg(target_arch = "wasm32")]
                {
                    let Some(mut output) = probe::scenario_output() else {
                        driver.fail("Screen observer unavailable");
                        return Task::none();
                    };
                    output.receipt = None;
                    let callback =
                        wasm_bindgen::closure::Closure::once_into_js(move |outcome: String| {
                            output.send(crate::integration_control::Message::ScreenSettled(
                                check,
                                outcome == "observed",
                            ));
                        });
                    crate::integration_control::presentation_settled_js(&callback);
                }
                Task::none()
            }
            Stage::Sample(check) => {
                let id = if check.preview() { PREVIEW } else { WORKSPACE };
                let Some(receipt) = probe::current_receipt(id) else {
                    return Task::none();
                };
                let Some(draw) = receipt.surface.frame else {
                    return Task::none();
                };
                let Some(state) = live else {
                    return Task::none();
                };
                let Some(requested) = requested else {
                    return Task::none();
                };
                let mut applied_crops = Vec::new();
                let (input, product, analyzed) = if check.annotation() {
                    let Some((drawn, image)) = surface::drawable_annotation(requested) else {
                        return Task::none();
                    };
                    let Some((open, baseline)) = self.annotation_open.as_ref() else {
                        return Task::none();
                    };
                    let Some(snapshot) = model.annotation.snapshot.as_ref() else {
                        return Task::none();
                    };
                    if snapshot.inputdocumentepoch <= *baseline
                        || surface::metadata::offered::<crate::generated::AnnotationImageMetadata>()
                            .is_none_or(|offered| offered.frame != image.metadata.frame)
                        || drawn.frame != Some(draw)
                    {
                        return Task::none();
                    }
                    if Some(open) != self.expected_open.as_ref()
                        || open.crop != open.source.content
                        || image.metadata.frame.extent != open.target
                    {
                        driver.fail(
                            "Screen annotation opened a different source frame, crop or extent",
                        );
                        return Task::none();
                    }
                    (
                        self.live_frame.as_ref().unwrap().revision,
                        image.metadata.frame.revision,
                        analysis,
                    )
                } else {
                    let Some((drawn, content)) = surface::drawable_prediction(requested) else {
                        return Task::none();
                    };
                    let Some(image) = content.live_metadata() else {
                        return Task::none();
                    };
                    // This is the ordinary packaged three-crop scene and its actual monitor
                    // capture, renderer, EGL/native layer, and Wayland compositor.
                    if full && check == Check::Native {
                        let timing = &state.performance.timing;
                        if state.admittedmodel.as_ref().is_none_or(|model| {
                            model.generation == 0
                                || model.generation != timing.displayedmodelgeneration
                        }) || timing.sourcesession != state.capture.identity.session
                            || timing.between.samples == 0
                            || timing.before.samples == 0
                            || timing.detector.samples == 0
                            || timing.post.samples == 0
                            || timing.screen.samples == 0
                            || timing.sourcetodisplay.samples == 0
                            || timing.displayframesbehind.is_none()
                            || !matches!(
                                timing.presentation,
                                LivePresentationStatus::Presented
                                    | LivePresentationStatus::Estimated
                            )
                        {
                            return Task::none();
                        }
                    }
                    let capture = &image.capture;
                    if drawn.frame != Some(draw)
                        || content.frame().revision != draw.content_sequence
                        || capture.preview != check.preview()
                        || capture.identity != state.capture.identity
                        || capture.sourceextent != state.capture.sourceextent
                    {
                        return Task::none();
                    }
                    if check.preview() && !model.live_preview_for(drawn, image) {
                        return Task::none();
                    }
                    if matches!(check, Check::Refreshed | Check::RestartedRefreshed)
                        && image.frame.revision <= self.refresh_after
                    {
                        return Task::none();
                    }
                    if matches!(check, Check::Initial | Check::Restarted) {
                        self.refresh_after = image.frame.revision + 16;
                    }
                    if state.capture.croprefusal.is_some()
                        || !state.capture.rejectedplacements.is_empty()
                    {
                        driver.fail("Screen fixture layout was refused during crop editing");
                        return Task::none();
                    }
                    if capture.cropregions != state.capture.regions
                        || (!check.preview() && capture.sampled != state.capture.committed)
                    {
                        return Task::none();
                    }
                    if analysis && !check.preview() {
                        if !image.analyzed {
                            return Task::none();
                        }
                        if !matches!(check, Check::Retained | Check::Upscale) {
                            let Some(draft) = settings.draft.as_ref() else {
                                return Task::none();
                            };
                            let Some(ready) = crate::view::live::ready_model(state, draft) else {
                                return Task::none();
                            };
                            if !check.admits_image(ready, image) || (masks && !ready.hasmasks) {
                                return Task::none();
                            }
                            if check.engine().is_some()
                                && (!settled
                                    || (check != Check::Native
                                        && ready.generation <= self.generation)
                                    || (host
                                        && (!ready.hasmasks
                                            || draft.workflows.live.display.masks
                                                != (check != Check::Onnx))))
                            {
                                return Task::none();
                            }
                        }
                    }
                    if check == Check::MaskOff
                        && (!settled
                            || !settings
                                .draft
                                .as_ref()
                                .is_some_and(|s| !s.workflows.live.display.masks)
                            || self
                                .live_frame
                                .as_ref()
                                .is_none_or(|previous| previous.revision >= image.frame.revision))
                    {
                        return Task::none();
                    }
                    if image.analyzed != (analysis && !check.preview())
                        || (full
                            && image.analyzed
                            && !image
                                .labels
                                .iter()
                                .any(|label| label.skeleton.joints.len() == 17))
                        || (check.preview()
                            && (model.viewer_annotation_request(FeatureId::Live).is_some()
                                || model.viewer_base_source().is_some()))
                    {
                        driver.fail("Screen preview analysis or receiver admission disagrees with the displayed capture");
                        return Task::none();
                    }
                    if self.session != 0 && self.session != capture.identity.session {
                        driver.fail("Crop edit changed the sharing session");
                        return Task::none();
                    }
                    self.sampling_generation = image.modelgeneration;
                    self.session = capture.identity.session;
                    self.coordinates = capture.identity.generation;
                    self.extent = [capture.sourceextent.width, capture.sourceextent.height];
                    if !check.preview() {
                        self.sampled = region(&capture.sampled);
                        self.skeleton_bounds.clear();
                        self.box_bounds.clear();
                        for label in &image.labels {
                            self.box_bounds.push([
                                label.box_.first.x,
                                label.box_.first.y,
                                label.box_.second.x,
                                label.box_.second.y,
                            ]);
                            let Some(first) = label.skeleton.joints.first() else {
                                continue;
                            };
                            let mut bounds =
                                [first.point.x, first.point.y, first.point.x, first.point.y];
                            for joint in &label.skeleton.joints {
                                bounds[0] = bounds[0].min(joint.point.x);
                                bounds[1] = bounds[1].min(joint.point.y);
                                bounds[2] = bounds[2].max(joint.point.x);
                                bounds[3] = bounds[3].max(joint.point.y);
                            }
                            self.skeleton_bounds.extend(bounds.map(f64::from));
                        }
                        applied_crops.extend(
                            image
                                .capture
                                .cropregions
                                .iter()
                                .flat_map(|r| region(r).map(f64::from)),
                        );
                        let selected = state
                            .capture
                            .regions
                            .first()
                            .unwrap_or(&state.capture.committed);
                        if matches!(check, Check::Applied | Check::RestartedApplied)
                            && region(selected).map(|v| v as f32) != self.expected
                        {
                            crate::integration_control::reporting::emit(|sink| {
                                sink.record(
                                    "integration.screen_crop_wait",
                                    WORKSPACE,
                                    &format!(
                                        "{check:?}: expected={:?}, selected={:?}, committed={:?}",
                                        self.expected, selected, state.capture.committed
                                    ),
                                    region(selected).map(f64::from),
                                );
                            });
                            return Task::none();
                        }
                        self.expected = region(selected).map(|v| v as f32);
                        if full
                            && check.engine().is_some()
                            && !image
                                .decisions
                                .iter()
                                .any(|d| d.trackid != 0 && d.displaybox.is_some())
                        {
                            let tracking = &settings
                                .draft
                                .as_ref()
                                .unwrap()
                                .workflows
                                .live
                                .display
                                .tracking;
                            driver.fail(&format!(
                                "Stitched Live tracking has no identified smoothed boxes: enabled={}, smoothing={}, candidates={}, qualifying={}",
                                tracking.enabled, tracking.smoothboxes, image.decisions.len(),
                                image.decisions.iter().filter(|d| d.display && d.adjusted >= 0.25).count()
                            ));
                            return Task::none();
                        }
                        if check == Check::Upscale {
                            let Some(_) = model
                                .upscale_snapshot
                                .as_ref()
                                .filter(|s| s.ready && !s.busy)
                            else {
                                return Task::none();
                            };
                            if content.frame().source.kind != PresentationSourceKind::Upscale {
                                return Task::none();
                            }
                            let Some(derived) = surface::metadata::offered_for::<
                                UpscaleImageMetadata,
                            >(content.frame()) else {
                                return Task::none();
                            };
                            if Some(&derived.input) != self.live_frame.as_ref()
                                || derived.input != image.frame
                                || derived.frame != *content.frame()
                                || model.requested_upscale.as_ref().is_none_or(|request| {
                                    request.source != image.frame
                                        || request.kernel != UpscaleKernel::Default
                                        || request.document != image.document
                                })
                            {
                                driver.fail("Upscale changed the selected screen input");
                                return Task::none();
                            }
                            self.derived = Some(derived.frame.clone());
                        } else if check != Check::MaskOff {
                            self.live_frame = Some(image.frame.clone());
                        }
                    } else {
                        if region(&capture.sampled) != [0, 0, self.extent[0], self.extent[1]] {
                            driver.fail("Picker preview omits monitor pixels");
                            return Task::none();
                        }
                        let default = region(
                            state
                                .capture
                                .defaultregions
                                .first()
                                .unwrap_or(&state.capture.defaultcrop),
                        );
                        if matches!(check, Check::Initial | Check::Resized | Check::Restarted) {
                            let [w, h] = self.extent;
                            let width = w.min(640).min(state.capture.maximumcrop.width);
                            let height = h.min(640).min(state.capture.maximumcrop.height);
                            if !full
                                && !refused
                                && (default != [(w - width) / 2, (h - height) / 2, width, height]
                                    || (!host && [width, height] != [640, 640]))
                            {
                                driver.fail("Initial monitor crop is not the centered default");
                                return Task::none();
                            }
                            if full || refused {
                                let regions = &state.capture.regions;
                                if state.capture.fullsource
                                    || regions.len() != 3
                                    || regions.iter().any(|r| r.width != 256 || r.height != 256)
                                    || regions[0].x != (w - 256) / 2
                                    || regions[0].y + 100 != (h - 256) / 2
                                    || regions[1].x + 288 != regions[0].x
                                    || regions[2].x != regions[0].x + 288
                                    || regions[1].y != (h - 256) / 2 + 205
                                    || regions[2].y != (h - 256) / 2 + 205
                                {
                                    driver.fail("Explicit Live regions changed during admission");
                                    return Task::none();
                                }
                            }
                            self.expected = region(
                                state
                                    .capture
                                    .regions
                                    .first()
                                    .unwrap_or(&state.capture.committed),
                            )
                            .map(|v| v as f32);
                        }
                        let expected = if matches!(check, Check::Reset | Check::ChangedDraft) {
                            default.map(|v| v as f32)
                        } else {
                            self.expected
                        };
                        let scale = [
                            self.extent[0] as f32 / self.image.width,
                            self.extent[1] as f32 / self.image.height,
                        ];
                        let actual = [
                            (self.rect.x - self.image.x) * scale[0],
                            (self.rect.y - self.image.y) * scale[1],
                            self.rect.width * scale[0],
                            self.rect.height * scale[1],
                        ]
                        .map(f32::round);
                        if actual.iter().zip(expected).any(|(a, b)| {
                            (*a - b).abs()
                                > if matches!(check, Check::Moved | Check::Edge | Check::Corner) {
                                    3.0
                                } else {
                                    0.0
                                }
                        }) {
                            return next(driver, Stage::Reveal(check));
                        }
                        if check != Check::ChangedDraft {
                            self.expected = actual;
                        }
                    }
                    (
                        image.frame.revision,
                        content.frame().revision,
                        image.analyzed,
                    )
                };
                if product != draw.content_sequence {
                    return Task::none();
                }
                let monitor = if check.preview() {
                    [0, 0, self.extent[0], self.extent[1]]
                } else {
                    self.sampled
                };
                let mut facts = vec![
                    analyzed as u8 as f64,
                    self.extent[0] as f64,
                    self.extent[1] as f64,
                    monitor[0] as f64,
                    monitor[1] as f64,
                    monitor[2] as f64,
                    monitor[3] as f64,
                    receipt.scale as f64,
                    check.preview() as u8 as f64,
                    receipt.bounds.width as f64,
                    receipt.bounds.height as f64,
                    if full { 8.0 } else { 0.0 },
                ];
                if check.preview() {
                    for area in live.unwrap().capture.regions.iter().skip(1) {
                        facts.extend(region(area).map(f64::from));
                    }
                } else {
                    facts.extend(applied_crops);
                }
                let rect = surface::physical_bounds(self.rect, receipt.scale);
                let image = receipt.image;
                let measured = if check.preview() {
                    image
                } else {
                    receipt.bounds
                };
                if bounds(surface::physical_bounds(self.image, receipt.scale))
                    .into_iter()
                    .zip(bounds(measured))
                    .any(|(a, b)| (a - b).abs() > 2.0)
                {
                    crate::integration_control::reporting::emit(|sink| {
                        sink.record(
                            "integration.screen_layout_wait",
                            id,
                            &format!(
                                "{check:?}: located={:?}; drawn={measured:?}; scale={}",
                                self.image, receipt.scale
                            ),
                            bounds(measured).map(f64::from),
                        );
                    });
                    // A disclosure can finish after the original location.
                    // Remeasure through the asynchronous reveal before sampling.
                    return next(driver, Stage::Reveal(check));
                }
                driver.phase = phase(Stage::Pending(check));
                #[cfg(target_arch = "wasm32")]
                {
                    let Some(mut output) = probe::scenario_output() else {
                        driver.fail("Screen observer unavailable");
                        return Task::none();
                    };
                    output.probe = None;
                    let key = receipt.draw_key();
                    let fields = format!(
                        "{{\"session\":{},\"model_generation\":{},\"input\":{input},\"product\":{product},\"presentation\":{},\"coordinates\":{},\"graphics\":{{{}}}}}",
                        self.session,
                        self.sampling_generation,
                        draw.presentation_revision,
                        self.coordinates,
                        receipt.graphics_fields()
                    );
                    output.receipt = Some(receipt);
                    let callback = crate::integration_control::pixel_checks::pixel_result_callback(
                        move |result| {
                            output.send(crate::integration_control::Message::ScreenPixels(
                                check, result,
                            ))
                        },
                    );
                    let physical = crate::integration_control::capture_probe_js(id);
                    crate::integration_control::screen_pixels_js(
                        &physical,
                        &key,
                        &format!("{check:?}"),
                        &fields,
                        &facts,
                        &bounds(image),
                        &bounds(rect),
                        self.box_bounds.as_flattened(),
                        &self.skeleton_bounds,
                        host,
                        &callback,
                    );
                }
                #[cfg(not(target_arch = "wasm32"))]
                let _ = (input, facts, rect);
                Task::none()
            }
            Stage::CropWheel(_) if widgets.begin_location() => {
                let generation = driver.generation;
                widget_ops::after_presentation(())
                    .then(move |()| widget_ops::locate(RECT.into(), generation))
            }
            Stage::DraftStart if model.live_preview_matches() => {
                let capture = &live.unwrap().capture;
                if capture.regions.len() != 3 || capture.identity.session != self.session {
                    driver.fail("Packaged crop strip requires the current three-crop capture");
                    return Task::none();
                }
                self.original_crop = Some(capture.clone());
                self.after_measurement = Some(Stage::DraftApplied);
                next(driver, Stage::AwaitFixture(1))
            }
            Stage::DraftApplied if model.live_undo_available() => {
                let original = self.original_crop.as_ref().unwrap();
                let capture = &live.unwrap().capture;
                if capture.mode != LiveCaptureMode::Processing
                    || capture.identity != original.identity
                    || capture.regions.as_slice() != std::slice::from_ref(&original.defaultcrop)
                    || capture.committed != original.defaultcrop
                    || capture.previouscrop.as_ref() != Some(&original.committed)
                    || capture.previousregions != original.regions
                {
                    driver.fail(
                        "Native Apply did not confirm the single selected crop and its undo layout",
                    );
                    return Task::none();
                }
                control(widgets, driver, "live.crop.undo")
            }
            Stage::DraftRestored if model.live_crop_available(LiveCaptureMode::Processing) => {
                let original = self.original_crop.as_ref().unwrap();
                let capture = &live.unwrap().capture;
                if capture.previouscrop.is_some() {
                    return Task::none();
                }
                if capture.identity != original.identity
                    || capture.regions != original.regions
                    || capture.committed != original.committed
                {
                    driver.fail("Native Undo did not restore the original ordered screen regions");
                    return Task::none();
                }
                control(widgets, driver, "live.crop.begin")
            }
            Stage::DraftReopened if model.live_preview_matches() => {
                let original = self.original_crop.take().unwrap();
                let capture = &live.unwrap().capture;
                if capture.mode != LiveCaptureMode::Editing
                    || capture.identity != original.identity
                    || capture.regions != original.regions
                    || capture.committed != original.committed
                {
                    driver.fail("Reopened screen draft lost its native restored layout");
                    return Task::none();
                }
                next(driver, Stage::CropMenu(Check::Center))
            }
            Stage::Begin(_) if model.live_crop_available(LiveCaptureMode::Processing) => {
                control(widgets, driver, "live.crop.begin")
            }
            Stage::Drag(check) => control(
                widgets,
                driver,
                match check {
                    Check::Edge => "live.crop.handle.e",
                    Check::Corner => "live.crop.handle.se",
                    _ => RECT,
                },
            ),
            Stage::Field(check) => control(
                widgets,
                driver,
                if check == Check::Width {
                    "live.crop.width"
                } else {
                    "live.crop.height"
                },
            ),
            Stage::Reset(_) => control(widgets, driver, "live.crop.reset"),
            Stage::Center => control(widgets, driver, "live.crop.center"),
            Stage::Undo if model.live_undo_available() => {
                let capture = &live.unwrap().capture;
                self.expected = region(
                    capture
                        .previousregions
                        .first()
                        .unwrap_or(capture.previouscrop.as_ref().unwrap()),
                )
                .map(|v| v as f32);
                control(widgets, driver, "live.crop.undo")
            }
            Stage::Apply if model.live_crop_available(LiveCaptureMode::Editing) => {
                control(widgets, driver, "live.crop.apply")
            }
            Stage::CropMenu(_) if model.live_cancel_available() => {
                control(widgets, driver, "live.crop.select")
            }
            Stage::Cancel(_) if model.live_cancel_available() => {
                control(widgets, driver, "live.crop.cancel")
            }
            Stage::Leave if model.live_preview_matches() => {
                control(widgets, driver, nav(FeatureId::Predict))
            }
            Stage::RetainedRedraw | Stage::RestoreCompact => {
                control(widgets, driver, "live.ttd.compact")
            }
            Stage::Stop if model.live_stop_available() => {
                control(widgets, driver, primary(FeatureId::Live))
            }
            Stage::Stopped
                if live.is_some_and(|s| !s.running && !s.cancellationrequested)
                    && !model.has_pending(ApplicationIntentEndpoint::LiveStop)
                    && !model.has_pending(ApplicationIntentEndpoint::LiveStart) =>
            {
                #[cfg(target_arch = "wasm32")]
                crate::integration_control::completed_ids_js(
                    "integration.workflow.completed",
                    "",
                    "screen-stopped",
                    self.session,
                    self.coordinates,
                    0,
                    0,
                );
                if masks {
                    next(driver, Stage::LoadProfile)
                } else if refused && !self.restarted {
                    if !settled || model.native_settings_unsettled() {
                        return Task::none();
                    }
                    if settings
                        .draft
                        .as_ref()
                        .is_none_or(|s| s.workflows.live.captureregions != self.saved_regions)
                    {
                        driver.fail(
                            "Corrected signed crop order was not persisted before profile save",
                        );
                        return Task::none();
                    }
                    self.after_measurement = Some(Stage::ProfileSaved);
                    next(driver, Stage::AwaitFixture(3))
                } else if full && !self.restarted {
                    self.restarted = true;
                    self.session = 0;
                    next(driver, Stage::Start)
                } else if full {
                    next(driver, Stage::RetainedRedraw)
                } else {
                    driver.advance_to(Phase::Complete)
                }
            }
            Stage::LoadProfile if settled && !model.native_settings_unsettled() => {
                control(widgets, driver, "live.profile.load")
            }
            Stage::ProfileSaved
                if refused
                    && settled
                    && !model.native_settings_unsettled()
                    && model.settings_snapshot.as_ref().is_some_and(|s| {
                        s.liveprofiles.iter().any(|p| p.name == "Signed crops")
                    }) =>
            {
                control(widgets, driver, "live.profile.load")
            }
            Stage::ProfileLoaded if refused && settled && !model.native_settings_unsettled() => {
                let Some(restored) = settings.draft.as_ref().map(|s| &s.workflows.live) else {
                    return Task::none();
                };
                if !restored.reusespatialbindings {
                    return Task::none();
                }
                if restored.captureregions != self.saved_regions {
                    driver
                        .fail("Profile reload changed corrected signed offsets, extents or order");
                    return Task::none();
                }
                self.restarted = true;
                self.session = 0;
                next(driver, Stage::Start)
            }
            Stage::ProfileLoaded
                if settled
                    && !model.native_settings_unsettled()
                    && settings.draft.as_ref().is_some_and(|state| {
                        !state.workflows.live.policy.layers.is_empty()
                            && state.workflows.live.reusespatialbindings
                    }) =>
            {
                let restored = &settings.draft.as_ref().unwrap().workflows.live;
                if !matches!(restored.captureregions.as_slice(), [crop]
                    if (crop.x, crop.y) == (0, 0)
                        && [crop.extent.width, crop.extent.height] == [self.sampled[2], self.sampled[3]])
                {
                    driver.fail("Live profile reload changed the saved centered screen crop");
                    return Task::none();
                }
                self.profile_layer = restored.policy.layers[0].id.value;
                control(widgets, driver, "live.panel.Assist")
            }
            Stage::ProfileLayer | Stage::ProfileReopen => control(
                widgets,
                driver,
                format!("live.assist.layer.{}", self.profile_layer),
            ),
            Stage::ProfileClose => control(widgets, driver, "live.assist.close"),
            Stage::ProfileGrid | Stage::ProfileDetails => {
                if !widgets.begin_location() {
                    return Task::none();
                }
                let id = if stage == Stage::ProfileGrid {
                    "live.assist.layers".into()
                } else {
                    format!("live.assist.layer.{}.editor", self.profile_layer)
                };
                widget_ops::reveal_control(
                    id,
                    driver.generation,
                    widget_ops::AnnotationReveal::Geometry,
                )
            }
            Stage::ProfileEditor => control(
                widgets,
                driver,
                format!("live.assist.layer.{}.name", self.profile_layer),
            ),
            Stage::Receiver(check) if active == FeatureId::Live => {
                if check == Check::Upscale {
                    if model.viewer_base_source().as_ref().map(|(f, _)| f)
                        != self.live_frame.as_ref()
                    {
                        return Task::none();
                    }
                    control(widgets, driver, "live.upscale.basic")
                } else {
                    let Some(request) = model.viewer_annotation_request(FeatureId::Live) else {
                        return Task::none();
                    };
                    if Some(&request.source)
                        != if check == Check::RawAnnotation {
                            self.live_frame.as_ref()
                        } else {
                            self.derived.as_ref()
                        }
                    {
                        return Task::none();
                    }
                    self.expected_open = Some(request);
                    self.annotation_open = None;
                    control(widgets, driver, "live.annotate")
                }
            }
            _ => Task::none(),
        }
    }

    pub(super) fn located(
        &mut self,
        driver: &mut Driver,
        stage: Stage,
        _id: &str,
        bounds: Rectangle,
    ) {
        #[cfg(target_arch = "wasm32")]
        if let Stage::TimingCard(detailed) = stage {
            if _id != "live.ttd.details" || (bounds.width > 0.0 && bounds.height > 0.0) != detailed
            {
                driver.fail("Freshly mounted Live timing card did not restore its saved mode");
            } else {
                driver.phase = phase(Stage::TimingPreferences(if detailed { 5 } else { 2 }));
            }
            return;
        }
        if bounds.width <= 0.0 || bounds.height <= 0.0 {
            return;
        }
        let mut input = surface::physical_bounds(bounds, driver.input_scale);
        let mut click = true;
        let next = match stage {
            Stage::Page if driver.viewer_scenario == "live-screen" => Stage::TimingPreferences(0),
            Stage::TimingPreferences(step) => {
                input.width = input.width.min(input.height);
                Stage::TimingPreferences(step + 1)
            }
            Stage::Page if driver.viewer_scenario == "live-screen-host" => Stage::OpenPresets,
            Stage::OpenPresets => Stage::Preset,
            Stage::Page
                if matches!(
                    driver.viewer_scenario.as_str(),
                    "live-screen" | "live-screen-masks" | "live-screen-dma"
                ) =>
            {
                Stage::CustomArtifact
            }
            Stage::CustomArtifact => Stage::PickArtifact,
            Stage::PickArtifact => Stage::ConfirmArtifact,
            Stage::ConfirmArtifact => Stage::ArtifactSelected,
            Stage::Tracking | Stage::Smoothing => {
                input.width = input.width.min(input.height);
                if stage == Stage::Tracking {
                    Stage::Smoothing
                } else {
                    Stage::Enable
                }
            }
            Stage::ToggleMasks(enabled) => {
                input.width = input.width.min(input.height);
                if enabled {
                    Stage::Engine(Check::TensorRt)
                } else if driver.viewer_scenario == "live-screen-masks" {
                    Stage::Reveal(Check::MaskOff)
                } else {
                    Stage::Engine(Check::Onnx)
                }
            }
            Stage::Preset => Stage::Enable,
            Stage::Rate(true) => Stage::Engine(Check::Onnx),
            Stage::Rate(false) => Stage::Engine(Check::TensorRt),
            Stage::Engine(check) => Stage::Reveal(check),
            Stage::Page => Stage::Start,
            Stage::Enable => {
                input.width = input.width.min(input.height);
                if driver.viewer_scenario == "live-screen-dma" {
                    Stage::Reveal(Check::Native)
                } else {
                    Stage::Start
                }
            }
            Stage::Start => Stage::Initial,
            Stage::SignedEditing => Stage::SignedCancelDraft,
            Stage::Initial => Stage::FullApplied,
            Stage::FullApplied => Stage::FullReopened,
            Stage::FullReopened => Stage::SeedDraft,
            Stage::SeedDraft => Stage::SeedApplied,
            Stage::SeedApplied => Stage::Reveal(Check::Initial),
            Stage::Reveal(check) => {
                self.retries = self.retries.saturating_add(1);
                if self.retries > 48 {
                    driver.fail("Screen canvas geometry did not settle after input");
                    return;
                }
                click = false;
                self.image = bounds;
                if check.preview() {
                    Stage::Measure(check)
                } else {
                    Stage::Settle(check)
                }
            }
            Stage::Measure(check) => {
                click = false;
                self.rect = bounds;
                if check == Check::Initial && driver.viewer_scenario == "live-screen" {
                    self.after_measurement = Some(Stage::CropWheel(0));
                    Stage::AwaitFixture(0)
                } else {
                    Stage::Settle(check)
                }
            }
            Stage::CropWheel(step) => {
                click = false;
                if bounds != self.rect {
                    driver.fail("Wheel moved the fitted screen crop");
                    return;
                }
                if step == 2 {
                    Stage::Settle(Check::Initial)
                } else {
                    #[cfg(target_arch = "wasm32")]
                    if crate::integration_control::wheel_js(
                        input.center_x().into(),
                        input.center_y().into(),
                        -96.0,
                        step == 1,
                        true,
                    ) != 1
                    {
                        driver.fail("Cannot deliver wheel over fitted screen crop");
                        return;
                    }
                    Stage::CropWheel(step + 1)
                }
            }
            Stage::Drag(check) => {
                click = false;
                let (dx, dy) = match check {
                    Check::Moved => (64, 32),
                    Check::Edge => (-96, 0),
                    Check::Corner => (-64, -80),
                    _ => unreachable!(),
                };
                let sx = self.image.width / self.extent[0] as f32;
                let sy = self.image.height / self.extent[1] as f32;
                let delta = [
                    dx as f32 * sx * driver.input_scale,
                    dy as f32 * sy * driver.input_scale,
                ];
                #[cfg(target_arch = "wasm32")]
                if crate::integration_control::annotation_pointer_js(
                    input.center_x() as f64,
                    input.center_y() as f64,
                    1.0,
                    1.0,
                    0.0,
                    0.0,
                    delta[0] as f64,
                    delta[1] as f64,
                    false,
                    4,
                ) != 1
                {
                    driver.fail("Screen crop pointer dispatch failed");
                    return;
                }
                #[cfg(not(target_arch = "wasm32"))]
                let _ = delta;
                let offset = if check == Check::Moved { 0 } else { 2 };
                self.expected[offset] += dx as f32;
                self.expected[offset + 1] += dy as f32;
                Stage::Reveal(check)
            }
            Stage::Field(check) => {
                click = false;
                let (axis, value) = if check == Check::Width {
                    (2, 320)
                } else {
                    (3, 256)
                };
                #[cfg(target_arch = "wasm32")]
                {
                    if !widget_ops::replace_number_input_then(
                        input,
                        &value.to_string(),
                        self.expected[axis].round().to_string().len(),
                        move |delivered| {
                            crate::integration_control::Message::ScreenInputDelivered(
                                check, delivered,
                            )
                        },
                    ) {
                        driver.fail("Screen crop keyboard dispatch failed");
                        return;
                    }
                }
                self.expected[axis] = value as f32;
                Stage::FieldPending(check)
            }
            Stage::DraftApplied => Stage::DraftRestored,
            Stage::DraftRestored => Stage::DraftReopened,
            Stage::CropMenu(check) => Stage::Cancel(check),
            Stage::Reset(check)
            | Stage::Begin(check)
            | Stage::Cancel(check)
            | Stage::Receiver(check) => Stage::Reveal(check),
            Stage::Center => {
                self.expected[0] = ((self.extent[0] - self.expected[2] as u32) / 2) as f32;
                self.expected[1] = ((self.extent[1] - self.expected[3] as u32) / 2) as f32;
                Stage::Reveal(Check::Centered)
            }
            Stage::Undo => Stage::Reveal(Check::Undone),
            Stage::Apply => Stage::Reveal(if self.restarted {
                Check::RestartedApplied
            } else {
                Check::Applied
            }),
            Stage::Leave => Stage::Return,
            Stage::Return => Stage::Reveal(Check::Navigated),
            Stage::AfterRaw => Stage::Receiver(Check::Upscale),
            Stage::RetainedRedraw => {
                #[cfg(target_arch = "wasm32")]
                {
                    let Some(mut output) = probe::scenario_output() else {
                        driver.fail("Stopped Live observer unavailable");
                        return;
                    };
                    output.receipt = None;
                    let callback =
                        wasm_bindgen::closure::Closure::once_into_js(move |outcome: String| {
                            output.send(crate::integration_control::Message::ScreenSettled(
                                Check::Retained,
                                outcome == "observed",
                            ));
                        });
                    settle_retained_workspace(self.session, &callback);
                }
                Stage::RetainedQuiet
            }
            Stage::RestoreCompact => Stage::Reveal(Check::Retained),
            Stage::Stop => Stage::Stopped,
            Stage::LoadProfile | Stage::ProfileSaved => Stage::ProfileLoaded,
            Stage::ProfileLoaded => Stage::ProfileLayer,
            Stage::ProfileLayer => Stage::ProfileClose,
            Stage::ProfileClose => Stage::ProfileReopen,
            Stage::ProfileReopen => Stage::ProfileGrid,
            Stage::ProfileGrid => {
                self.profile_grid = bounds;
                click = false;
                Stage::ProfileDetails
            }
            Stage::ProfileDetails => {
                if (bounds.x - self.profile_grid.x).abs() > 1.0
                    || (bounds.width - self.profile_grid.width).abs() > 1.0
                {
                    driver.fail("Assist editor does not span the layer grid");
                    return;
                }
                click = false;
                Stage::ProfileEditor
            }
            Stage::ProfileEditor => {
                driver.phase = Phase::Complete;
                return;
            }
            _ => return,
        };
        driver.phase = phase(next);
        if click && !widget_ops::click(input) {
            driver.fail("Screen workflow control click failed");
        }
    }

    #[cfg(any(target_arch = "wasm32", test))]
    pub(in crate::integration_control) fn input_delivered(
        &mut self,
        driver: &mut Driver,
        check: Check,
        delivered: bool,
    ) {
        if driver.phase != phase(Stage::FieldPending(check)) {
            return;
        }
        if delivered {
            driver.phase = phase(Stage::Reveal(check));
        } else {
            driver.fail("Screen crop keyboard delivery failed");
        }
    }

    #[cfg(any(target_arch = "wasm32", test))]
    pub(in crate::integration_control) fn settled(
        &mut self,
        driver: &mut Driver,
        check: Check,
        settled: bool,
    ) {
        if check == Check::Retained && driver.phase == phase(Stage::RetainedQuiet) {
            if settled {
                driver.phase = phase(Stage::RestoreCompact);
            } else {
                driver.fail("Stopped Live must receive a matching physical presentation, then stop submitting frames after a user redraw");
            }
            return;
        }
        if driver.phase != phase(Stage::Settling(check)) {
            return;
        }
        if settled {
            driver.phase = phase(Stage::Sample(check));
        } else {
            driver.fail("Screen presentation callback was invalidated");
        }
    }

    pub(in crate::integration_control) fn pixels(
        &mut self,
        driver: &mut Driver,
        check: Check,
        outcome: ProbeOutcome,
    ) {
        if driver.phase != phase(Stage::Pending(check)) {
            return;
        }
        if outcome == ProbeOutcome::Invalidated {
            driver.phase = phase(Stage::Reveal(check));
            return;
        }
        if !matches!(outcome, ProbeOutcome::Observed(n,m) if n > 0 && m == n) {
            driver.fail("Screen pixel probe failed");
            return;
        }
        self.retries = 0;
        if check.engine().is_some() {
            self.generation = self.sampling_generation;
        }
        let full = driver.viewer_scenario == "live-screen";
        let refused = driver.viewer_scenario == "live-screen-refused";
        if refused && check == Check::Reopened {
            self.after_measurement = Some(Stage::SignedChanged);
            driver.phase = phase(Stage::AwaitFixture(1));
            return;
        }
        if driver.viewer_scenario == "live-screen-dma" {
            let measurement = match check {
                Check::Initial => Some((0, Stage::CropMenu(Check::Center))),
                Check::Center => Some((1, Stage::Begin(Check::Reopened))),
                Check::Native => Some((2, Stage::Engine(Check::Onnx))),
                Check::Onnx => Some((3, Stage::Engine(Check::TensorRt))),
                Check::TensorRt => Some((4, Stage::Stop)),
                _ => None,
            };
            if let Some((index, after)) = measurement {
                self.after_measurement = Some(after);
                driver.phase = phase(Stage::AwaitFixture(index));
                return;
            }
        }
        if check == Check::MaskOff && driver.viewer_scenario == "live-screen-masks" {
            // Applied and MaskOff sampled one stationary source publication.
            // Hold-next needs another capture from this same monitor.
            driver.phase = phase(Stage::AwaitFixture(0));
            return;
        }
        driver.phase = phase(match check {
            Check::Initial if full => Stage::Reveal(Check::Refreshed),
            Check::Refreshed if full => Stage::DraftStart,
            Check::Initial | Check::Refreshed => Stage::CropMenu(Check::Center),
            Check::Center => Stage::Begin(Check::Reopened),
            Check::Reopened if !full => Stage::Apply,
            Check::Reopened => Stage::Drag(Check::Moved),
            Check::Moved if self.reset_done => Stage::Field(Check::Width),
            Check::Moved => Stage::Drag(Check::Edge),
            Check::Edge => Stage::Drag(Check::Corner),
            Check::Corner => Stage::Center,
            Check::Centered => Stage::Field(Check::Width),
            Check::Reset => {
                self.reset_done = true;
                Stage::Drag(Check::Moved)
            }
            Check::Width => Stage::Field(Check::Typed),
            Check::Typed if !self.reset_done => Stage::Reset(Check::Reset),
            Check::Typed => Stage::Apply,
            Check::Applied if driver.viewer_scenario == "live-screen-masks" => {
                Stage::ToggleMasks(false)
            }
            Check::MaskOff => Stage::Stop,
            Check::Applied if full || refused => Stage::Undo,
            Check::Undone if refused => Stage::SignedEditing,
            Check::Undone => Stage::Engine(Check::Native),
            Check::Applied if driver.viewer_scenario == "live-screen-host" => {
                Stage::Engine(Check::Native)
            }
            Check::Native if full => Stage::Rate(true),
            Check::Native => Stage::ToggleMasks(false),
            Check::Onnx if full => Stage::Rate(false),
            Check::Onnx => Stage::ToggleMasks(true),
            Check::TensorRt if full => Stage::Begin(Check::EditingApplied),
            Check::TensorRt => Stage::Stop,
            Check::Applied if driver.viewer_scenario == "live-screen-dma" => Stage::Enable,
            Check::Applied if !full => Stage::Stop,
            Check::Applied => Stage::Begin(Check::EditingApplied),
            Check::EditingApplied => Stage::AwaitFixture(2),
            Check::Resized => Stage::Reset(Check::ChangedDraft),
            Check::ChangedDraft => Stage::CropMenu(Check::Cancelled),
            Check::Cancelled if refused => Stage::Stop,
            Check::Cancelled => Stage::Begin(Check::Leaving),
            Check::Leaving => Stage::Leave,
            Check::Navigated => Stage::Stop,
            Check::Restarted if refused => Stage::Apply,
            Check::Restarted => Stage::Reveal(Check::RestartedRefreshed),
            Check::RestartedRefreshed => Stage::Apply,
            Check::RestartedApplied => Stage::Stop,
            Check::Retained => Stage::Receiver(Check::RawAnnotation),
            Check::RawAnnotation => Stage::AfterRaw,
            Check::Upscale => Stage::Receiver(Check::DerivedAnnotation),
            Check::DerivedAnnotation => {
                driver.phase = Phase::Complete;
                return;
            }
        });
    }
}

#[cfg(test)]
#[test]
fn engine_samples_require_the_completed_image_from_the_admitted_activation() {
    use crate::view_model::test_support::{bootstrapped, live_image, screen_editing};
    let mut draft = bootstrapped().settings_snapshot.unwrap().settingsstate;
    draft.workflows.live.enablemodel = true;
    let mut snapshot = screen_editing();
    snapshot.modelphase = LiveModelPhase::Ready;
    let mut image = live_image(&snapshot, 24, false);
    image.analyzed = true;
    for check in [Check::Native, Check::Onnx, Check::TensorRt] {
        let engine = check.engine().unwrap();
        draft.workflows.live.engine = engine;
        snapshot.admittedmodel = Some(LiveReadyModel {
            dispatch: None,
            deployment: None,
            model: LiveModelSelection {
                deployment: None,
                selection: project_model_settings(&draft, FeatureId::Live).unwrap(),
                engine,
            },
            task: ModelTask::Segmentation,
            generation: 8,
            hasmasks: true,
            haskeypoints: false,
        });
        let ready = crate::view::live::ready_model(&snapshot, &draft).unwrap();
        image.modelgeneration = 7;
        assert!(!check.admits_image(ready, &image));
        image.modelgeneration = 8;
        assert!(check.admits_image(ready, &image));
        let other = if check == Check::Native {
            Check::Onnx
        } else {
            Check::Native
        };
        assert!(!other.admits_image(ready, &image));
    }
}
