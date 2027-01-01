//! Real model workflows driven through the packaged Iced interface.
pub(super) mod chart_grid;
use chart_grid::Selection as ChartSelection;
pub(super) mod keypoints;
pub(super) mod live_review;
pub(super) mod live_screen;
mod progress;
pub(super) mod scratch;
use super::annotation_checks::annotation_layout_scale;
use crate::generated::{
    ComputeOperationOutcome, FeatureId, INTEGRATION_FIRST_KEYPOINT_ARTIFACT,
    IntegrationScreenScenario, SourceKind, ValidationImageMetadata,
};
use crate::integration_control::pixel_checks::ProbeOutcome;
#[cfg(target_arch = "wasm32")]
use crate::integration_control::pixel_checks::pixel_result_callback;
use crate::integration_control::widget_ops::click;
use crate::integration_control::widget_ops::{AnnotationReveal, locate, reveal_control};
#[cfg(target_arch = "wasm32")]
use crate::integration_control::workflow_pixels_js;
use crate::integration_control::{Driver, Phase, reporting, widget_ops};
#[cfg(target_arch = "wasm32")]
use crate::integration_control::{Message, probe::scenario_output};
use crate::message::Message as RootMessage;
use crate::view::metrics::Chart;
use crate::view::train::progress::BAR_ID;
use crate::view::{aspect_ratio, settings, workflow};
use crate::view_model::ApplicationModel;
use iced::{Rectangle, Task};

/// Choose the canvas content and evidence expected at a workflow checkpoint.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Picture {
    /// Verify pose predictions in the shared image workspace.
    Keypoints,
    /// Sample the visible bar during training or a retained progress exercise.
    Progress,
    /// Inspect training curves after switching sources or reconnecting.
    Sources,
    /// Confirm rendered metrics after a successful training run.
    Train,
    /// Require visible curves for an expanded performance metric.
    Performance,
    /// Sample each cell of the validation preview atlas.
    Validation,
    /// Check prediction visibility as the display confidence threshold changes.
    Confidence,
    /// Verify a ready Explore tile after leaving validation.
    Gallery,
    /// Inspect the selected validation image across display and overlay changes.
    Detail,
    /// Check predictions retained from compiled dataset input.
    Compiled,
    /// Confirm output remains visible for a single image.
    Image,
    /// Observe the last successful video prediction before restarting.
    Video,
    /// Verify the retained preview after cancelling restarted video prediction.
    Stop,
    /// Check training metrics with dark mode enabled.
    Theme,
    /// Inspect training metrics at the minimum-width layout.
    Narrow,
}
impl Picture {
    /// Provide the browser evidence label for this kind of canvas content.
    fn name(self) -> &'static str {
        match self {
            Self::Keypoints => "keypoints",
            Self::Progress => "progress",
            Self::Sources => "training-sources",
            Self::Train => "train",
            Self::Performance => "performance",
            Self::Validation => "validation",
            Self::Confidence => "confidence",
            Self::Gallery => "validate-to-explore",
            Self::Detail => "detail",
            Self::Compiled => "compiled",
            Self::Image => "image",
            Self::Video => "video",
            Self::Stop => "stop",
            Self::Theme => "theme",
            Self::Narrow => "narrow",
        }
    }
    /// Identify checks that require a visible training metrics plot.
    fn chart(self) -> bool {
        matches!(
            self,
            Self::Train | Self::Performance | Self::Sources | Self::Theme | Self::Narrow
        )
    }
    /// Choose the widget to measure before sampling the requested content.
    fn control(self, _index: u8) -> String {
        match self {
            Self::Progress => BAR_ID.into(),
            Self::Train | Self::Performance | Self::Sources | Self::Theme | Self::Narrow => {
                "train.metrics.plot".into()
            }
            Self::Validation | Self::Confidence => crate::view::validate::samples::ATLAS_ID.into(),
            Self::Detail => "validate.detail.image".into(),
            Self::Gallery => crate::view::explore::GALLERY_WORKSPACE_ID.into(),
            _ => "workflow.visual.workspace".into(),
        }
    }
}

/// Identify a transition across which chart ranges and legend state must survive.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum Retention {
    /// Inspect the loss chart after expansion.
    Expanded,
    /// Check the restored dashboard after leaving the enlarged chart.
    Back,
    /// Verify the hidden chart retains state while its widget is absent.
    Hidden,
    /// Check the same chart state after making it visible again.
    Revealed,
    /// Verify chart state on return from another workflow.
    Navigation,
}
impl Retention {
    /// Label the transition in chart retention diagnostics.
    fn name(self) -> &'static str {
        match self {
            Self::Expanded => "expanded",
            Self::Back => "back",
            Self::Hidden => "hidden",
            Self::Revealed => "revealed",
            Self::Navigation => "navigation",
        }
    }
}

/// Drive a single workflow action or wait for its corresponding rendered or native evidence.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum Step {
    /// Delegate pose training, inference and artifact checks to the keypoint exercise.
    Keypoints(
        /// Current stage of the model and keypoint interaction sequence.
        keypoints::Stage,
    ),
    /// Drive capture, crop and retained screen verification.
    Screen(
        /// Active step in the live desktop capture scenario.
        live_screen::Stage,
    ),
    /// Exercise the live review queue and its writer.
    Review(
        /// Current review interaction or awaited writer condition.
        live_review::Stage,
    ),
    /// Exercise training from scratch and resume from saved checkpoints after source removal.
    Scratch(
        /// Pending preparation, training, checkpoint, continuation or control appearance check.
        scratch::Stage,
    ),
    /// Toggle a device to converge on the requested single GPU.
    GpuSelect(
        /// Workflow whose device controls are being edited.
        FeatureId,
        /// CUDA ordinal to add or remove from the selected devices.
        i32,
    ),
    /// Wait for native settings and reconcile the selected GPU set.
    GpuReady(
        /// Workflow that must retain exactly the target device.
        FeatureId,
    ),
    /// Activate a native compute precision choice for the selected workflow.
    PrecisionSelect(
        /// Feature exposing the precision controls under test.
        FeatureId,
        /// Index into float32, float16, bfloat16 and original precision in that order.
        u8,
    ),
    /// Confirm each requested precision in settled settings before continuing.
    PrecisionReady(
        /// Workflow whose precision must agree with the current selection.
        FeatureId,
        /// Position in the precision exercise including the final restoration.
        u8,
    ),
    /// Navigate to training before exercising its setup and start action.
    Train,
    /// Wait for a runnable training draft and activate its primary action.
    StartTrain,
    /// Attach the training metrics fixture and expose its source selector.
    TrainingFixtureSelector,
    /// Wait for the browser to present the opened source selector.
    TrainingFixtureSelectorPending,
    /// Prepare a live or saved metrics source and issue any required pointer selection.
    TrainingFixture(
        /// Source scenario index covering selection, pagination and reconnects.
        u8,
    ),
    /// Wait for the requested metric source input to reach the rendered dashboard.
    TrainingFixturePending(
        /// Fixture index associated with the outstanding source click.
        u8,
    ),
    /// Rebase metrics and verify retained identity before sampling the source plot.
    TrainingFixtureReady(
        /// Source stage whose expected run facts must survive repeated rebasing.
        u8,
    ),
    /// Capture active primary action and live progress evidence while training advances.
    Training,
    /// Require the training canvas to settle at 1234 by 1000 CSS pixels before sampling.
    TrainingResize,
    /// Require successful recovery and newer progress after the training memory exercise.
    TrainingRecovery,
    /// Remember the current training sequence before navigating to validation.
    LeaveTrain,
    /// Wait for training to advance while the validation page is active.
    HiddenTrain,
    /// Return to training to inspect retained progress.
    ReturnTrain,
    /// Require scheduled validation progress and successful training before checking charts.
    Trained,
    /// Confirm training has no mounted image workspace.
    NoImageWorkspace,
    /// Require the training workspace aspect selector to be visible.
    TrainAspect,
    /// Reveal the metrics plot before measuring a page of chart tiles.
    ChartPlot(
        /// Expected default, complete or expanded chart set.
        ChartSelection,
        /// Zero-based page whose plot must be revealed.
        usize,
        /// Offset of the first expected tile in the complete selection.
        usize,
    ),
    /// Compare rendered chart tiles and page controls with the prepared metrics layout.
    ChartGrid(
        /// Chart selection supplying the expected order and geometry.
        ChartSelection,
        /// Page index whose controls and tile membership are checked.
        usize,
        /// Number of charts already accounted for on preceding pages.
        usize,
    ),
    /// Navigate to the next measured group of charts.
    ChartNextPage(
        /// Carry the expected chart set across pagination.
        ChartSelection,
        /// Destination page index in the metrics dashboard.
        usize,
        /// Resume comparison at this position in the ordered chart set.
        usize,
    ),
    /// Return to the first default chart page for interaction checks.
    ChartFirstPage,
    /// Capture the loss chart baseline and click its legend toggle.
    ChartLegend,
    /// Await presentation of the legend input before reading chart state.
    ChartLegendPending,
    /// Require legend collapse to change without altering axis ranges.
    ChartLegendChanged,
    /// Drag the loss plot through the browser pointer route.
    ChartPan,
    /// Wait until the dashboard presents the pan gesture.
    ChartPanPending,
    /// Require changed axis ranges with the previous legend state intact.
    ChartPanned,
    /// Request presentation before comparing chart retention.
    ChartSettle(
        /// Transition whose resulting layout must finish rendering.
        Retention,
    ),
    /// Wait for a browser frame after a chart layout transition.
    ChartSettlePending(
        /// Remember which retention condition to inspect when presentation completes.
        Retention,
    ),
    /// Check chart visibility, ranges and legend state against the baseline.
    ChartRetained(
        /// Expected visibility transition identifying the next interaction.
        Retention,
    ),
    /// Open chart selection controls to exercise loss visibility.
    ChartSelector,
    /// Disable the loss chart while retaining its view state.
    ChartHide,
    /// Require the hidden loss tile to disappear from the measured tree.
    ChartAbsent,
    /// Reenable the loss chart through its visibility control.
    ChartShow,
    /// Dismiss chart selection before verifying the revealed loss tile.
    ChartCloseSelector,
    /// Navigate away from training with a modified chart view.
    ChartLeave,
    /// Wait until validation becomes active before returning to the chart.
    ChartAway,
    /// Navigate back to training to compare the prior chart view.
    ChartReturn,
    /// Enlarge the loss chart for plot-specific scrolling and zoom checks.
    ExpandChart,
    /// Locate the intended plot, title or legend for wheel input.
    ChartWheel(
        /// Choose delta units, modifier state and target in the wheel sequence.
        u8,
        /// Exercise an enlarged plot where modified wheel input can zoom.
        bool,
    ),
    /// Wait for fixture-delivered wheel input on the expanded chart.
    TrustedChartWheel(
        /// Ordinal of the trusted input event awaiting external delivery.
        u8,
    ),
    /// Await browser delivery of a synthetic chart wheel event.
    ChartWheelPending(
        /// Track the delta and modifier combination sent to the browser.
        u8,
        /// Preserve whether the target was expanded during dispatch.
        bool,
    ),
    /// Request a rendered frame after wheel delivery.
    ChartWheelSettle(
        /// Identify the wheel action whose visual result is pending.
        u8,
        /// Select expanded or dashboard behavior for the upcoming check.
        bool,
    ),
    /// Wait for wheel-induced scrolling or zooming to appear on screen.
    ChartWheelSettling(
        /// Match the completed frame to its wheel case.
        u8,
        /// Carry plot expansion state through presentation.
        bool,
    ),
    /// Compare page motion and chart ranges after wheel input.
    ChartScrolled(
        /// Determine which target to remeasure and whether a modifier was pressed.
        u8,
        /// Require modified wheel zoom to leave page position unchanged when expanded.
        bool,
    ),
    /// Return from the enlarged plot to the metrics dashboard.
    BackToCharts,
    /// Choose each supported workspace aspect for the chart layout.
    ChartAspect(
        /// Zero-based index in the generated workspace aspect choices.
        u8,
    ),
    /// Wait for the selected aspect to settle in the settings draft.
    ChartAspectReady(
        /// Identify the expected aspect before moving to the next option.
        u8,
    ),
    /// Open chart selection to enable additional metrics and performance plots.
    PerformanceSelector,
    /// Expose the metric group containing an extra chart.
    AdditionalGroup(
        /// Chart whose group must be opened before toggling visibility.
        Chart,
    ),
    /// Change visibility for an additional metric before selecting performance charts.
    AdditionalToggle(
        /// Identify the errors or area chart to enable.
        Chart,
    ),
    /// Expose the group containing the performance series.
    PerformanceGroup,
    /// Navigate to the page previously measured for a performance chart.
    PerformancePage(
        /// Position of the desired metric in the performance selection.
        u8,
    ),
    /// Enable the next performance metric through the chart selector.
    PerformanceToggle(
        /// Index of the performance visibility control to activate.
        u8,
    ),
    /// Close the selector to measure the complete chart grid.
    PerformanceClose,
    /// Enlarge a performance tile for canvas verification.
    PerformanceExpand(
        /// Identify the performance metric to expand and sample.
        u8,
    ),
    /// Leave a sampled performance plot before selecting the next one.
    PerformanceBack(
        /// Index of the metric whose expanded view was just checked.
        u8,
    ),
    /// Reopen chart controls to restore the original selection.
    PerformanceResetSelector,
    /// Apply the dashboard's default chart selection.
    PerformanceReset,
    /// Close the selector after resetting chart visibility.
    PerformanceResetClose,
    /// Open system information through the status controls.
    SystemInfo,
    /// Run the setup check once the system information is available.
    SystemCheck,
    /// Require setup results and source capacity before locating the slots display.
    SystemSlots,
    /// Close system information before configuring Explore.
    SystemClose,
    /// Navigate to Explore to prepare a gallery for the validation return check.
    PrepareExplore,
    /// Expand dataset loading controls on the settled Explore page.
    LoadingOptions,
    /// Exercise transfer selection and restore host-to-device copying.
    ExploreTransfer(
        /// Select the next pointer or keyboard case across required DMA, automatic and host
        /// transfers.
        u8,
    ),
    /// Collapse loading options once the restored transfer choice is confirmed.
    LoadingClose,
    /// Submit a gallery open request when the current dataset is available.
    OpenGallery,
    /// Wait for a drawable tile before navigating to validation.
    GalleryReady,
    /// Open the validation workflow with an existing Explore gallery.
    Validate,
    /// Launch validation once the active settings draft is runnable.
    StartValidate,
    /// Find a ready tile while the validation atlas is still incomplete.
    Validating,
    /// Select an available sample before the current validation run completes.
    ProgressiveOpen(
        /// Zero-based cell in the partially populated atlas.
        u8,
    ),
    /// Confirm the chosen sample reached the validation detail surface.
    ProgressiveDetail,
    /// Keep the detail open until the validation operation succeeds.
    ProgressiveSettling,
    /// Return to the atlas after completion of the progressive run.
    ProgressiveClose,
    /// Require all samples and a restored atlas draw before checking pixels.
    ProgressiveClosed,
    /// Verify that validation exposes no workspace aspect selector.
    NoValidationAspect,
    /// Exercise valid, rejected and boundary edits of the preview confidence threshold.
    ConfidenceEdit(
        /// Input case selecting the replacement text or alternate edit action.
        u8,
    ),
    /// Check delivered edits against native and draft thresholds without changing evaluation
    /// results.
    ConfidenceReady(
        /// Determine the expected threshold and next confidence check.
        u8,
    ),
    /// Toggle ground truth visibility for prediction-only confidence sampling.
    ConfidenceLayer(
        /// Expected state of the ground truth layer after the click.
        bool,
    ),
    /// Wait for the applied and selected overlay settings to agree.
    ConfidenceLayerReady(
        /// Decide between isolated prediction sampling and the restored layout checks.
        bool,
    ),
    /// Resize validation to measure preview and GPU controls together.
    ConfidenceLayoutResize(
        /// Requested canvas width in CSS pixels at a fixed height of 1000 CSS pixels.
        u32,
    ),
    /// Require browser and model dimensions to settle before measuring controls.
    ConfidenceLayoutReady(
        /// Width identifying the wide or minimum-size validation layout.
        u32,
    ),
    /// Remove the temporary canvas size before inspecting validation navigation.
    ConfidenceLayoutRestore,
    /// Open the first completed validation sample.
    OpenSample,
    /// Check the selected image's original crop and source aspect before changing overlays.
    Sample,
    /// Toggle original dimensions once viewer and automatic upscale work has settled.
    ValidationOriginal,
    /// Verify the changed crop and aspect placement preserve the underlying frame.
    ValidationOriginalReady,
    /// Turn off prediction boxes in validation detail.
    HideBoxes,
    /// Wait for detail to reflect hidden prediction boxes before sampling.
    HiddenBoxes,
    /// Toggle a ground truth or prediction layer in validation.
    ValidationLayer(
        /// Choose the detail image or the atlas for this overlay cycle.
        bool,
        /// Alternate layer controls according to the four-state visibility sequence.
        u8,
    ),
    /// Wait for both validation layer choices to match the expected pair.
    ValidationLayerReady(
        /// Identify the validation surface to sample after settlement.
        bool,
        /// Determine expected ground truth and prediction visibility for this stage.
        u8,
    ),
    /// Close detail after checking overlays and the original-size round trip.
    CloseSample,
    /// Await the validation atlas before navigating back to Explore.
    ClosedSample,
    /// Revisit the previously opened gallery after validation.
    Explore,
    /// Require the restored transfer setting and visible gallery pixels.
    Gallery,
    /// Navigate to prediction to exercise all supported fixture sources.
    Predict,
    /// Select the next prediction input category.
    Source(
        /// Choose compiled dataset, single image or video file input.
        SourceKind,
    ),
    /// Wait for the draft to adopt the requested prediction source.
    SourceReady(
        /// Source whose active controls should be visible.
        SourceKind,
    ),
    /// Confirm that only the selected source's path and browse controls are mounted.
    SourceFields(
        /// Expected active source for this visibility pass.
        SourceKind,
        /// Index of the candidate source field being measured.
        usize,
        /// Inspect the browse target when set and the path editor otherwise.
        bool,
    ),
    /// Reveal saving settings or exercise image resampling according to input kind.
    SourceOptions(
        /// Active input determining which source options are applicable.
        SourceKind,
    ),
    /// Select a prediction image resampling method.
    ResizeMethod(
        /// Choose bilinear, antialiased bilinear, native or restored antialiased bilinear.
        u8,
    ),
    /// Check the settled image resize setting before proceeding to output options.
    ResizeMethodReady(
        /// Index of the expected method in the resampling exercise.
        u8,
    ),
    /// Request an inspection of the compiled prediction source before saving.
    InspectPrediction,
    /// Verify a newer inspection reports the expected source count.
    InspectedPrediction,
    /// Reveal the applicable output choice after the prediction controls redraw.
    SavingControl(
        /// Distinguish percentage sampling, single image defaults and full video saving.
        SourceKind,
    ),
    /// Check that source-specific saving choices have settled.
    SavingReady(
        /// Select the expected output policy for this input.
        SourceKind,
    ),
    /// Toggle JSON reporting before verifying media-only prediction output.
    PredictionReport(
        /// Remember the current source while the report option changes.
        SourceKind,
    ),
    /// Start inference when the prediction configuration becomes runnable.
    StartPredict(
        /// Input kind to associate with the new operation generation.
        SourceKind,
    ),
    /// Require a newer prediction operation and follow its source-specific completion path.
    Predicting(
        /// Determine whether to inspect saved samples or exercise video playback.
        SourceKind,
    ),
    /// Disable media saving for a second prediction run.
    WithoutMediaConfigure(
        /// Choose the compiled or single-image saving switch to clear.
        SourceKind,
    ),
    /// Wait for settings to confirm disabled media output.
    WithoutMediaReady(
        /// Identify the source whose media flag must be clear.
        SourceKind,
    ),
    /// Launch the comparison run with media output disabled.
    StartWithoutMedia(
        /// Carry the selected input into output verification.
        SourceKind,
    ),
    /// Wait for a successful newer run and verify output without saved media.
    WithoutMediaRunning(
        /// Identify the active source for restoring its saving preference.
        SourceKind,
    ),
    /// Wait for media saving to be reenabled before sampling retained predictions.
    RestoreMedia(
        /// Select the compiled or image workspace pixel check.
        SourceKind,
    ),
    /// Pause active video prediction through the playback control.
    Pause,
    /// Require a paused operation that remains active.
    Paused,
    /// Resume prediction using the same playback control.
    Resume,
    /// Require video progress beyond the pause point and a completed output.
    VideoEnd,
    /// Start a fresh video operation for cancellation checks.
    Restart,
    /// Wait for the restarted video to process enough frames before stopping.
    Restarted,
    /// Cancel the restarted prediction through its primary action.
    Stop,
    /// Confirm cancellation and partial video output before checking retained pixels.
    Stopped,
    /// Open the export workflow for an active action and cancellation check.
    Export,
    /// Record the export generation and request model weight preparation.
    PrepareExport,
    /// Start export as soon as the prepared configuration is runnable.
    StartExport,
    /// Wait for the new export and visible active button evidence.
    Exporting,
    /// Cancel export once the stop action is available.
    StopExport,
    /// Require an inactive cancelled export before leaving its page.
    ExportStopped,
    /// Return to training after checking export in the narrow layout.
    ExportReturn,
    /// Reopen training before exercising dark mode.
    Theme,
    /// Enable dark mode on the settled training page.
    Dark,
    /// Check training plot pixels and GPU layout after dark mode takes effect.
    DarkReady,
    /// Compute and apply a scale reaching the minimum supported workflow width.
    Narrow,
    /// Wait for the requested input scale before repeating export at minimum width.
    NarrowReady,
    /// Locate and sample the expected rendered workflow content.
    Pixels(
        /// Identify which canvas region and evidence rules apply.
        Picture,
        /// Stage or cell number within this content check.
        u8,
    ),
    /// Wait for the browser result corresponding to the current pixel request.
    AwaitPixels(
        /// Reject unrelated samples by matching the requested picture kind.
        Picture,
        /// Distinguish consecutive samples of the same content.
        u8,
    ),
    /// Remeasure the progress bar after reading its pixels.
    VerifyProgress(
        /// Identify the progress capture whose geometry must still match.
        u8,
    ),
}

impl Step {
    /// Resolve a pending external fixture ordinal and continuation, rejecting keypoint ordinal
    /// overflow.
    pub(super) fn fixture_transition(
        self,
        screen: Option<IntegrationScreenScenario>,
    ) -> Result<Option<(u32, Self)>, &'static str> {
        let transition = match self {
            Self::TrustedChartWheel(index) => {
                (u32::from(index), Self::ChartWheelSettle(index, true))
            }
            Self::Review(live_review::Stage::AwaitWriter(gate)) => {
                (gate.ordinal(screen), Self::Review(gate.ready()))
            }
            Self::Screen(live_screen::Stage::AwaitFixture(index)) => {
                (index, Self::Screen(live_screen::Stage::FixtureReady))
            }
            Self::Scratch(scratch::Stage::AwaitMutation) => {
                (0, Self::Scratch(scratch::Stage::SourceRemoved))
            }
            Self::Keypoints(keypoints::Stage::AwaitMutation(index)) => (
                index
                    .checked_add(INTEGRATION_FIRST_KEYPOINT_ARTIFACT)
                    .ok_or("artifact mutation ordinal exhausted")?,
                Self::Keypoints(keypoints::Stage::MutationReady(index)),
            ),
            _ => return Ok(None),
        };
        Ok(Some(transition))
    }
}

/// Coordinate workflow-specific evidence across navigation, rendering and asynchronous operations.
#[derive(Default)]
pub(super) struct State {
    /// Keep model artifact and pose interaction evidence across keypoint stages.
    pub(super) keypoints: keypoints::State,
    /// Retain capture and crop observations for the desktop exercise.
    pub(super) screen: live_screen::State,
    /// Preserve review queue and writer expectations between callbacks.
    pub(super) review: live_review::State,
    /// Track the scratch checkpoint, saved session and control samples across source removal and
    /// resume.
    pub(super) scratch: scratch::State,
    /// Temporarily replace ordinary content with a controlled training metrics dashboard.
    source_fixture: Option<TrainingFixture>,
    /// Skip repeated device setup after each workflow reaches its target selection.
    gpu_completed: [bool; 4],
    /// Highest native operation generation reported for each compute workflow.
    gpu_admitted: [u64; 4],
    /// Step to resume after GPU and precision selection settles.
    gpu_return: Option<Step>,
    /// Last CUDA inventory ordinal to retain as the sole selected device.
    gpu_target: i32,
    /// Compute precision to restore after exercising all supported choices.
    precision_original: Option<crate::generated::ComputePrecision>,
    /// Require a newer settings snapshot following a GPU button click.
    gpu_revision: u64,
    /// Index of the currently displayed chart page.
    chart_page: usize,
    /// Remember which measured pages contain throughput and GPU charts.
    performance_pages: [Option<usize>; chart_grid::PERFORMANCE.len()],
    /// Compare loss chart ranges and legend state across interactions.
    chart_view: Option<crate::view::metrics::ChartView>,
    /// Projected series positions and background color expected in the chart canvas.
    curve: chart_grid::Curve,
    /// Detect native metric updates that would invalidate a chart interaction comparison.
    chart_sequence: Option<u64>,
    /// Record the target's vertical position before checking page motion after wheel input.
    wheel_y: f32,
    /// Avoid repeating the externally delivered expanded wheel cases.
    trusted_chart_complete: bool,
    /// Training sequence that must advance while away or recovering.
    hidden_sequence: u64,
    /// Require a newer prediction or export operation after pressing Start.
    generation: u64,
    /// Prediction revision captured before requesting a source count.
    inspection_revision: u64,
    /// Permit saving control lookup once the output card has redrawn.
    saving_redraw_ready: bool,
    /// Require video progress beyond the point reached before pause.
    video_index: u64,
    /// Target input scale for minimum-width workflow checks.
    narrow_scale: f32,
    /// Content sequence of the sampled image, or zero for charts and progress bars.
    pixel_source: u64,
    /// Displayed revision paired with the sampled image, or zero for chart and progress captures.
    pixel_presentation: u64,
    /// Bound repeated sampling when the browser invalidates the captured draw.
    pixel_attempts: u8,
    /// Retain live progress and verify bar geometry around canvas reads.
    progress: progress::State,
    /// Require scheduled validation bar evidence before accepting training completion.
    validation_bar_seen: bool,
    /// Track the last settled ground truth and prediction layer combination.
    validation_layer: u8,
    /// Avoid reopening validation detail after the progressive sample exercise.
    progressive_opened: bool,
    /// Match the sample selected during partial validation to the opened detail.
    progressive_selection: Option<crate::generated::ValidationSampleIdentity>,
    /// Guard the progressive click against replacement of the partially ready atlas.
    progressive_receipt: Option<super::probe::ProbeReceipt>,
    /// Identify the first complete tile pass after closing progressive detail.
    restoration_pixels: bool,
    /// Require restored cells to belong to the fully populated atlas publication.
    restoration_revision: u64,
    /// Delay confidence checks until the browser confirms input delivery.
    confidence_delivered: bool,
    /// Pack the threshold, detection count and score range with the clean frame revision, operation
    /// generation and settings revision.
    confidence_facts: Vec<f64>,
    /// Require display filtering to leave the original evaluation summary unchanged.
    confidence_metrics: Option<crate::generated::EvalSummary>,
    /// Detect unintended inference restarts during preview-only edits.
    confidence_generation: u64,
    /// Candidate caption intersections for comparing isolated detections with combined overlays.
    caption_patches: Vec<f64>,
    /// Reject a sample when the draw used to derive its pixel coordinates changed.
    caption_receipt: Option<super::probe::ProbeReceipt>,
    /// Compiled image index and ready tile rectangle for the returning gallery.
    gallery_tile: Vec<f64>,
    /// Count completed switches between padded and original validation placement.
    validation_original: u8,
    /// Require local display changes to preserve the captured validation frame.
    validation_frame: Option<crate::presentation_surface::Surface>,
    /// Wait for visible active export action pixels before cancelling.
    export_pixels: bool,
    /// Track active button evidence separately for each of four compute workflows.
    primary_pixels: [bool; 4],
    /// Reveal a workflow's primary action at most once per operation generation and progress
    /// sequence.
    primary_reveal: [Option<(u64, u64)>; 4],
    /// Suppress duplicate progress records by feature, operation generation and sequence.
    work_progress: Option<(FeatureId, u64, u64)>,
    /// Route the second export cancellation back to minimum-width training checks.
    export_narrow: bool,
}

// Deterministic rendered facts use a completed native record as the structural
// template. This fixture owns no native operation or persisted settings.
/// Isolate controlled live and saved metric histories for dashboard interaction.
struct TrainingFixture {
    /// Clone application observations to exercise reconnection without changing the active session.
    model: ApplicationModel,
    /// Provide a mutable training draft for fixture execution controls.
    settings: settings::SettingsModel,
    /// Retain the dashboard's selected source, curves and run observations.
    metrics: crate::view::metrics::Component,
    /// Supply the saved run identity and advance its generation after reconnecting.
    saved_run: crate::generated::TrainingOpenedRun,
    /// Two pages of history for checking cursor and source retention.
    saved_pages: [crate::generated::TrainingHistoryPage; 2],
    /// Avoid repeating setup when the driver revisits a pending stage.
    stage: Option<u8>,
}
impl TrainingFixture {
    /// Create controlled metrics and execution settings from an available training model.
    fn new(model: &ApplicationModel) -> Option<Self> {
        use crate::generated::*;
        let mut model = model.clone();
        model.workflow.output = Default::default();
        let snapshot = model.settings_snapshot.as_mut()?;
        snapshot.settingsstate.workflows.train.output.automatic = true;
        snapshot.settingsstate.workflows.train.request.lanes = 2;
        snapshot.settingsstate.workflows.train.request.batchsize = 2;
        snapshot
            .settingsstate
            .workflows
            .train
            .request
            .gradaccumsteps = 3;
        snapshot
            .settingsstate
            .workflows
            .train
            .request
            .validationlanes = 2;
        snapshot.settingsstate.workflows.train.request.valbatchsize = 2;
        let request = &mut snapshot.settingsstate.workflows.train.request;
        request.useema = true;
        request.laneconfiguration.mode = TrainLaneMode::PeriodicAveraging;
        request.laneconfiguration.models = (1..=2)
            .map(|modelid| TrainModelSettings {
                modelid,
                seed: 42,
                recipe: request.recipe.clone(),
                coefficient: 1.0,
            })
            .collect();
        request.laneconfiguration.nextmodelid = 3;
        snapshot.settingsstate.workflows.validate.request.lanes = 4;
        snapshot.settingsstate.workflows.validate.request.batchsize = 2;
        snapshot.settingsstate.workflows.predict.request.lanes = 2;
        // These are explicit native fixture facts, never UI-derived arithmetic.
        for (facts, effective) in [
            (&mut snapshot.trainexecution, 6),
            (&mut snapshot.trainingvalidationexecution, 4),
            (&mut snapshot.validationexecution, 8),
            (&mut snapshot.predictionexecution, 2),
        ] {
            facts.settingsrevision = snapshot.revision;
            facts.admittedcapacity = 0;
            facts.effectivebatchpermodel = effective;
        }
        snapshot.trainexecution.logicalmodels = 2;
        snapshot.trainexecution.microbatchesperattempt = 3;
        snapshot.trainexecution.configuredcapacity = 2;
        snapshot.trainexecution.aggregateroundimages = 12;
        snapshot.trainexecution.limitation = ExecutionLimitation::ExperimentalPeriodicAveraging;
        snapshot.trainingvalidationexecution.logicalmodels = 1;
        snapshot.trainingvalidationexecution.microbatchesperattempt = 1;
        snapshot.trainingvalidationexecution.configuredcapacity = 2;
        snapshot.trainingvalidationexecution.aggregateroundimages = 4;
        snapshot.trainingvalidationexecution.limitation = ExecutionLimitation::None;
        let mut settings = settings::SettingsModel::default();
        settings.install(snapshot);
        let execution = model
            .workflow
            .training
            .as_mut()?
            .sources
            .execution
            .as_mut()?;
        execution.training = snapshot.trainexecution.clone();
        execution.validation = snapshot.trainingvalidationexecution.clone();
        execution.training.admittedcapacity = 2;
        execution.validation.admittedcapacity = 2;
        let state = model.workflow.training.as_mut()?;
        let template = state.sources.observations.first()?.clone();
        let mut current = template.clone();
        current.role = TrainingRecordRole::Live;
        current.progress.phase = TrainingPhase::Train;
        current.progress.scope = TrainingRecordScope::Session;
        current.progress.artifact = None;
        current.progress.val = None;
        current.progress.test = None;
        current.droppedbefore = 7;
        let available = vec![Self::source(3), Self::source(0), Self::source(1)];
        state.sources.catalog = TrainingSourceCatalog {
            defaultsource: Some(Self::source(0)),
            available,
        };
        state.sources.selected = None;
        state.sources.failures.clear();
        state.sources.distributions.clear();
        state.local.active = false;
        let mut metrics = crate::view::metrics::Component::default();
        metrics.update(crate::view::metrics::Message::Expand(Some(Chart::Ap)));
        let mut saved_records = Vec::new();
        for epoch in 0..4 {
            let state = model.workflow.training.as_mut()?;
            state.sources.observations.clear();
            // Observation sequence is independent of native catalog display order.
            for (index, stage) in [0, 1, 3].into_iter().enumerate() {
                let source = Self::source(stage);
                let mut observation = template.clone();
                observation.sequence = (epoch * 3 + index + 1) as u64;
                observation.progress.epoch = epoch as i32;
                observation.progress.globaloptimizerstep = (epoch as i64 + 1) * 10;
                observation.progress.scope = source.scope;
                observation.progress.modelid = source.modelid;
                observation.evaluatedweights = source.weights;
                observation.attemptconfiguration = None;
                let summary = observation.progress.val.as_mut()?;
                summary.bbox.ap = 0.15 + 0.2 * index as f64 + 0.03 * epoch as f64;
                summary.bbox.available = true;
                let artifact = observation.progress.artifact.as_mut()?;
                artifact.weights = source.weights;
                artifact.modelid = source.modelid;
                artifact.epoch = epoch as u64;
                artifact.path = format!("fixture-model-{}-epoch-{epoch}.pt", source.modelid);
                artifact.evaluation = observation.progress.val.clone();
                let mut saved = observation.clone();
                saved.runid = "fixture-saved".into();
                saved.attemptid = "fixture-saved-attempt".into();
                saved.progress.sessionid.clone_from(&saved.runid);
                saved
                    .progress
                    .artifact
                    .as_mut()?
                    .sessionid
                    .clone_from(&saved.runid);
                saved.droppedbefore = 7;
                saved_records.push(saved);
                state.sources.observations.push(observation);
            }
            current.sequence = 100 + epoch as u64;
            current.progress.epoch = epoch as i32 + 1;
            state.metrics = Some(current.clone());
            metrics.rebase(&model, true);
        }
        let state = model.workflow.training.as_ref()?;
        let saved_run = TrainingOpenedRun {
            checkpointpath: None,
            deployment: None,
            generation: 51,
            directory: "fixture-saved-output".into(),
            selected: None,
            run: Some(TrainingRun {
                encoderpretraining: None,
                formatversion: template.formatversion,
                runid: "fixture-saved".into(),
                attemptid: "fixture-saved-attempt".into(),
                checkpointattemptid: String::new(),
                sourcecheckpointattemptid: String::new(),
                configuration: model
                    .settings_snapshot
                    .as_ref()?
                    .settingsstate
                    .workflows
                    .train
                    .request
                    .clone(),
                sources: state.sources.catalog.clone(),
                execution: state.sources.execution.clone()?,
                originalweights: template.progress.artifact.as_ref()?.path.clone(),
                originalclassdescriptor: String::new(),
                evaluatedweights: EvaluatedWeights::Ema,
                // Layout is irrelevant to retained chart projection; no synthetic
                // class identity is admitted to an actual native operation.
                classlayout: super::training_fixture::unresolved_class_layout(),
                resumeepoch: -1,
                resumeoptimizerstep: 0,
            }),
        };
        let later = saved_records.split_off(6);
        let saved_pages = [
            TrainingHistoryPage {
                generation: 51,
                nextcursor: 100,
                more: true,
                records: saved_records,
            },
            TrainingHistoryPage {
                generation: 51,
                nextcursor: 200,
                more: false,
                records: later,
            },
        ];
        Some(Self {
            model,
            settings,
            metrics,
            saved_run,
            saved_pages,
            stage: None,
        })
    }
    /// Choose the expected model source for a selection or automatic rebase stage.
    fn source(stage: u8) -> crate::generated::TrainingMetricSource {
        let modelid = match stage {
            0 | 4 => 1,
            1 | 2 | 5 | 6 | 7 => 2,
            _ => 0,
        };
        super::training_fixture::metric_source(modelid)
    }
    /// Resolve a dashboard source control only for stages requiring direct input.
    fn source_control(&self, stage: u8) -> Option<String> {
        if matches!(stage, 2 | 6 | 7 | 9) {
            return None;
        }
        let source = Self::source(stage);
        Some(format!(
            "train.metrics.source.{:?}.{}.{:?}",
            source.scope, source.modelid, source.weights
        ))
    }
    /// Select the saved directory and seed its run with the first history page.
    fn open_saved(&mut self) {
        self.model
            .workflow
            .output
            .select_saved(self.saved_run.directory.clone());
        self.metrics.rebase(&self.model, true);
        self.model.workflow.output.saved_mut().unwrap().run = Some(self.saved_run.clone());
        self.saved_page(0);
    }
    /// Install saved page zero or one and rebase visible metrics.
    fn saved_page(&mut self, index: usize) {
        self.model.workflow.output.saved_mut().unwrap().page =
            Some(self.saved_pages[index].clone());
        self.metrics.rebase(&self.model, true);
    }
    /// Reinstall bootstrap snapshots and optionally reopen saved history with a fresh generation.
    fn reconnect(&mut self, saved: bool) {
        use crate::generated::*;
        let snapshots = application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .map(|fact| match fact.value {
                ApplicationSnapshot::Training(_) => ApplicationSnapshot::Training(
                    self.model.workflow.training.as_ref().unwrap().clone(),
                ),
                ApplicationSnapshot::Settings(_) => ApplicationSnapshot::Settings(
                    self.model.settings_snapshot.as_ref().unwrap().clone(),
                ),
                other => other,
            })
            .collect();
        self.model
            .peer_disconnected(crate::view_model::UiError::transport("fixture reconnect"));
        self.metrics.reset(false);
        self.model
            .install_bootstrap(SCHEMA_FINGERPRINT, snapshots)
            .unwrap();
        if saved {
            self.saved_run.generation += 1;
            for page in &mut self.saved_pages {
                page.generation = self.saved_run.generation;
            }
            self.open_saved();
            self.saved_page(1);
        }
        self.metrics.rebase(&self.model, true);
    }
    /// Apply the stage's history transition once before rebasing metrics and configuring batch
    /// size.
    fn prepare_stage(&mut self, stage: u8) {
        if self.stage == Some(stage) {
            return;
        }
        self.stage = Some(stage);
        match stage {
            2 => self.reconnect(false),
            4 => self.open_saved(),
            6 => self.saved_page(1),
            7 => self.reconnect(true),
            9 => self.model.workflow.output.live(),
            _ => {}
        }
        self.metrics.rebase(&self.model, true);
        self.settings
            .draft
            .as_mut()
            .unwrap()
            .workflows
            .train
            .request
            .batchsize = if stage == 2 { 3 } else { 2 };
    }
    /// Require repeated rebasing to preserve source, sequence, drop count and original observation.
    fn ready(&mut self, stage: u8) -> bool {
        // An equal snapshot after ordinary pointer input must preserve the chosen
        // source, run frontier, original observation, and prepared curve geometry.
        self.metrics.rebase(&self.model, true);
        self.metrics.rebase(&self.model, true);
        let expected = Self::source(stage);
        let facts = self.metrics.retained_source_facts();
        reporting::record!(
            "integration.training_source_settlement",
            "train.metrics.plot",
            &format!(
                "expected={expected:?}; actual={:?}",
                facts.map(|value| value.0)
            ),
            [
                f64::from(stage),
                facts.map_or(0, |value| value.1) as f64,
                facts.map_or(0, |value| value.2) as f64,
                facts.map_or(0, |value| value.3) as f64,
            ],
        );
        facts.is_some_and(|(source, sequence, dropped, observation)| {
            source == &expected
                && dropped == 7
                && sequence
                    == match stage {
                        4 | 5 => 6,
                        6..=8 => 12,
                        _ => 103,
                    }
                && observation
                    == match stage {
                        4 => 4,
                        5 => 5,
                        _ => {
                            if expected.modelid == 0 {
                                12
                            } else {
                                9 + expected.modelid
                            }
                        }
                    }
        })
    }
    /// Render execution lane examples and an interactive dashboard from fixture state.
    fn view(&self) -> crate::fluent_theme::Element<'_, super::Message> {
        use crate::generated::*;
        use crate::integration_control::training_fixture::{Lane, LaneFixture};
        use crate::studio::training_sources::{self, Action};
        use crate::view::workflow::fields;
        let snapshot = self.model.settings_snapshot.as_ref().unwrap();
        let workflows = &snapshot.settingsstate.workflows;
        let train = &workflows.train.request;
        let validate = &workflows.validate.request;
        let lane = |feature, validation, lanes, batch, constraint| Lane {
            feature,
            validation,
            lanes,
            batch,
            constraint,
            execution: fields::execution_facts(feature, validation, &self.model, &self.settings),
        };
        let fixture = LaneFixture {
            aggregate: snapshot.trainexecution.aggregateroundimages,
            rows: [
                lane(
                    FeatureId::Train,
                    false,
                    train.lanes,
                    train.batchsize,
                    constraint_workflowstrainrequestlanes(),
                ),
                lane(
                    FeatureId::Train,
                    true,
                    train.validationlanes,
                    train.valbatchsize,
                    constraint_workflowstrainrequestvalidationlanes(),
                ),
                lane(
                    FeatureId::Validate,
                    false,
                    validate.lanes,
                    validate.batchsize,
                    constraint_workflowsvalidaterequestlanes(),
                ),
                lane(
                    FeatureId::Predict,
                    false,
                    workflows.predict.request.lanes,
                    default_workflowspredictrequestbatchsize()
                        .expect("native prediction batch size"),
                    constraint_workflowspredictrequestlanes(),
                ),
            ],
        };
        training_sources::view(
            &training_sources::State::default(),
            &fixture,
            self.metrics.dashboard().workspace(820.0, 444.0),
        )
        .map(|message| match message {
            Action::FixtureRedraw(_value) => super::Message::WorkflowRedraw,
            Action::FixtureChart(message) => super::Message::TrainingFixture(message),
        })
    }
}
impl State {
    /// Display active progress or source fixtures with run-scoped messages, otherwise preserve
    /// ordinary content.
    pub(super) fn fixture_view<'a>(
        &'a self,
        content: crate::fluent_theme::Element<'a, RootMessage>,
        generation: u64,
    ) -> crate::fluent_theme::Element<'a, RootMessage> {
        if let Some(card) = self.progress.fixture_card() {
            let mut page = iced::widget::column![card].align_x(iced::Center);
            if let Some(fixture) = &self.source_fixture {
                page = page.push(fixture.metrics.dashboard().workspace(820.0, 444.0).map(
                    move |message| {
                        RootMessage::Integration(super::Message::Scoped {
                            generation,
                            receipt: None,
                            message: Box::new(super::Message::TrainingFixture(message)),
                        })
                    },
                ));
            }
            return iced::widget::container(page).center(iced::Fill).into();
        }
        let Some(fixture) = &self.source_fixture else {
            return content;
        };
        iced::widget::container(fixture.view().map(move |message| {
            RootMessage::Integration(super::Message::Scoped {
                generation,
                receipt: None,
                message: Box::new(message),
            })
        }))
        .center(iced::Fill)
        .into()
    }
    /// Apply a chart message to the mounted fixture and refresh its retained observations.
    pub(super) fn fixture_update(&mut self, message: crate::view::metrics::Message) {
        if let Some(fixture) = &mut self.source_fixture {
            reporting::emit(|sink| {
                if let crate::view::metrics::Message::Source(source) = &message {
                    sink.record(
                        "integration.training_source_input",
                        "train.metrics.plot",
                        &format!("{source:?}"),
                        [fixture.stage.map_or(-1.0, f64::from), 0.0, 0.0, 0.0],
                    );
                }
            });
            fixture.metrics.update(message);
            fixture.metrics.rebase(&fixture.model, true);
        }
    }
}

/// Find a ready matching Explore tile at least eight backing pixels wide and high.
fn ready_gallery_tile(model: &ApplicationModel) -> Option<(super::probe::ProbeReceipt, [f64; 5])> {
    let current = model.explore.snapshot.as_ref()?;
    if model.foreground_visual() != Some(crate::generated::PresentationSourceKind::Explore)
        || current.mode != crate::generated::ExploreMode::Gallery
    {
        return None;
    }
    let (receipt, draw) = super::probe::current_gallery_draw()?;
    if draw.snapshot.frame
        != crate::presentation_surface::metadata::offered::<crate::generated::ExploreImageMetadata>(
        )?
        .frame
        || draw.snapshot.dataset.identity != current.dataset.identity
        || draw.snapshot.order.matchingcount == 0
    {
        return None;
    }
    let (compiled, tile) = draw
        .ready_tiles()
        .find(|(_, tile)| tile.width >= 8.0 && tile.height >= 8.0)?;
    Some((
        receipt,
        [
            f64::from(compiled),
            f64::from(tile.x),
            f64::from(tile.y),
            f64::from(tile.width),
            f64::from(tile.height),
        ],
    ))
}

/// Pair the validation receipt with drawable metadata for the same frame.
fn paired_validation(
    control: &str,
) -> Option<(
    super::probe::ProbeReceipt,
    std::sync::Arc<crate::generated::ValidationImageMetadata>,
)> {
    let receipt = super::probe::current_receipt(control)?;
    let (surface, content) = crate::presentation_surface::drawable_validation(receipt.surface)?;
    (surface.frame == receipt.surface.frame).then(|| (receipt, content.metadata.clone()))
}

/// Choose the first available tile only from a partially ready atlas of one nonzero generation.
fn progressive_tile(
    metadata: &crate::generated::ValidationImageMetadata,
    generation: u64,
) -> Option<u8> {
    let ready = metadata
        .samples
        .iter()
        .filter(|sample| sample.available)
        .count();
    if metadata.detail
        || generation == 0
        || ready == 0
        || ready >= metadata.samples.len()
        || metadata
            .samples
            .iter()
            .any(|sample| sample.identity.generation != generation)
    {
        return None;
    }
    metadata
        .samples
        .iter()
        .position(|sample| sample.available)
        .map(|index| index as u8)
}

/// Convert a row-major validation cell index to its rectangle inside the atlas.
fn atlas_cell(bounds: Rectangle, index: u8) -> Rectangle {
    let index = u32::from(index);
    let columns = ValidationImageMetadata::ATLAS_COLUMNS;
    let rows = ValidationImageMetadata::ATLAS_ROWS;
    Rectangle {
        x: bounds.x + (index % columns) as f32 * bounds.width / columns as f32,
        y: bounds.y + (index / columns) as f32 * bounds.height / rows as f32,
        width: bounds.width / columns as f32,
        height: bounds.height / rows as f32,
    }
}
/// Compute the expected ground truth and prediction visibility pair for a toggle stage.
fn layer_selection(index: u8) -> (bool, bool) {
    match index % 4 {
        1 => (false, true),
        2 => (false, false),
        3 => (true, false),
        _ => (true, true),
    }
}

/// Find up to eight unobscured caption intersections for comparing detection-only and combined
/// paint. Exclude intersections obscured by the last painted captions.
fn validation_caption_patches(
    content: &crate::presentation_surface::labels::ValidationContent,
    receipt: &super::probe::ProbeReceipt,
    sample_index: u8,
    patches: &mut Vec<f64>,
) {
    patches.clear();
    let scale = receipt.scale;
    if !scale.is_finite() || scale <= 0.0 {
        return;
    }
    let metadata = &content.metadata;
    let sample = if metadata.detail {
        metadata
            .samples
            .iter()
            .find(|sample| metadata.selected.as_ref() == Some(&sample.identity))
    } else {
        metadata.samples.get(usize::from(sample_index))
    };
    let Some(sample) = sample.filter(|sample| sample.available) else {
        return;
    };
    let [crop_x, crop_y, crop_width, crop_height] = receipt.surface.content_region();
    if crop_width == 0 || crop_height == 0 {
        return;
    }
    let frame = content.frame();
    let sx = frame.extent.width as f32 / metadata.frame.extent.width as f32;
    let sy = frame.extent.height as f32 / metadata.frame.extent.height as f32;
    let cell = if metadata.detail {
        receipt.image
    } else {
        let columns = ValidationImageMetadata::ATLAS_COLUMNS;
        let width = metadata.frame.extent.width / columns;
        let height = metadata.frame.extent.height / ValidationImageMetadata::ATLAS_ROWS;
        Rectangle {
            x: receipt.image.x
                + ((u32::from(sample_index) % columns) as f32 * width as f32 * sx - crop_x as f32)
                    * receipt.image.width
                    / crop_width as f32,
            y: receipt.image.y
                + ((u32::from(sample_index) / columns) as f32 * height as f32 * sy - crop_y as f32)
                    * receipt.image.height
                    / crop_height as f32,
            width: width as f32 * sx * receipt.image.width / crop_width as f32,
            height: height as f32 * sy * receipt.image.height / crop_height as f32,
        }
    };
    let Some(clip) = cell.intersection(&receipt.clip) else {
        return;
    };
    let layers: [Vec<_>; 2] = std::array::from_fn(|layer| {
        sample
            .labels
            .iter()
            .rev()
            .filter(|label| label.groundtruth == (layer == 0))
            .filter_map(|label| {
                let x = (sample.crop.x as f32
                    + label.box_.first.x * sample.crop.width as f32
                        / sample.pixelextent.width as f32)
                    * sx;
                let y = (sample.crop.y as f32
                    + label.box_.first.y * sample.crop.height as f32
                        / sample.pixelextent.height as f32)
                    * sy;
                let bounds = Rectangle {
                    x: receipt.image.x
                        + (x - crop_x as f32) * receipt.image.width / crop_width as f32,
                    y: receipt.image.y
                        + (y - crop_y as f32) * receipt.image.height / crop_height as f32,
                    width: (label.name.chars().count() as f32 * 7.5 + 8.0).max(20.0) * scale,
                    height: 19.0 * scale,
                };
                bounds
                    .intersection(&clip)
                    .map(|_| (bounds, label.rgb.0, !label.name.trim().is_empty()))
            })
            .take(16)
            .collect()
    });
    for (det_index, (det, det_rgb, _)) in layers[1].iter().enumerate() {
        for (gt_index, (gt, gt_rgb, has_text)) in layers[0].iter().enumerate() {
            let Some(mut interior) = det
                .intersection(gt)
                .and_then(|value| value.intersection(&clip))
            else {
                continue;
            };
            interior.x += scale;
            interior.y += scale;
            interior.width -= 2.0 * scale;
            interior.height -= 2.0 * scale;
            if !*has_text || interior.width < 4.0 || interior.height < 4.0 {
                continue;
            }
            // Public label layout: a left-aligned paragraph starts three logical
            // pixels inside the quad, has width (quad - 6), and is centered at
            // y + 9.5. Keep the bounded read on that text region on both axes;
            // the independent browser oracle still requires actual glyph pixels.
            let text_left = gt.x + 3.0 * scale;
            let text_width = gt.width - 6.0 * scale;
            let target = iced::Point::new(text_left + text_width / 2.0, gt.y + 9.5 * scale);
            if !interior.contains(target) {
                continue;
            }
            let width = interior.width.min(128.0);
            let height = interior.height.min(15.0);
            let patch = Rectangle {
                x: (target.x - width / 2.0).clamp(interior.x, interior.x + interior.width - width),
                y: (target.y - height / 2.0)
                    .clamp(interior.y, interior.y + interior.height - height),
                width,
                height,
            };
            // Browser rounding must retain the target too, not merely a legal
            // sliver of background beside it. Occlusion uses the final patch.
            if target.x < patch.x.ceil()
                || target.x >= (patch.x + width).floor()
                || target.y < patch.y.ceil()
                || target.y >= (patch.y + height).floor()
                || layers[0][..gt_index]
                    .iter()
                    .chain(&layers[1][..det_index])
                    .any(|(later, _, _)| later.intersection(&patch).is_some())
            {
                continue;
            }
            patches.extend([patch.x, patch.y, patch.width, patch.height].map(f64::from));
            patches.extend(gt_rgb.map(f64::from));
            patches.extend(det_rgb.map(f64::from));
            if patches.len() == 80 {
                return;
            }
        }
    }
    if patches.is_empty() {
        reporting::emit(|sink| {
            sink.record(
                "integration.workflow.caption_geometry",
                receipt.control,
                "clip",
                [clip.x, clip.y, clip.width, clip.height].map(f64::from),
            );
            for (layer, labels) in layers.iter().enumerate() {
                for (bounds, _, has_text) in labels {
                    sink.record(
                        "integration.workflow.caption_geometry",
                        receipt.control,
                        &format!("layer={layer} text={has_text} scale={scale}"),
                        [bounds.x, bounds.y, bounds.width, bounds.height].map(f64::from),
                    );
                }
            }
        });
    }
}

/// Associate each exercised prediction source with its selector and expected path field identity.
const PREDICTION_SOURCES: [(SourceKind, &str, u64); 3] = [
    (
        SourceKind::CompiledDataset,
        "predict.source.compiled",
        13_983_369_556_148_956_396,
    ),
    (
        SourceKind::SingleImage,
        "predict.source.image",
        8_479_137_234_372_904_519,
    ),
    (
        SourceKind::VideoFile,
        "predict.source.video",
        8_537_909_668_349_541_807,
    ),
];

/// Locate a named native picker entry once browsing is available, failing if absent.
fn picker_entry(
    widgets: &mut widget_ops::RevealState,
    driver: &mut Driver,
    model: &ApplicationModel,
    name: &str,
) -> Task<RootMessage> {
    let (snapshot, page) = some_or_wait!(
        model
            .file_dialog
            .as_ref()
            .and_then(|snapshot| Some((snapshot, snapshot.page.as_ref()?)))
    );
    if !model.dialog_browse_available() {
        return Task::none();
    }
    if !page.entries.iter().any(|entry| entry.name == name) {
        return driver.fail_task("Expected fixture entry is absent from the native picker page");
    }
    control(
        widgets,
        driver,
        crate::view::file_dialog::entry_id(snapshot.generation, &page.location, name),
    )
}

/// Measure navigation and Explore directly while revealing ordinary page controls before input.
fn control(
    widgets: &mut widget_ops::RevealState,
    driver: &mut Driver,
    id: impl Into<String>,
) -> Task<RootMessage> {
    let id = id.into();
    if id.starts_with("navigation.") || id.starts_with("explore.") {
        if widgets.begin_location() {
            widget_ops::locate(id, driver.generation)
        } else {
            Task::none()
        }
    } else {
        widgets.arm_revealed(driver, id)
    }
}
/// Resolve the workflow's primary action from its composed layout.
fn primary(feature: FeatureId) -> &'static str {
    workflow::Composition::new(feature, 0.0).stable_id(workflow::Region::PrimaryAction)
}
/// Validate stage-specific saved output paths and sample counts with no JSON artifacts.
fn prediction_output_evidence(snapshot: &crate::generated::PredictSnapshot, stage: &str) -> bool {
    let output = &snapshot.operation.output;
    let video = stage == "video" || stage == "stop";
    let json = output
        .artifacts
        .iter()
        .filter(|path| path.ends_with(".json"))
        .count();
    let path = if stage == "video" {
        output
            .artifacts
            .iter()
            .find(|path| path.ends_with("/prediction.mkv"))
            .map(String::as_str)
            .unwrap_or("")
    } else if stage == "stop" {
        output.partialvideo.as_str()
    } else {
        output.recentsample.as_str()
    };
    reporting::record!(
        "integration.prediction.output",
        path,
        stage,
        [
            output.completedsamples as f64,
            snapshot.operation.terminal.completed as f64,
            json as f64,
            if output.directory.is_empty() {
                0.0
            } else {
                1.0
            },
        ],
    );
    !path.is_empty()
        && !output.directory.is_empty()
        && (if video {
            json == 0
        } else {
            output.completedsamples > 0 && json == 0
        })
}

/// Record four stage-specific measurements for a completed workflow check.
fn completed(stage: &str, facts: [f64; 4]) {
    reporting::record!("integration.workflow.completed", "", stage, facts);
}

#[cfg(test)]
mod tests {
    use super::{Picture, Step};
    use crate::generated::FeatureId;
    use crate::integration_control::pixel_checks::ProbeOutcome;
    use crate::integration_control::{Controller, Message, Phase};

    #[test]
    fn rendered_training_fixture_has_distinct_retained_sources_and_pending_native_facts() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut sample = crate::view::metrics::tests::record();
        sample.role = crate::generated::TrainingRecordRole::Epoch;
        sample.progress.phase = crate::generated::TrainingPhase::EpochComplete;
        sample.progress.val = sample
            .progress
            .artifact
            .as_ref()
            .unwrap()
            .evaluation
            .clone();
        model
            .workflow
            .training
            .as_mut()
            .unwrap()
            .sources
            .observations = vec![sample];
        // CLEANUP-IGNORE: A single generated request read supplies this fixture; output-view tests read the same input for different assertions.
        let configuration = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .train
            .request
            .clone();
        let opened = crate::view_model::test_support::saved_training_run(configuration);
        model.workflow.training.as_mut().unwrap().sources.execution =
            Some(opened.run.unwrap().execution);
        let mut fixture = super::TrainingFixture::new(&model).unwrap();
        fixture
            .metrics
            .update(crate::view::metrics::Message::Selector(
                crate::view::metrics::Selector::Sources,
            ));
        let run = fixture.saved_run.run.as_ref().unwrap();
        let request = &run.configuration;
        use crate::generated::{
            EvaluatedWeights, ExecutionLimitation, TrainLaneMode, TrainingMetricSource,
            TrainingRecordScope,
        };
        assert_eq!(
            request,
            &fixture
                .model
                .settings_snapshot
                .as_ref()
                .unwrap()
                .settingsstate
                .workflows
                .train
                .request
        );
        assert_eq!(
            request.laneconfiguration.mode,
            TrainLaneMode::PeriodicAveraging
        );
        assert!(request.useema);
        assert_eq!(run.evaluatedweights, EvaluatedWeights::Ema);
        assert_eq!(
            (
                request.lanes,
                request.batchsize,
                request.gradaccumsteps,
                request.validationlanes,
                request.valbatchsize
            ),
            (2, 2, 3, 2, 2)
        );
        assert_eq!(
            request
                .laneconfiguration
                .models
                .iter()
                .map(|model| model.modelid)
                .collect::<Vec<_>>(),
            [1, 2]
        );
        assert_eq!(request.laneconfiguration.nextmodelid, 3);
        // Explicit oracle for this admitted periodic EMA request, not a Rust
        // implementation of the native source-policy algorithm.
        assert_eq!(
            run.sources.available,
            [
                TrainingMetricSource {
                    scope: TrainingRecordScope::SynchronizedSession,
                    modelid: 0,
                    weights: EvaluatedWeights::Ordinary
                },
                TrainingMetricSource {
                    scope: TrainingRecordScope::Model,
                    modelid: 1,
                    weights: EvaluatedWeights::Ema
                },
                TrainingMetricSource {
                    scope: TrainingRecordScope::Model,
                    modelid: 2,
                    weights: EvaluatedWeights::Ema
                },
            ]
        );
        assert_eq!(
            run.sources.defaultsource.as_ref(),
            Some(&run.sources.available[1])
        );
        assert_eq!(
            &run.sources,
            &fixture
                .model
                .workflow
                .training
                .as_ref()
                .unwrap()
                .sources
                .catalog
        );
        assert_eq!(
            Some(&run.execution),
            fixture
                .model
                .workflow
                .training
                .as_ref()
                .unwrap()
                .sources
                .execution
                .as_ref()
        );
        let training = &run.execution.training;
        assert_eq!(
            (
                training.logicalmodels,
                training.microbatchesperattempt,
                training.effectivebatchpermodel,
                training.aggregateroundimages
            ),
            (2, 3, 6, 12)
        );
        assert_eq!(
            (
                training.configuredcapacity,
                training.admittedcapacity,
                training.limitation
            ),
            (2, 2, ExecutionLimitation::ExperimentalPeriodicAveraging)
        );
        let validation = &run.execution.validation;
        assert_eq!(
            (
                validation.logicalmodels,
                validation.microbatchesperattempt,
                validation.effectivebatchpermodel,
                validation.aggregateroundimages
            ),
            (1, 1, 4, 4)
        );
        assert_eq!(
            (
                validation.configuredcapacity,
                validation.admittedcapacity,
                validation.limitation
            ),
            (2, 2, ExecutionLimitation::None)
        );
        for (stage, modelid, sequence, original, generation, cursor) in [
            (0, 1, 103, 10, 0, None),
            (1, 2, 103, 11, 0, None),
            (2, 2, 103, 11, 0, None),
            (3, 0, 103, 12, 0, None),
            (4, 1, 6, 4, 51, Some(100)),
            (5, 2, 6, 5, 51, Some(100)),
            (6, 2, 12, 11, 51, Some(200)),
            (7, 2, 12, 11, 52, Some(200)),
            (8, 0, 12, 12, 52, Some(200)),
            (9, 0, 103, 12, 0, None),
        ] {
            fixture.prepare_stage(stage);
            if let Some(control) = fixture.source_control(stage) {
                let selected = super::TrainingFixture::source(stage);
                assert_eq!(
                    control,
                    format!(
                        "train.metrics.source.{:?}.{}.{:?}",
                        selected.scope, selected.modelid, selected.weights
                    )
                );
                // The fixture stage itself never changes selection. The workflow
                // dispatches ordinary pointer input; this is its component message.
                if matches!(stage, 1 | 3 | 5 | 8) {
                    assert!(!fixture.ready(stage));
                }
                fixture
                    .metrics
                    .update(crate::view::metrics::Message::Source(selected));
            }
            assert!(fixture.ready(stage));
            let (source, actual_sequence, dropped, observation) =
                fixture.metrics.retained_source_facts().unwrap();
            assert_eq!(
                (source.modelid, actual_sequence, dropped, observation),
                (modelid, sequence, 7, original)
            );
            assert_eq!(
                fixture.metrics.retained_run_facts(),
                ((4..=8).contains(&stage), generation, cursor)
            );
            let facts = crate::view::workflow::fields::execution_facts(
                FeatureId::Train,
                false,
                &fixture.model,
                &fixture.settings,
            );
            assert_eq!(facts.is_none(), stage == 2);
            if let Some(facts) = facts {
                assert_eq!(facts.effectivebatchpermodel, 6);
            }
            let _rendered = fixture.view();
        }

        exercise_worker_controls(fixture.model.clone());
        // Standalone fixture controls and plots are located in their own tree,
        // without requiring the ordinary workflow's page scroll containers.
        use iced::futures::{StreamExt, executor::block_on};
        let mut probe = crate::integration_control::ProbeFixture::new("workflows");
        let controller = &mut probe.controller;
        controller.workflows.source_fixture = Some(fixture);
        let source = super::TrainingFixture::source(1);
        let selection = |generation| Message::Scoped {
            generation,
            receipt: None,
            message: Box::new(Message::TrainingFixture(
                crate::view::metrics::Message::Source(source.clone()),
            )),
        };
        controller.driver.phase = Phase::Workflows(Step::TrainingFixturePending(1));
        assert!(!controller.accepts_message(&selection(controller.driver.generation + 1)));
        let message = selection(controller.driver.generation);
        assert!(controller.accepts_message(&message));
        assert!(controller.update(message).is_none());
        assert!(
            controller
                .workflows
                .source_fixture
                .as_mut()
                .unwrap()
                .ready(1)
        );
        controller.driver.phase = Phase::StatusExercise(0);
        assert!(!controller.accepts_message(&selection(controller.driver.generation)));
        for (step, control) in [
            (Step::TrainingFixture(0), "train.metrics.source.Model.1.Ema"),
            (Step::Pixels(Picture::Sources, 0), "train.metrics.plot"),
        ] {
            controller.driver.phase = Phase::Workflows(step);
            controller.widgets.location_completed();
            let task = controller.workflows.workflow_control(
                &mut controller.widgets,
                &mut controller.driver,
                control,
            );
            let mut actions = iced_runtime::task::into_stream(task).unwrap();
            let iced_runtime::Action::Widget(mut operation) = block_on(actions.next()).unwrap()
            else {
                panic!("fixture discovery must query its current widget tree");
            };
            let bounds = iced::Rectangle {
                x: 300.0,
                y: 200.0,
                width: 100.0,
                height: 28.0,
            };
            operation.container(Some(&iced::advanced::widget::Id::from(control)), bounds);
            let _ = operation.finish();
            drop(operation);
            let iced_runtime::Action::Output(crate::message::Message::Integration(
                Message::Scoped { message, .. },
            )) = block_on(actions.next()).unwrap()
            else {
                panic!("standalone discovery must return bounds without a page scroll");
            };
            assert!(
                matches!(*message, Message::Located { bounds: actual, .. } if actual == bounds)
            );
            assert!(block_on(actions.next()).is_none());
        }
    }

    #[test]
    fn explore_selection_keeps_focus_eligibility_across_grid_reflow() {
        use iced::Size;
        use iced::advanced::widget::Operation;
        use iced::advanced::{Layout, layout, widget};
        let renderer = crate::test_support::widgets::renderer();
        let settings = crate::view::settings::installed_settings_model();
        let fields = crate::generated::data_loading_binding(
            FeatureId::Explore,
            settings.draft.as_ref().unwrap(),
        )
        .unwrap();
        let mut view = crate::view::workflow::loading::view(FeatureId::Explore, &settings, true);
        let mut tree = widget::Tree::new(&view);
        tree.diff(&mut view);
        for (width, paired) in [(420.0, true), (180.0, false), (420.0, true)] {
            let limits = layout::Limits::new(Size::ZERO, Size::new(width, 900.0));
            let node = view.as_widget_mut().layout(&mut tree, &renderer, &limits);
            let mut layout = super::TransferLayout::new(&fields.sourcetransfer, false);
            view.as_widget_mut().operate(
                &mut tree,
                Layout::new(&node),
                &renderer,
                &mut widget::operation::black_box(&mut layout),
            );
            assert!(matches!(
                layout.finish(),
                widget::operation::Outcome::Some(true)
            ));
            for (i, (_, bounds, _, _)) in layout.cells.iter().enumerate() {
                assert!(bounds.is_within(&iced::Rectangle::with_size(node.size()).expand(0.001)));
                assert_eq!(
                    bounds.y == layout.cells[i / 2 * 2].1.y,
                    paired || i % 2 == 0,
                    "choice {i} at width {width}"
                );
            }
        }
    }

    fn exercise_worker_controls(mut model: crate::view_model::ApplicationModel) {
        use crate::generated::*;
        use crate::view::{
            settings::{EditCadence, SettingsModel},
            train::{advanced, dataset},
            workflow::{fields, gpu},
        };
        use iced::advanced::{Layout, layout, widget};
        use iced::{Event, Rectangle, Size, keyboard, mouse};
        struct Target(widget::Id, Option<Rectangle>);
        impl widget::Operation for Target {
            fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
                visit(self);
            }
            fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
                if id == Some(&self.0) {
                    self.1 = Some(bounds);
                }
            }
            fn text_input(
                &mut self,
                id: Option<&widget::Id>,
                bounds: Rectangle,
                _: &mut dyn widget::operation::TextInput,
            ) {
                self.container(id, bounds);
            }
        }
        let renderer = crate::test_support::widgets::renderer();
        let snapshot = model.settings_snapshot.as_mut().unwrap();
        let request = &mut snapshot.settingsstate.workflows.train.request;
        request.deviceids = vec![0, 1];
        request.workerdevices = training_worker_devices(&request.deviceids, true);
        request.transport = TrainingTransport::CudaStore;
        request.batchsize = 30;
        request.rankbatches.clear();
        request.rankcaps.clear();
        request.automaticbatches = false;
        request.normalization = TrainingNormalization::Global;
        let mut settings = crate::view::settings::SettingsModel::default();
        settings.install(snapshot);
        let display = crate::view_model::test_support::bootstrapped();
        settings.prepare_workspace_edits(&display, Some(FeatureId::Train));
        let input = |settings: &mut crate::view::settings::SettingsModel,
                     id: &str,
                     replacement: Option<&str>|
         -> Result<(), String> {
            let enabled = !settings.execution_edit_locked[0];
            let mut element = advanced::view(settings, enabled, &display);
            let mut tree = widget::Tree::new(&element);
            tree.diff(&mut element);
            let size = Size::new(650.0, 1150.0);
            let node = element.as_widget_mut().layout(
                &mut tree,
                &renderer,
                &layout::Limits::new(Size::ZERO, size),
            );
            let mut target = Target(widget::Id::from(id.to_owned()), None);
            element
                .as_widget_mut()
                .operate(&mut tree, Layout::new(&node), &renderer, &mut target);
            let bounds = target.1.ok_or("Not available")?;
            let mut messages = Vec::new();
            let mut events = vec![
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
            ];
            if let Some(value) = replacement {
                for (index, character) in std::iter::once('a').chain(value.chars()).enumerate() {
                    let text = character.to_string();
                    let modifiers = if index == 0 {
                        keyboard::Modifiers::CTRL
                    } else {
                        keyboard::Modifiers::default()
                    };
                    events.push(Event::Keyboard(keyboard::Event::ModifiersChanged(
                        modifiers,
                    )));
                    let key = keyboard::Key::Character(text.as_str().into());
                    events.push(Event::Keyboard(keyboard::Event::KeyPressed {
                        key: key.clone(),
                        modified_key: key,
                        location: keyboard::Location::Standard,
                        physical_key: keyboard::key::Physical::Code(keyboard::key::Code::KeyA),
                        modifiers,
                        text: modifiers.is_empty().then(|| text.as_str().into()),
                        repeat: false,
                    }));
                }
            }
            for event in events {
                element.as_widget_mut().update(
                    &mut tree,
                    &event,
                    Layout::new(&node),
                    mouse::Cursor::Available(bounds.center()),
                    &renderer,
                    &mut crate::test_support::widgets::shell(&mut messages),
                    &Rectangle::with_size(size),
                );
            }
            drop(element);
            let message = messages.pop().ok_or("Locked")?;
            advanced::update(settings, message).map(|_| ())
        };
        input(&mut settings, "train.batch.counts", Some("10,?,5,5")).unwrap();
        assert!(input(&mut settings, "train.batch.apply", None).is_err());
        assert!(!settings.has_local_edits());
        input(&mut settings, "train.batch.counts", Some("10,10,5,5")).unwrap();
        input(&mut settings, "train.batch.caps", Some("11,11,6,6")).unwrap();
        input(&mut settings, "train.batch.apply", None).unwrap();
        settings.settle_failure(Some(snapshot));
        let prefetch = constraint_workflowstrainrequestprefetchfactor()
            .stable_field_id
            .to_string();
        assert!(input(&mut settings, &prefetch, Some("0")).is_err());
        assert!(!settings.has_local_edits());
        input(&mut settings, &prefetch, Some("4")).unwrap();
        assert!(settings.debounce.pending().is_some());
        assert_eq!(settings.worker_counts.as_deref(), Some("10,10,5,5"));
        input(&mut settings, "train.batch.apply", None).unwrap();
        input(&mut settings, "train.batch.automatic", None).unwrap();
        input(&mut settings, "train.batch.alternate", None).unwrap();
        assert!(gpu::update(FeatureId::Train, &mut settings, gpu::Message::Paired(false)).is_err());
        assert!(
            gpu::update(
                FeatureId::Train,
                &mut settings,
                gpu::Message::Transport(TrainingTransport::NativeMultiRank)
            )
            .is_err()
        );
        let changes = settings.take_request([true; 3]).unwrap();
        assert_eq!(changes.updates.len(), 5);
        assert!(
            changes
                .updates
                .contains(&update_workflowstrainrequestprefetchfactor(4))
        );
        snapshot.settingsstate = settings.draft.clone().unwrap();
        snapshot.revision += 1;
        settings.settle_success(snapshot);
        settings.install(snapshot);
        let restored = &settings.draft.as_ref().unwrap().workflows.train.request;
        assert_eq!(restored.rankbatches, [10, 10, 5, 5]);
        assert_eq!(restored.rankcaps, [11, 11, 6, 6]);
        assert!(restored.automaticbatches);
        assert_eq!(restored.prefetchfactor, 4);
        assert_eq!(
            restored.normalization,
            TrainingNormalization::AlternateCardGlobal
        );
        settings.execution_edit_locked[0] = true;
        assert!(input(&mut settings, "train.batch.apply", None).is_err());
        assert_eq!(
            input(&mut settings, &prefetch, Some("5")).unwrap_err(),
            "Locked"
        );
        assert!(!settings.has_local_edits());
        let training = model.workflow.training.as_mut().unwrap();
        training.local.active = true;
        training.local.generationfrontier = 17;
        let facts = training.sources.execution.as_mut().unwrap();
        facts.training.operationgeneration = 17;
        facts.training.settingsrevision = snapshot.revision;
        facts.rankbatches = vec![11, 9, 6, 4];
        facts.cardbatches = vec![20, 10];
        let admitted = fields::admitted_training(&model, &settings).unwrap();
        assert_eq!(admitted.rankbatches, [11, 9, 6, 4]);
        assert_eq!(admitted.cardbatches, [20, 10]);
        model.settings_snapshot.as_mut().unwrap().revision += 1;
        assert!(fields::admitted_training(&model, &settings).is_none());
        model.settings_snapshot.as_mut().unwrap().revision -= 1;
        model
            .workflow
            .training
            .as_mut()
            .unwrap()
            .local
            .generationfrontier += 1;
        assert!(fields::admitted_training(&model, &settings).is_none());
        settings.execution_edit_locked[0] = false;
        let snapshot = model.settings_snapshot.as_mut().unwrap();
        let edited = |source: &SettingsUiState| {
            let mut controls = SettingsModel::default();
            controls.install(source);
            input(&mut controls, "train.batch.counts", Some("9,11,5,5")).unwrap();
            input(&mut controls, "train.batch.caps", Some("10,12,7,7")).unwrap();
            controls
        };
        let assert_retained = |controls: &SettingsModel| {
            assert_eq!(controls.worker_counts.as_deref(), Some("9,11,5,5"));
            assert_eq!(controls.worker_caps.as_deref(), Some("10,12,7,7"));
        };
        let assert_installed = |controls: &mut SettingsModel| {
            assert!(controls.worker_counts.is_none());
            assert!(controls.worker_caps.is_none());
            let installed = &controls.draft.as_ref().unwrap().workflows.train.request;
            assert_eq!(installed.rankbatches, [10, 10, 5, 5]);
            assert_eq!(installed.rankcaps, [11, 11, 6, 6]);
            input(controls, "train.batch.apply", None).unwrap();
            let changes = controls.take_request([true; 3]).unwrap();
            assert!(
                changes
                    .updates
                    .contains(&update_workflowstrainrequestrankbatches(vec![10, 10, 5, 5]))
            );
            assert!(
                changes
                    .updates
                    .contains(&update_workflowstrainrequestrankcaps(vec![11, 11, 6, 6]))
            );
        };
        let mut explicit = snapshot.clone();
        let train = &mut explicit.settingsstate.workflows.train;
        train.usecompileddirectorydefaults = false;
        train.request.traincompiledpath = "/a/train.bin".into();
        train.request.valcompiledpath = "/a/val.bin".into();
        train.request.testcompiledpath = "/a/test.bin".into();
        let mut unchanged = edited(&explicit);
        explicit.revision += 1;
        explicit
            .settingsstate
            .workflows
            .train
            .overwritecompileddataset = true;
        unchanged.install(&explicit);
        assert_retained(&unchanged);
        dataset::update(
            &mut unchanged,
            dataset::Action::DataTrainSplit("/a/train.bin".into()),
        )
        .unwrap();
        assert_retained(&unchanged);
        let mut inferred = explicit.clone();
        inferred
            .settingsstate
            .workflows
            .train
            .usecompileddirectorydefaults = true;
        let mut refreshed = inferred.clone();
        refreshed.revision += 1;
        refreshed
            .settingsstate
            .workflows
            .train
            .request
            .traincompiledpath = "/derived/train.bin".into();
        refreshed
            .settingsstate
            .workflows
            .train
            .request
            .valcompiledpath = "/derived/val.bin".into();
        let mut pending = edited(&inferred);
        pending.install(&refreshed);
        assert_retained(&pending);
        input(&mut pending, "train.batch.apply", None).unwrap();
        let submitted = pending.take_request([true; 3]).unwrap();
        assert_eq!(
            submitted.updates,
            vec![
                update_workflowstrainrequestrankbatches(vec![9, 11, 5, 5]),
                update_workflowstrainrequestrankcaps(vec![10, 12, 7, 7]),
            ]
        );
        pending.settle_failure(Some(&refreshed));
        assert_retained(&pending);
        // A later successful unrelated revision cannot acknowledge rejected text.
        dataset::update(&mut pending, dataset::Action::DataOverwrite(false)).unwrap();
        pending.take_request([true; 3]).unwrap();
        refreshed.revision += 1;
        refreshed
            .settingsstate
            .workflows
            .train
            .overwritecompileddataset = false;
        pending.settle_success(&refreshed);
        assert_retained(&pending);
        pending
            .edit_fields(
                EditCadence::Debounced,
                [(
                    constraint_workflowstrainrequesttraincompiledpath().stable_field_id,
                    SettingsFieldValue::String("/b/train.bin".into()),
                )],
            )
            .unwrap();
        assert_installed(&mut pending);

        for (source, change) in [
            (
                &explicit,
                dataset::Action::DataTrainSplit("/b/train.bin".into()),
            ),
            (
                &explicit,
                dataset::Action::DataValidationSplit("/b/val.bin".into()),
            ),
            (
                &explicit,
                dataset::Action::DataTestSplit("/b/test.bin".into()),
            ),
            (&explicit, dataset::Action::DataInferSplits(true)),
            (&inferred, dataset::Action::DataInferSplits(false)),
            (&inferred, dataset::Action::DataTestSplit(String::new())),
        ] {
            let mut local = edited(source);
            dataset::update(&mut local, change).unwrap();
            let mut replacement = source.clone();
            replacement.revision += 1;
            replacement.settingsstate = local.draft.clone().unwrap();
            assert_eq!(
                replacement.settingsstate.workflows.train.compileddatasetdir,
                source.settingsstate.workflows.train.compileddatasetdir
            );
            assert_installed(&mut local);
            let mut remote = edited(source);
            remote.install(&replacement);
            assert_installed(&mut remote);
            let mut rejected = edited(source);
            input(&mut rejected, "train.batch.apply", None).unwrap();
            rejected.take_request([true; 3]).unwrap();
            rejected.settle_failure(Some(&replacement));
            assert_installed(&mut rejected);
        }
        input(&mut settings, "train.batch.counts", Some("unsaved")).unwrap();
        snapshot.settingsstate.workflows.train.request.weightspath = "another.pt".into();
        settings.install(snapshot);
        assert!(settings.worker_counts.is_none());
        let request = &mut settings.draft.as_mut().unwrap().workflows.train.request;
        request.transport = TrainingTransport::NativeMultiRank;
        request.normalization = TrainingNormalization::Global;
        assert_eq!(
            input(&mut settings, "train.batch.alternate", None).unwrap_err(),
            "Not available"
        );
    }

    #[test]
    fn source_input_settlement_precedes_source_pixel_evidence() {
        let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
        let controller = &mut fixture.controller;
        for index in [0, 1, 3, 4, 5, 8] {
            controller.driver.phase = Phase::Workflows(Step::TrainingFixturePending(index));
            controller
                .workflows
                .chart_input_delivered(&mut controller.driver);
            assert_eq!(
                controller.driver.phase,
                Phase::Workflows(Step::TrainingFixtureReady(index))
            );
        }
    }

    fn advance_workflow(
        controller: &mut Controller,
        model: &crate::view_model::ApplicationModel,
        step: Step,
        feature: FeatureId,
    ) -> usize {
        controller
            .workflows
            .advance_workflows(
                &mut controller.widgets,
                &mut controller.driver,
                step,
                model,
                &crate::view::settings::SettingsModel::default(),
                feature,
                None,
                &crate::view::router::Router::default(),
            )
            .units()
    }

    #[test]
    fn progressive_atlas_selection_requires_current_partial_graphics_membership() {
        let mut metadata = crate::view_model::test_support::validation_image_metadata();
        assert_eq!(super::progressive_tile(&metadata, 7), Some(0));
        assert_eq!(super::progressive_tile(&metadata, 8), None);
        metadata.samples[0].available = false;
        assert_eq!(super::progressive_tile(&metadata, 7), Some(1));
        metadata.samples[1].identity.generation = 6;
        assert_eq!(super::progressive_tile(&metadata, 7), None);
        metadata.samples[1].identity.generation = 7;
        metadata.detail = true;
        assert_eq!(super::progressive_tile(&metadata, 7), None);
        metadata.detail = false;
        for sample in &mut metadata.samples {
            sample.available = true;
        }
        assert_eq!(super::progressive_tile(&metadata, 7), None);
        for sample in &mut metadata.samples {
            sample.available = false;
        }
        assert_eq!(super::progressive_tile(&metadata, 7), None);
    }

    #[test]
    fn validation_waits_report_only_actual_enabled_operation_progress() {
        for enabled in [false, true] {
            let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
            let capture = super::reporting::Capture::new(enabled);
            let controller = &mut fixture.controller;
            let mut model = crate::view_model::test_support::bootstrapped();
            for (step, sequence) in [
                (Step::Validating, 1),
                (Step::Validating, 2),
                (Step::ProgressiveSettling, 3),
                (Step::ProgressiveSettling, 4),
            ] {
                controller.driver.phase = Phase::Workflows(step);
                let operation = &mut model.workflow.validation.as_mut().unwrap().operation;
                operation.active = true;
                operation.generationfrontier = 7;
                operation.progress.sequence = sequence;
                for _ in 0..2 {
                    advance_workflow(controller, &model, step, FeatureId::Validate);
                }
                let records = capture.records();
                let progress: Vec<_> = records
                    .iter()
                    .filter(|record| record.0 == "integration.workflow.operation_progress")
                    .collect();
                assert_eq!(progress.len(), usize::from(enabled));
                if enabled {
                    assert_eq!(progress[0].2, format!("{step:?}"));
                    assert_eq!(progress[0].3, [7.0, sequence as f64, 0.0, 0.0]);
                } else {
                    assert!(records.is_empty());
                    assert_eq!(controller.workflows.work_progress, None);
                }
            }
        }
    }

    #[test]
    fn logical_sample_readiness_waits_for_a_paired_graphics_receipt() {
        for step in [Step::Validating, Step::ProgressiveOpen(0)] {
            let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
            let controller = &mut fixture.controller;
            controller.driver.phase = Phase::Workflows(step);
            controller.workflows.primary_pixels[1] = true;
            let mut model = crate::view_model::test_support::bootstrapped();
            let snapshot = model.workflow.validation.as_mut().unwrap();
            snapshot.operation.active = true;
            snapshot.operation.generationfrontier = 7;
            snapshot.sampleavailable[0] = true;
            assert_eq!(
                advance_workflow(controller, &model, step, FeatureId::Validate),
                0
            );
            assert!(!controller.widgets.location_pending());
            assert_eq!(controller.driver.phase, Phase::Workflows(step));
        }
    }

    #[test]
    fn caption_patch_oracle_uses_paired_native_bounds_and_explicit_rgb() {
        let mut metadata = crate::view_model::test_support::validation_image_metadata();
        let mut gt = metadata.samples[0].labels[0].clone();
        gt.name = "人é🙂".into();
        gt.rgb.0 = [0, 255, 255];
        let mut det = gt.clone();
        det.groundtruth = false;
        det.rgb.0 = [255, 0, 0];
        metadata.samples[0].labels = vec![det, gt];
        let bounds = iced::Rectangle::with_size(iced::Size::new(512.0, 576.0));
        let receipt = super::super::probe::ProbeReceipt {
            generation: 1,
            control: crate::view::validate::samples::ATLAS_ID,
            requested_arena: (0, 0),
            surface: crate::presentation_surface::Surface {
                width: 512,
                height: 576,
                ..crate::presentation_surface::Surface::empty()
            },
            bounds,
            image: bounds,
            clip: bounds,
            scale: 1.0,
        };
        let mut patches = Vec::new();
        for stage in 0..=8 {
            (
                metadata.overlays.groundtruthlayer,
                metadata.overlays.predictionlayer,
            ) = super::layer_selection(stage);
            let content =
                crate::presentation_surface::labels::ValidationContent::new(metadata.clone());
            super::validation_caption_patches(&content, &receipt, 0, &mut patches);
            assert_eq!(patches.len(), 10);
            assert!((patches[0] - 52.2).abs() < 0.001);
            assert!((patches[1] - 40.4).abs() < 0.001);
            assert!((patches[2] - 28.5).abs() < 0.001);
            assert_eq!(patches[3], 15.0);
            assert_eq!(&patches[4..], &[0.0, 255.0, 255.0, 255.0, 0.0, 0.0]);
        }
        for detail in [false, true] {
            metadata.detail = detail;
            metadata.selected = detail.then(|| metadata.samples[0].identity.clone());
            let content =
                crate::presentation_surface::labels::ValidationContent::new(metadata.clone());
            for (scale, expected_origin) in [
                (1.0, [61.0, 41.0]),
                (1.5, [91.5, 64.35]),
                (2.0, [122.0, 88.3]),
                (4.25, [259.25, 196.075]),
                (5.25, [320.25, 243.975]),
                (12.5, [766.625, 591.25]),
                (40.0, [2594.0, 1908.5]),
            ] {
                let scaled = super::super::probe::ProbeReceipt {
                    bounds: crate::presentation_surface::physical_bounds(bounds, scale),
                    image: crate::presentation_surface::physical_bounds(bounds, scale),
                    clip: crate::presentation_surface::physical_bounds(
                        iced::Rectangle {
                            x: 60.0,
                            y: 40.0,
                            width: 100.0,
                            height: 100.0,
                        },
                        scale,
                    ),
                    scale,
                    ..receipt.clone()
                };
                super::validation_caption_patches(&content, &scaled, 0, &mut patches);
                assert_eq!(patches.len(), 10);
                let factor = f64::from(scale);
                let expected = [
                    expected_origin[0],
                    expected_origin[1],
                    (19.7 * factor).min(128.0),
                    15.0,
                ];
                for (actual, expected) in patches[..4].iter().zip(expected) {
                    assert!((*actual - expected).abs() < 0.001);
                    assert!(actual.is_finite());
                }
                assert!(patches[2] <= 128.0 && patches[3] <= 15.0);
                assert!((patches[0] + patches[2]).floor() - patches[0].ceil() >= 3.0);
                assert!((patches[1] + patches[3]).floor() - patches[1].ceil() >= 3.0);
                // Independently known Unicode paragraph region: x=54.2..78.7,
                // vertical center y=47.9, before viewport scaling. Its center
                // must survive both physical capping and browser rounding.
                let target = [66.45 * factor, 47.9 * factor];
                for axis in 0..2 {
                    assert!(patches[axis].ceil() <= target[axis]);
                    assert!(target[axis] < (patches[axis] + patches[axis + 2]).floor());
                }
                assert!(patches[0] >= 61.0 * factor - 0.001);
                assert!(patches[1] >= 41.0 * factor - 0.001);
                assert!(patches[0] + patches[2] <= 80.7 * factor + 0.001);
                assert!(patches[1] + patches[3] <= 56.4 * factor + 0.001);
                assert_eq!(&patches[4..], &[0.0, 255.0, 255.0, 255.0, 0.0, 0.0]);
                for clip in [
                    iced::Rectangle {
                        x: 52.0,
                        y: 38.0,
                        width: 8.0,
                        height: 30.0,
                    },
                    iced::Rectangle {
                        x: 50.0,
                        y: 39.0,
                        width: 40.0,
                        height: 6.0,
                    },
                ] {
                    let excluded = super::super::probe::ProbeReceipt {
                        clip: crate::presentation_surface::physical_bounds(clip, scale),
                        ..scaled.clone()
                    };
                    super::validation_caption_patches(&content, &excluded, 0, &mut patches);
                    assert!(
                        patches.is_empty(),
                        "clip excludes the horizontal or vertical glyph target"
                    );
                }
            }
            for scale in [0.0, -1.0, f32::NAN, f32::INFINITY] {
                let invalid = super::super::probe::ProbeReceipt {
                    scale,
                    ..receipt.clone()
                };
                super::validation_caption_patches(&content, &invalid, 0, &mut patches);
                assert!(patches.is_empty());
            }
        }
        metadata.detail = false;
        for name in ["", "   "] {
            let mut blank = metadata.clone();
            blank.samples[0].labels[1].name = name.into();
            let content = crate::presentation_surface::labels::ValidationContent::new(blank);
            super::validation_caption_patches(&content, &receipt, 0, &mut patches);
            assert!(
                patches.is_empty(),
                "a blank GT paragraph has no glyph target"
            );
        }
        let content = crate::presentation_surface::labels::ValidationContent::new(metadata);
        super::validation_caption_patches(&content, &receipt, 5, &mut patches);
        assert!(patches.is_empty());
        super::validation_caption_patches(&content, &receipt, u8::MAX, &mut patches);
        assert!(patches.is_empty());
    }

    #[test]
    fn validation_controls_wait_for_the_sample_selection_reply() {
        for step in [
            Step::OpenSample,
            Step::ProgressiveClose,
            Step::HideBoxes,
            Step::ValidationLayer(true, 1),
            Step::CloseSample,
        ] {
            let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
            let controller = &mut fixture.controller;
            controller.driver.phase = Phase::Workflows(step);
            let mut model = crate::view_model::test_support::bootstrapped();
            model.workflow.validation.as_mut().unwrap().detail = true;
            let pending = model
                .begin_intent(crate::generated::ApplicationIntentEndpoint::ValidationSelectSample)
                .unwrap();
            assert_eq!(
                advance_workflow(controller, &model, step, FeatureId::Validate),
                0
            );
            assert!(!controller.widgets.location_pending());
            model.abandon_intent(pending);
            assert!(advance_workflow(controller, &model, step, FeatureId::Validate) > 0);
        }
    }

    #[test]
    fn active_primary_reveal_yields_to_rendering_until_native_progress_changes() {
        for (feature, step) in [
            (FeatureId::Train, Step::Training),
            (FeatureId::Export, Step::Exporting),
        ] {
            let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
            let controller = &mut fixture.controller;
            controller.driver.phase = Phase::Workflows(step);
            let mut model = crate::view_model::test_support::bootstrapped();
            let operation = match feature {
                FeatureId::Train => &mut model.workflow.training.as_mut().unwrap().local,
                _ => model.workflow.export.as_mut().unwrap(),
            };
            operation.active = true;
            assert!(advance_workflow(controller, &model, step, feature) > 0);
            controller.widgets.location_completed();
            assert_eq!(advance_workflow(controller, &model, step, feature), 0);
            assert_eq!(advance_workflow(controller, &model, step, feature), 0);
            let operation = match feature {
                FeatureId::Train => &mut model.workflow.training.as_mut().unwrap().local,
                _ => model.workflow.export.as_mut().unwrap(),
            };
            operation.progress.sequence += 1;
            assert!(advance_workflow(controller, &model, step, feature) > 0);
        }
    }

    #[test]
    fn page_navigation_waits_for_verified_idle_primary_pixels() {
        let mut fixture = crate::integration_control::ProbeFixture::new("");
        let controller = &mut fixture.controller;
        controller.driver.phase = Phase::PagePrimary(FeatureId::Validate);
        let model = crate::view_model::test_support::bootstrapped();
        let settings = crate::view::settings::SettingsModel::default();
        let advance = |controller: &mut Controller| {
            controller
                .lifecycle
                .advance_lifecycle(
                    &mut controller.driver,
                    &mut controller.widgets,
                    &model,
                    &settings,
                    1.0,
                    FeatureId::Validate,
                )
                .units()
        };
        assert!(advance(controller) > 0);
        let _ = controller.update_location(
            "validate.primary".into(),
            iced::Rectangle {
                x: 10.0,
                y: 10.0,
                width: 200.0,
                height: 48.0,
            },
            None,
        );
        assert_eq!(
            controller.driver.phase,
            Phase::AwaitPagePrimary(FeatureId::Validate)
        );
        assert_eq!(advance(controller), 0);
        let completion = |control: &str, active| Message::Scoped {
            generation: controller.driver.generation,
            receipt: None,
            message: Box::new(Message::PrimaryActionPixels {
                control: control.into(),
                active,
                token: 1,
            }),
        };
        let active = completion("validate.primary", true);
        let other = completion("train.primary", false);
        let idle = completion("validate.primary", false);
        let _ = controller.update(active);
        let _ = controller.update(other);
        assert_eq!(advance(controller), 0);
        let _ = controller.update(idle);
        let _ = advance(controller);
        assert_eq!(
            controller.driver.phase,
            Phase::PageNavigation(FeatureId::Predict)
        );
    }

    #[test]
    fn export_stop_requires_current_active_primary_canvas_completion() {
        let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
        let controller = &mut fixture.controller;
        controller.driver.phase = Phase::Workflows(Step::Exporting);
        let generation = controller.driver.generation;
        let completion = |generation, active| Message::Scoped {
            generation,
            receipt: None,
            message: Box::new(Message::PrimaryActionPixels {
                control: "export.primary".into(),
                active,
                token: 1,
            }),
        };
        let _ = controller.update(completion(generation.wrapping_sub(1), true));
        assert!(!controller.workflows.export_pixels);
        let _ = controller.update(completion(generation, false));
        assert!(!controller.workflows.export_pixels);
        let _ = controller.update(completion(generation, true));
        assert!(controller.workflows.export_pixels);
    }

    #[test]
    fn primary_measurement_tasks_belong_to_the_current_enabled_scenario() {
        let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
        let controller = &mut fixture.controller;
        controller.driver.phase = Phase::Workflows(Step::Exporting);
        let generation = controller.driver.generation;
        let request = |generation| Message::Scoped {
            generation,
            receipt: None,
            message: Box::new(Message::PrimaryActionMeasure {
                control: "export.primary".into(),
                token: 1,
            }),
        };
        let _ = controller.update(request(generation.wrapping_sub(1)));
        assert!(
            controller
                .driver
                .reporting
                .primary_measurements(generation)
                .is_none()
        );
        let _ = controller.update(request(generation));
        assert!(
            controller
                .driver
                .reporting
                .primary_measurements(generation)
                .is_some()
        );
        assert!(
            controller
                .driver
                .reporting
                .primary_measurements(generation)
                .is_none()
        );
        crate::integration_control::initialize_reporting(false, false);
        let _ = controller.update(request(generation));
        assert!(
            controller
                .driver
                .reporting
                .primary_measurements(generation)
                .is_none()
        );
        assert!(
            !crate::integration_control::reporting::primary_action_current("export.primary", 1)
        );
    }

    #[test]
    fn chart_input_completion_requires_current_scenario_and_successful_settlement() {
        let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
        let controller = &mut fixture.controller;
        controller.driver.phase = Phase::Workflows(Step::ChartPanPending);
        let completion = |generation, delivered| Message::Scoped {
            generation,
            receipt: None,
            message: Box::new(Message::ChartInputDelivered(delivered)),
        };
        let generation = controller.driver.generation;
        let _ = controller.update(completion(generation.wrapping_sub(1), true));
        assert_eq!(
            controller.driver.phase,
            Phase::Workflows(Step::ChartPanPending)
        );
        let _ = controller.update(completion(generation, true));
        assert_eq!(controller.driver.phase, Phase::Workflows(Step::ChartPanned));
        controller.driver.phase = Phase::Workflows(Step::ChartWheelSettling(1, true));
        let _ = controller.update(completion(generation, true));
        assert_eq!(
            controller.driver.phase,
            Phase::Workflows(Step::ChartScrolled(1, true))
        );
        controller.driver.phase = Phase::Workflows(Step::ChartLegendPending);
        let _ = controller.update(completion(generation, false));
        assert_eq!(controller.driver.phase, Phase::Failed);
    }

    #[test]
    fn workflow_input_delivery_retains_scenario_and_stage_ownership() {
        let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
        let controller = &mut fixture.controller;
        controller.driver.phase = Phase::Workflows(Step::ConfidenceReady(0));
        let generation = controller.driver.generation;
        let delivered = |generation, stage, success| Message::Scoped {
            generation,
            receipt: None,
            message: Box::new(Message::ConfidenceInputDelivered(stage, success)),
        };
        let _ = controller.update(delivered(generation.wrapping_sub(1), 0, true));
        let _ = controller.update(delivered(generation, 1, true));
        assert!(!controller.workflows.confidence_delivered);
        let _ = controller.update(delivered(generation, 0, true));
        assert!(controller.workflows.confidence_delivered);
        assert_eq!(
            controller.driver.phase,
            Phase::Workflows(Step::ConfidenceReady(0))
        );
        let _ = controller.update(delivered(generation, 0, false));
        assert_eq!(controller.driver.phase, Phase::Failed);

        use super::live_screen::{Check, Stage};
        let pending = Phase::Workflows(Step::Screen(Stage::FieldPending(Check::Width)));
        let screen = |generation, check, success| Message::Scoped {
            generation,
            receipt: None,
            message: Box::new(Message::ScreenInputDelivered(check, success)),
        };
        controller.driver.phase = pending.clone();
        let _ = controller.update(screen(generation.wrapping_sub(1), Check::Width, true));
        let _ = controller.update(screen(generation, Check::Typed, true));
        assert_eq!(controller.driver.phase, pending);
        let _ = controller.update(screen(generation, Check::Width, true));
        assert_eq!(
            controller.driver.phase,
            Phase::Workflows(Step::Screen(Stage::Reveal(Check::Width)))
        );
        controller.driver.phase = pending;
        let _ = controller.update(screen(generation, Check::Width, false));
        assert_eq!(controller.driver.phase, Phase::Failed);

        use super::keypoints::Stage as CameraStage;
        let camera = |stage| Phase::Workflows(Step::Keypoints(stage));
        let camera_pending = camera(CameraStage::CameraCropWidthPending);
        let centered = camera(CameraStage::CenterCameraCrop);
        for (stage, owner, success, expected) in [
            (
                CameraStage::CameraCropWidth,
                generation,
                true,
                camera(CameraStage::CameraCropWidth),
            ),
            (
                CameraStage::CameraCropWidthPending,
                generation.wrapping_sub(1),
                true,
                camera_pending.clone(),
            ),
            (
                CameraStage::CameraCropWidthPending,
                generation,
                true,
                centered.clone(),
            ),
            (CameraStage::CenterCameraCrop, generation, false, centered),
            (
                CameraStage::CameraCropWidthPending,
                generation,
                false,
                Phase::Failed,
            ),
        ] {
            controller.driver.phase = camera(stage);
            let _ = controller.update(Message::Scoped {
                generation: owner,
                receipt: None,
                message: Box::new(Message::CameraCropInputDelivered(success)),
            });
            assert_eq!(controller.driver.phase, expected);
        }

        let pending = Phase::Workflows(Step::Screen(Stage::Settling(Check::Initial)));
        let settled = |generation, check, success| Message::Scoped {
            generation,
            receipt: None,
            message: Box::new(Message::ScreenSettled(check, success)),
        };
        controller.driver.phase = pending.clone();
        let _ = controller.update(settled(generation.wrapping_sub(1), Check::Initial, true));
        let _ = controller.update(settled(generation, Check::Moved, true));
        assert_eq!(controller.driver.phase, pending);
        let _ = controller.update(settled(generation, Check::Initial, true));
        let sampled = Phase::Workflows(Step::Screen(Stage::Sample(Check::Initial)));
        assert_eq!(controller.driver.phase, sampled);
        let _ = controller.update(settled(generation, Check::Initial, false));
        assert_eq!(controller.driver.phase, sampled);
        controller.driver.phase = pending;
        let _ = controller.update(settled(generation, Check::Initial, false));
        assert_eq!(controller.driver.phase, Phase::Failed);
    }

    #[test]
    fn workflow_completion_requires_current_nonempty_canvas_evidence() {
        for scratch in [false, true] {
            let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
            let controller = &mut fixture.controller;
            let awaiting = Phase::Workflows(if scratch {
                Step::Scratch(super::scratch::Stage::AwaitPixels(0, 0))
            } else {
                Step::AwaitPixels(Picture::Narrow, 0)
            });
            controller.driver.phase = awaiting.clone();
            let capture = |generation, index, outcome| Message::Scoped {
                generation,
                receipt: None,
                message: Box::new(if scratch {
                    Message::ScratchPixels {
                        stage: 0,
                        index,
                        outcome,
                    }
                } else {
                    Message::WorkflowPixels {
                        picture: Picture::Narrow,
                        index,
                        outcome,
                    }
                }),
            };
            let _ = controller.update(capture(
                controller.driver.generation.wrapping_sub(1),
                0,
                ProbeOutcome::Observed(256, 256),
            ));
            assert_eq!(controller.driver.phase, awaiting);
            let _ = controller.update(capture(
                controller.driver.generation,
                1,
                ProbeOutcome::Observed(256, 256),
            ));
            assert_eq!(controller.driver.phase, awaiting);
            let _ = controller.update(capture(
                controller.driver.generation,
                0,
                ProbeOutcome::Observed(256, 0),
            ));
            assert_eq!(controller.driver.phase, Phase::Failed);
        }
    }

    fn capture_training(controller: &mut Controller) -> crate::view_model::ApplicationModel {
        let mut model = crate::view_model::test_support::bootstrapped();
        let train = model.workflow.training.as_mut().unwrap();
        train.local.active = true;
        train.local.generationfrontier = 7;
        train.local.progress.sequence = 1;
        let mut record = crate::view::metrics::tests::record();
        record.progress.completedimages = 10;
        train.metrics = Some(record);
        controller.workflows.primary_pixels[0] = true;
        controller.driver.phase = Phase::Workflows(Step::Training);
        advance_workflow(controller, &model, Step::Training, FeatureId::Train);
        assert_eq!(
            controller.driver.phase,
            Phase::Workflows(Step::TrainingResize)
        );
        advance_workflow(controller, &model, Step::TrainingResize, FeatureId::Train);
        assert_eq!(
            controller.driver.phase,
            Phase::Workflows(Step::Pixels(Picture::Progress, 0))
        );
        model
    }

    fn locate_bar(controller: &mut Controller, bounds: iced::Rectangle) {
        assert!(controller.widgets.location_pending());
        let _ = controller.update(Message::Scoped {
            generation: controller.driver.generation,
            receipt: None,
            message: Box::new(Message::Located {
                input_area: None,
                control: super::BAR_ID.into(),
                bounds,
            }),
        });
    }

    fn bar_pixels(generation: u64, index: u8, outcome: ProbeOutcome) -> Message {
        Message::Scoped {
            generation,
            receipt: None,
            message: Box::new(Message::WorkflowPixels {
                picture: Picture::Progress,
                index,
                outcome,
            }),
        }
    }

    #[test]
    fn progress_capture_rejects_changed_passes_and_counts_without_accepting_blank_pixels() {
        for change in 0..10 {
            let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
            let controller = &mut fixture.controller;
            let mut model = capture_training(controller);
            advance_workflow(
                controller,
                &model,
                Step::Pixels(Picture::Progress, 0),
                FeatureId::Train,
            );
            locate_bar(controller, fixture.bounds);
            let awaiting = Step::AwaitPixels(Picture::Progress, 0);
            assert_eq!(controller.driver.phase, Phase::Workflows(awaiting));
            let train = model.workflow.training.as_mut().unwrap();
            let record = train.metrics.as_mut().unwrap();
            match change {
                1 => record.progress.phase = crate::generated::TrainingPhase::Validate,
                2 => record.progress.completedimages += 1,
                3 => record.progress.modelid += 1,
                4 => record.evaluatedweights = crate::generated::EvaluatedWeights::Ema,
                5 => train.local.active = false,
                6 => train.local.generationfrontier += 1,
                7 => {
                    train.local.terminal.outcome =
                        crate::generated::ComputeOperationOutcome::CancellationRequested
                }
                8 => record.sequence += 1,
                9 => record.progress.elapsedseconds += 1.0,
                _ => {}
            }
            advance_workflow(controller, &model, awaiting, FeatureId::Train);
            assert_eq!(controller.driver.phase, Phase::Workflows(awaiting));
            let _ = controller.update(bar_pixels(
                controller.driver.generation,
                0,
                ProbeOutcome::Observed(256, 0),
            ));
            assert_eq!(
                controller.driver.phase,
                if change == 0 {
                    Phase::Failed
                } else {
                    Phase::Workflows(Step::Training)
                }
            );
        }
    }

    #[test]
    fn retained_progress_remeasures_after_theme_changes_and_bounds_retries_are_bounded() {
        for recover in [true, false] {
            let mut fixture = crate::integration_control::ProbeFixture::new("workflows");
            let capture = super::reporting::Capture::new(true);
            let controller = &mut fixture.controller;
            let mut model = capture_training(controller);
            model.workflow.training = None;
            let generation = controller.driver.generation;
            let pixels = Phase::Workflows(Step::Pixels(Picture::Progress, 4));
            let awaiting = Phase::Workflows(Step::AwaitPixels(Picture::Progress, 4));
            let verify = Phase::Workflows(Step::VerifyProgress(4));
            controller.driver.phase = pixels.clone();
            let mut settings = crate::view::settings::installed_settings_model();
            let mut advance = |controller: &mut Controller, dark| {
                settings.draft.as_mut().unwrap().ui.darkmode = dark;
                let Phase::Workflows(step) = controller.driver.phase else {
                    panic!("expected workflow")
                };
                let _ = controller.workflows.advance_workflows(
                    &mut controller.widgets,
                    &mut controller.driver,
                    step,
                    &model,
                    &settings,
                    FeatureId::Train,
                    None,
                    &crate::view::router::Router::default(),
                );
            };
            let old = iced::Rectangle {
                width: 200.0,
                height: 12.0,
                ..Default::default()
            };
            let fresh = iced::Rectangle {
                x: 8.0,
                width: 160.0,
                ..old
            };
            advance(controller, true); // Mount the retained card.
            advance(controller, true);
            locate_bar(controller, old);
            assert_eq!(controller.driver.phase, awaiting);
            advance(controller, false);
            advance(controller, recover);
            let _ = controller.update(bar_pixels(
                generation - 1,
                4,
                ProbeOutcome::Observed(200, 50),
            ));
            assert_eq!(controller.driver.phase, awaiting);
            assert!(!controller.widgets.location_pending());
            let _ = controller.update(bar_pixels(generation, 4, ProbeOutcome::Observed(200, 50)));
            assert_eq!(controller.driver.phase, pixels);
            assert!(
                !capture
                    .records()
                    .iter()
                    .any(|r| r.0 == "integration.workflow.progress")
            );

            if recover {
                for final_bounds in [old, fresh] {
                    advance(controller, true);
                    advance(controller, true);
                    locate_bar(controller, fresh);
                    assert_eq!(controller.driver.phase, awaiting);
                    let _ = controller.update(bar_pixels(
                        generation,
                        4,
                        ProbeOutcome::Observed(160, 40),
                    ));
                    assert_eq!(controller.driver.phase, verify);
                    advance(controller, true);
                    locate_bar(controller, final_bounds);
                    assert_eq!(
                        controller.driver.phase,
                        if final_bounds == old {
                            pixels.clone()
                        } else {
                            Phase::Workflows(Step::Pixels(Picture::Progress, 5))
                        }
                    );
                }
                let records: Vec<_> = capture
                    .records()
                    .into_iter()
                    .filter(|r| r.0 == "integration.workflow.progress")
                    .collect();
                assert_eq!(records.len(), 1);
                assert_eq!(records[0].3, [10.0, 40.0, 160.0, 40.0]);
            } else {
                for _ in 0..32 {
                    assert_eq!(controller.driver.phase, pixels);
                    advance(controller, false);
                    advance(controller, false);
                    locate_bar(controller, fresh);
                }
                assert_eq!(controller.driver.phase, Phase::Failed);
                assert_eq!(
                    controller.driver.failure,
                    "Training progress capture remained invalidated"
                );
                assert!(
                    !capture
                        .records()
                        .iter()
                        .any(|r| r.0 == "integration.workflow.progress")
                );
            }
        }
    }
}

impl State {
    /// Allow another lookup after the saving controls have been redrawn.
    pub(super) fn redraw(&mut self, driver: &Driver) {
        if matches!(driver.phase, Phase::Workflows(Step::SavingControl(_))) {
            self.saving_redraw_ready = true;
        }
    }

    /// Accept matching confidence delivery or fail before inspecting settled settings.
    #[cfg(any(target_arch = "wasm32", test))]
    pub(super) fn confidence_input_delivered(
        &mut self,
        driver: &mut Driver,
        stage: u8,
        delivered: bool,
    ) {
        if driver.phase != Phase::Workflows(Step::ConfidenceReady(stage)) {
            return;
        }
        if delivered {
            self.confidence_delivered = true;
        } else {
            driver.fail("Validation confidence input was not delivered");
        }
    }

    /// Advance a pending chart wheel case to presentation settlement.
    pub(super) fn wheel_delivered(&mut self, driver: &mut Driver) {
        if let Phase::Workflows(Step::ChartWheelPending(index, expanded)) = driver.phase {
            driver.phase = Phase::Workflows(Step::ChartWheelSettle(index, expanded));
        }
    }

    /// Resume the waiting source, legend, pan or layout check after browser input.
    pub(super) fn chart_input_delivered(&mut self, driver: &mut Driver) {
        let Phase::Workflows(step) = driver.phase else {
            return;
        };
        let next = match step {
            Step::TrainingFixtureSelectorPending => Step::TrainingFixture(0),
            Step::TrainingFixturePending(index) => Step::TrainingFixtureReady(index),
            Step::ChartLegendPending => Step::ChartLegendChanged,
            Step::ChartPanPending => Step::ChartPanned,
            Step::ChartSettlePending(retention) => Step::ChartRetained(retention),
            Step::ChartWheelSettling(index, expanded) => Step::ChartScrolled(index, expanded),
            _ => return,
        };
        driver.phase = Phase::Workflows(next);
    }

    /// Fail if the chart baseline is missing or its ranges or legend changed unexpectedly.
    fn retained(
        &self,
        driver: &mut Driver,
        view: &crate::view::metrics::ChartView,
        stage: &str,
    ) -> bool {
        let Some(expected) = &self.chart_view else {
            driver.fail("Missing chart view baseline");
            return false;
        };
        if view.ranges != expected.ranges || view.legend_collapsed != expected.legend_collapsed {
            driver.fail(&format!("Chart camera or legend changed during {stage}"));
            return false;
        }
        reporting::chart_view(stage, view);
        true
    }

    /// Validate the current tile page and remember performance locations before choosing the next
    /// page.
    pub(super) fn chart_grid_measured(
        &mut self,
        driver: &mut Driver,
        mut grid: chart_grid::Observation,
    ) {
        let Phase::Workflows(Step::ChartGrid(selection, page, first)) = driver.phase else {
            return;
        };
        let expected = selection.expected();
        reporting::emit(|sink| {
            let stage = format!("{selection:?} page {page}");
            let record = |id: &str, bounds: Rectangle| {
                sink.record(
                    "integration.chart_grid",
                    id,
                    &stage,
                    [bounds.x, bounds.y, bounds.width, bounds.height].map(f64::from),
                )
            };
            record("train.metrics.plot", grid.plot);
            for (id, tile) in &grid.tiles {
                record(id, *tile);
            }
        });
        if let Err(error) = grid.check(&expected[first..], page) {
            driver.fail(&error);
            return;
        }
        let end = first + grid.tiles.len();
        let more = end < expected.len();
        if (more || page > 0) && !grid.pages.contains(&page)
            || more != grid.pages.contains(&(page + 1))
        {
            driver.fail("Chart page controls disagree with the measured chart selection");
            return;
        }
        self.chart_page = page;
        for (offset, (_, tile)) in grid.tiles.iter().enumerate() {
            if selection == ChartSelection::Expanded {
                completed(
                    "chart_expanded",
                    [tile.width as f64, tile.height as f64, 0.0, 0.0],
                );
                continue;
            }
            let index = first + offset;
            let tag = if selection == ChartSelection::All {
                "all_chart_tile"
            } else {
                "chart_tile"
            };
            completed(
                &format!("{tag}_{index}"),
                [index as f64, tile.width as f64, tile.height as f64, 0.0],
            );
            if let Some(slot) = chart_grid::PERFORMANCE
                .iter()
                .position(|chart| *chart == expected[index])
            {
                self.performance_pages[slot] = Some(page);
            }
        }
        driver.phase = Phase::Workflows(if more {
            Step::ChartNextPage(selection, page + 1, end)
        } else {
            match selection {
                ChartSelection::Defaults => Step::ChartFirstPage,
                ChartSelection::All => Step::PerformancePage(0),
                ChartSelection::Expanded => Step::ChartSettle(Retention::Expanded),
            }
        });
    }

    /// Choose the panned plot, legend or title as the wheel target for this case.
    fn chart_wheel_control(&self, index: u8, expanded: bool) -> String {
        let view = self.chart_view.as_ref().expect("panned chart");
        // In the grid, test both line and pixel deltas over the actual plot,
        // legend toggle and title. Only the expanded plot can zoom.
        match index % 3 {
            1 if !expanded => view.legend_control.clone(),
            2 if !expanded => "train.metrics.expand.Loss".into(),
            _ => view.plot_area_control.clone(),
        }
    }

    /// Remember active button evidence and release export cancellation only during its running
    /// step.
    pub(super) fn primary_action_pixels(&mut self, driver: &Driver, control: &str, active: bool) {
        if !active {
            return;
        }
        for (index, feature) in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
        ]
        .into_iter()
        .enumerate()
        {
            if control == primary(feature) {
                self.primary_pixels[index] = true;
            }
        }
        if driver.phase == Phase::Workflows(Step::Exporting)
            && control == primary(FeatureId::Export)
        {
            self.export_pixels = true;
        }
    }

    /// Enter a workflow step and schedule the next driver advance.
    pub(super) fn workflow_step(&mut self, driver: &mut Driver, step: Step) -> Task<RootMessage> {
        driver.advance_to(Phase::Workflows(step))
    }
    /// Measure the current step's control, respecting standalone fixtures and page-specific
    /// scrolling.
    pub(super) fn workflow_control(
        &mut self,
        widgets: &mut widget_ops::RevealState,
        driver: &mut Driver,
        control: impl Into<String>,
    ) -> Task<RootMessage> {
        if !widgets.begin_location() {
            return Task::none();
        }
        let control = control.into();
        if self.source_fixture.is_some()
            || matches!(
                driver.phase,
                Phase::Workflows(Step::VerifyProgress(_) | Step::Pixels(Picture::Progress, 2..))
            )
            || matches!(
                driver.phase,
                Phase::Workflows(
                    Step::Train
                        | Step::LeaveTrain
                        | Step::ReturnTrain
                        | Step::ChartLeave
                        | Step::ChartReturn
                        | Step::Validate
                        | Step::PrepareExplore
                        | Step::OpenGallery
                        | Step::Explore
                        | Step::Pixels(Picture::Gallery, _)
                        | Step::Predict
                        | Step::Export
                        | Step::ExportReturn
                        | Step::Theme
                        | Step::NoImageWorkspace
                        | Step::TrainAspect
                        | Step::NoValidationAspect
                )
            )
        {
            // The standalone source fixture has no page scroll containers.
            // Navigation and Explore use their own layout/scroll owners;
            // absent-control checks also need the unmodified tree result.
            locate(control, driver.generation)
        } else {
            reveal_control(control, driver.generation, AnnotationReveal::Control)
        }
    }
    /// Route keypoint and progress results separately and allow up to 32 retries when other
    /// workflow samples are invalidated.
    pub(super) fn workflow_pixels(
        &mut self,
        driver: &mut Driver,
        picture: Picture,
        index: u8,
        outcome: ProbeOutcome,
    ) {
        if picture == Picture::Keypoints {
            self.keypoints.pixels(driver, outcome);
            return;
        }
        if driver.phase != Phase::Workflows(Step::AwaitPixels(picture, index)) {
            return;
        }
        if picture == Picture::Progress {
            self.progress.pixels(driver, index, outcome);
            return;
        }
        match outcome {
            ProbeOutcome::Invalidated if self.pixel_attempts < 32 => {
                self.pixel_attempts += 1;
                driver.phase = Phase::Workflows(Step::Pixels(picture, index));
            }
            ProbeOutcome::Observed(sampled, visible) if sampled > 0 && visible >= 12 => {
                self.pixel_attempts = 0;
                if !matches!(picture, Picture::Gallery | Picture::Confidence | Picture::Sources) {
                    reporting::record!(
                        "integration.workflow.pixels",
                        &picture.control(index),
                        picture.name(),
                        [
                            self.pixel_source,
                            self.pixel_presentation,
                            u64::from(sampled),
                            u64::from(visible),
                        ],
                    );
                }
                if picture == Picture::Sources {
                    let Some(fixture) = &self.source_fixture else { driver.fail("Missing training source fixture"); return; };
                    let Some((source, sequence, dropped, observation)) = fixture.metrics.retained_source_facts() else { driver.fail("Training fixture lost retained observations"); return; };
                    if dropped != 7 { driver.fail("Training fixture changed current drop facts"); return; }
                    let (saved, generation, cursor) = fixture.metrics.retained_run_facts();
                    reporting::record!("integration.training_source_run", "train.metrics.plot", "retained-pixels",
                        [f64::from(index), if saved { 1.0 } else { 0.0 }, generation as f64, cursor.unwrap_or(0) as f64]);
                    reporting::record!("integration.training_sources", "train.metrics.plot", "retained-pixels",
                        [f64::from(index), source.modelid as f64, sequence as f64, observation as f64]);
                }
                if picture == Picture::Performance {
                    completed(&format!("performance_chart_{index}"), [index as f64, sampled as f64, visible as f64, 0.0]);
                }
                if picture == Picture::Validation && self.restoration_pixels {
                    reporting::record!(
                        "integration.validation_restored_tile", &picture.control(index), "pixels",
                        [self.confidence_generation as f64, index as f64,
                         sampled as f64, visible as f64],
                    );
                }
                driver.phase = Phase::Workflows(match picture {
                    Picture::Keypoints => unreachable!("keypoints owns its completion"),
                    Picture::Confidence if index < 8 => Step::ConfidenceEdit(index + 1),
                    Picture::Confidence => Step::ConfidenceLayer(true),
                    Picture::Progress => unreachable!(),
                    Picture::Train => Step::TrainingFixtureSelector,
                    Picture::Performance => Step::PerformanceBack(index),
                    Picture::Sources if index == 6 => Step::Pixels(Picture::Progress, 2),
                    Picture::Sources if index < 9 => Step::TrainingFixture(index + 1),
                    Picture::Sources => { self.source_fixture = None; Step::NoImageWorkspace },
                    Picture::Validation if index < 5 => Step::Pixels(picture, index + 1),
                    Picture::Validation if self.restoration_pixels => {
                        self.restoration_pixels = false;
                        Step::ConfidenceEdit(0)
                    },
                    Picture::Validation if self.validation_layer < 8 => Step::ValidationLayer(false, self.validation_layer + 1),
                    Picture::Validation => { self.validation_layer = 0; Step::OpenSample },
                    Picture::Detail if self.validation_layer < 8 => Step::ValidationLayer(true, self.validation_layer + 1),
                    Picture::Detail if self.validation_original < 2 => Step::ValidationOriginal,
                    Picture::Detail => Step::CloseSample,
                    Picture::Gallery => Step::Predict,
                    Picture::Compiled => Step::Source(SourceKind::SingleImage),
                    Picture::Image => Step::Source(SourceKind::VideoFile),
                    Picture::Video => Step::Restart,
                    Picture::Stop => Step::Export,
                    Picture::Theme => Step::Pixels(Picture::Progress, 4),
                    Picture::Narrow => Step::Pixels(Picture::Progress, 6),
                });
            }
            _ => driver.fail(&format!(
                "Workflow {picture:?} canvas did not contain its expected rendered content: {outcome:?}"
            )),
        }
    }
    /// Use measured geometry to check visibility, dispatch input or arm a browser sample.
    pub(super) fn workflow_located(
        &mut self,
        driver: &mut Driver,
        control: &str,
        bounds: Rectangle,
        target: Rectangle,
    ) {
        let Phase::Workflows(step) = driver.phase else {
            return;
        };
        if let Step::Review(stage) = step {
            self.review.located(driver, stage, control, target);
            return;
        }
        if let Step::Screen(stage) = step {
            self.screen.located(driver, stage, control, target);
            return;
        }
        if let Step::Scratch(stage) = step {
            self.scratch.located(
                driver,
                stage,
                control,
                if matches!(stage, scratch::Stage::Pixels(..)) {
                    bounds
                } else {
                    target
                },
            );
            return;
        }
        if let Step::Keypoints(stage) = step {
            self.keypoints.located(driver, stage, control, target);
            return;
        }
        if let Step::Pixels(Picture::Progress, index) = step
            && !self.progress.begin_read(driver, index, control, bounds)
        {
            return;
        }
        if let Step::VerifyProgress(index) = step {
            if !self.progress.verify(driver, index, control, bounds, || {
                self.source_fixture
                    .as_ref()
                    .is_some_and(|f| f.metrics.retained_run_facts().0)
            }) {
                return;
            }
            driver.phase = Phase::Workflows(match index {
                0 => {
                    #[cfg(target_arch = "wasm32")]
                    super::restore_canvas_size_js();
                    Step::LeaveTrain
                }
                1 => {
                    self.validation_bar_seen = true;
                    Step::Trained
                }
                2 | 4 | 6 => Step::Pixels(Picture::Progress, index + 1),
                3 => Step::TrainingFixture(7),
                5 => Step::Narrow,
                _ => {
                    completed("narrow", [f64::from(self.narrow_scale), 0.0, 0.0, 0.0]);
                    driver.phase = Phase::Complete;
                    return;
                }
            });
            return;
        }
        if matches!(step, Step::NoImageWorkspace | Step::NoValidationAspect) {
            if bounds.width > 0.0 || bounds.height > 0.0 {
                driver.fail("Workflow still exposes a removed image workspace or aspect selector");
                return;
            }
            driver.phase = Phase::Workflows(match step {
                Step::NoImageWorkspace => Step::TrainAspect,
                _ => Step::Pixels(Picture::Validation, 0),
            });
            return;
        }
        if let Step::SourceFields(kind, field, browse) = step {
            if (bounds.width > 0.0 && bounds.height > 0.0) != (kind == PREDICTION_SOURCES[field].0)
            {
                driver.fail("Prediction must show only the selected path editor and browse target");
                return;
            }
            driver.phase = Phase::Workflows(if !browse {
                Step::SourceFields(kind, field, true)
            } else if field + 1 < PREDICTION_SOURCES.len() {
                Step::SourceFields(kind, field + 1, false)
            } else {
                Step::SourceOptions(kind)
            });
            return;
        }
        if step == Step::ChartAbsent {
            if bounds.width > 0.0 || bounds.height > 0.0 {
                driver.fail("Hidden chart remains mounted in the rendered dashboard");
            } else {
                driver.phase = Phase::Workflows(Step::ChartShow);
            }
            return;
        }
        if matches!(step, Step::TrainAspect) {
            if bounds.width <= 0.0 || bounds.height <= 0.0 {
                driver.fail("Train workspace aspect selector is missing");
            } else {
                driver.phase = Phase::Workflows(Step::ChartPlot(ChartSelection::Defaults, 0, 0));
            }
            return;
        }
        if bounds.width <= 0.0 || bounds.height <= 0.0 {
            if matches!(
                step,
                Step::SavingControl(_) | Step::ResizeMethod(_) | Step::ExploreTransfer(0)
            ) {
                // A newly opened disclosure exposes only its current clip.
                // The next redraw retries discovery; the phase deadline stays armed.
                return;
            }
            driver.fail(&format!(
                "Workflow control {control} is missing from the rendered Iced tree in {step:?}"
            ));
            return;
        }
        match step {
            Step::SystemSlots => {
                driver.phase = Phase::Workflows(Step::SystemClose);
                return;
            }
            Step::Training | Step::Validating | Step::Predicting(_) | Step::Exporting => {
                driver
                    .reporting
                    .observe(|reporting| reporting.located(&driver.phase, control, bounds));
                return;
            }
            Step::TrainingFixtureSelector | Step::TrainingFixture(_) => {
                driver.phase = Phase::Workflows(match step {
                    Step::TrainingFixture(index) => Step::TrainingFixturePending(index),
                    _ => Step::TrainingFixtureSelectorPending,
                });
                let input =
                    crate::presentation_surface::physical_bounds(bounds, driver.input_scale);
                if !widget_ops::chart_input(Some(input), false) {
                    driver.fail("Training source pointer dispatch failed");
                }
                return;
            }
            Step::ChartPlot(selection, page, first) => {
                driver.phase = Phase::Workflows(Step::ChartGrid(selection, page, first));
                return;
            }
            Step::ChartLegend | Step::ChartPan => {
                driver.phase = Phase::Workflows(if step == Step::ChartLegend {
                    Step::ChartLegendPending
                } else {
                    Step::ChartPanPending
                });
                let input =
                    crate::presentation_surface::physical_bounds(bounds, driver.input_scale);
                if !widget_ops::chart_input(Some(input), step == Step::ChartPan) {
                    driver.fail("Chart pointer dispatch failed");
                }
                return;
            }
            Step::ChartWheel(index, expanded) => {
                self.wheel_y = bounds.y;
                if expanded
                    && index < 2
                    && driver.viewer_scenario == "workflows"
                    && !self.trusted_chart_complete
                {
                    driver.phase = Phase::Workflows(Step::TrustedChartWheel(index));
                    return;
                }
                driver.phase = Phase::Workflows(Step::ChartWheelPending(index, expanded));
                if !widget_ops::chart_wheel(
                    crate::presentation_surface::physical_bounds(bounds, driver.input_scale),
                    index,
                    expanded,
                ) {
                    driver.fail("Chart wheel dispatch failed");
                }
                return;
            }
            Step::ChartScrolled(index, expanded) => {
                if if expanded && index % 2 == 1 {
                    (bounds.y - self.wheel_y).abs() > 0.1
                } else {
                    bounds.y >= self.wheel_y - 0.1
                } {
                    driver.fail(if expanded && index % 2 == 1 {
                        "Expanded Ctrl-wheel scrolled the enclosing page"
                    } else {
                        "Unconsumed chart wheel did not scroll the enclosing page"
                    });
                    return;
                }
                let trusted = expanded
                    && driver.viewer_scenario == "workflows"
                    && !self.trusted_chart_complete;
                completed(
                    &format!(
                        "chart_wheel_{}_{}",
                        if trusted {
                            "trusted"
                        } else if expanded {
                            "expanded"
                        } else {
                            "grid"
                        },
                        index
                    ),
                    [self.wheel_y as f64, bounds.y as f64, index as f64, 0.0],
                );
                driver.phase = Phase::Workflows(if trusted && index == 1 {
                    self.trusted_chart_complete = true;
                    Step::ChartWheel(0, true)
                } else if index < 5 {
                    Step::ChartWheel(index + 1, expanded)
                } else if expanded {
                    Step::BackToCharts
                } else {
                    Step::ExpandChart
                });
                return;
            }
            _ => {}
        }
        driver
            .reporting
            .observe(|reporting| reporting.located(&driver.phase, control, bounds));
        let bounds = match step {
            Step::Pixels(Picture::Validation, index) => atlas_cell(bounds, index),
            Step::OpenSample => atlas_cell(bounds, 0),
            Step::ProgressiveOpen(index) => atlas_cell(bounds, index),
            Step::Pixels(..) => bounds,
            _ => target,
        };
        let input = crate::presentation_surface::physical_bounds(bounds, driver.input_scale);
        if matches!(step, Step::ProgressiveOpen(_))
            && (self.progressive_receipt.is_none()
                || self.progressive_receipt != super::probe::current_receipt(control))
        {
            return;
        }
        if let Step::ConfidenceEdit(stage) = step {
            self.confidence_delivered = false;
            driver.phase = Phase::Workflows(Step::ConfidenceReady(stage));
            #[cfg(target_arch = "wasm32")]
            {
                let Some(mut output) = scenario_output() else {
                    driver.fail("Missing confidence input owner");
                    return;
                };
                output.receipt = None;
                let callback =
                    wasm_bindgen::closure::Closure::once_into_js(move |delivered: bool| {
                        output.send(Message::ConfidenceInputDelivered(stage, delivered));
                    });
                let action = match stage {
                    3 => 1,
                    4 => 2,
                    5 => 3,
                    _ => 0,
                };
                let value = match stage {
                    0 => "0.437",
                    1 => "",
                    2 => "2",
                    7 => "1",
                    _ => "0",
                };
                if super::confidence_input_js(
                    (input.x + input.width * 0.5) as f64,
                    (input.y + input.height * 0.5) as f64,
                    action,
                    value,
                    &callback,
                ) != 1
                {
                    driver.fail("Confidence input bridge refused delivery");
                }
            }
            return;
        }
        if let Step::Pixels(picture, index) = step {
            if matches!(
                picture,
                Picture::Validation | Picture::Detail | Picture::Confidence | Picture::Gallery
            ) && self.caption_receipt != super::probe::current_receipt(control)
            {
                return;
            }
            driver.phase = Phase::Workflows(Step::AwaitPixels(picture, index));
            #[cfg(not(target_arch = "wasm32"))]
            let _ = (input, picture.chart());
            #[cfg(target_arch = "wasm32")]
            {
                let output = scenario_output();
                let Some(mut output) = output else {
                    driver.fail("Workflow pixel callback has no live scenario owner");
                    return;
                };
                // This completion belongs to the workflow request. The browser
                // verifies its exact frame/geometry and must deliver invalidation
                // even if the observer's last generic surface receipt changed.
                output.receipt = None;
                let callback = pixel_result_callback(move |outcome| {
                    output.send(Message::WorkflowPixels {
                        picture,
                        index,
                        outcome,
                    });
                });
                let expected_bar =
                    (picture == Picture::Progress).then(|| self.progress.expected_pixels(index));
                workflow_pixels_js(
                    control,
                    &[
                        f64::from(input.x),
                        f64::from(input.y),
                        f64::from(input.width),
                        f64::from(input.height),
                    ],
                    picture.chart(),
                    expected_bar.as_ref().map_or(&[], |bar| bar.as_slice()),
                    self.pixel_source,
                    self.pixel_presentation,
                    if matches!(picture, Picture::Validation | Picture::Detail) {
                        i32::from(self.validation_layer)
                    } else {
                        -1
                    },
                    if picture == Picture::Detail {
                        6
                    } else {
                        u32::from(index)
                    },
                    &self.caption_patches,
                    &callback,
                    &self.gallery_tile,
                    &self.confidence_facts,
                    self.restoration_pixels,
                    self.curve.samples.as_flattened(),
                );
            }
            return;
        }
        driver.phase = Phase::Workflows(match step {
            Step::GpuSelect(feature, _) => Step::GpuReady(feature),
            Step::PrecisionSelect(feature, stage) => Step::PrecisionReady(feature, stage),
            Step::ExpandChart => Step::ChartPlot(ChartSelection::Expanded, 0, 0),
            Step::BackToCharts => Step::ChartSettle(Retention::Back),
            Step::ChartNextPage(selection, page, first) => Step::ChartPlot(selection, page, first),
            Step::ChartFirstPage => Step::ChartLegend,
            Step::PerformancePage(index) => {
                self.chart_page = self.performance_pages[index as usize].unwrap();
                Step::PerformanceExpand(index)
            }
            Step::ChartSelector => Step::ChartHide,
            Step::ChartHide => Step::ChartSettle(Retention::Hidden),
            Step::ChartShow => Step::ChartCloseSelector,
            Step::ChartCloseSelector => Step::ChartSettle(Retention::Revealed),
            Step::ChartLeave => Step::ChartAway,
            Step::ChartReturn => Step::ChartSettle(Retention::Navigation),
            Step::ChartAspect(index) => Step::ChartAspectReady(index),
            Step::PerformanceSelector => Step::AdditionalGroup(Chart::Errors),
            Step::AdditionalGroup(kind) => Step::AdditionalToggle(kind),
            Step::AdditionalToggle(Chart::Errors) => Step::AdditionalGroup(Chart::Area),
            Step::AdditionalToggle(_) => Step::PerformanceGroup,
            Step::PerformanceGroup => Step::PerformanceToggle(0),
            Step::PerformanceToggle(index)
                if (index as usize + 1) < chart_grid::PERFORMANCE.len() =>
            {
                Step::PerformanceToggle(index + 1)
            }
            Step::PerformanceToggle(_) => Step::PerformanceClose,
            Step::PerformanceClose => Step::ChartPlot(ChartSelection::All, 0, 0),
            Step::PerformanceExpand(index) => Step::Pixels(Picture::Performance, index),
            Step::PerformanceBack(index)
                if (index as usize + 1) < chart_grid::PERFORMANCE.len() =>
            {
                Step::PerformancePage(index + 1)
            }
            Step::PerformanceBack(_) => Step::PerformanceResetSelector,
            Step::PerformanceResetSelector => Step::PerformanceReset,
            Step::PerformanceReset => Step::PerformanceResetClose,
            Step::PerformanceResetClose => Step::SystemInfo,
            Step::SystemInfo => Step::SystemCheck,
            Step::SystemCheck => Step::SystemSlots,
            Step::SystemClose => Step::PrepareExplore,
            Step::Train => Step::StartTrain,
            Step::StartTrain => Step::Training,
            Step::LeaveTrain => Step::HiddenTrain,
            Step::ReturnTrain => Step::Trained,
            Step::PrepareExplore => Step::LoadingOptions,
            Step::LoadingOptions => Step::ExploreTransfer(0),
            Step::ExploreTransfer(index) if index < 3 => Step::ExploreTransfer(index + 1),
            Step::ExploreTransfer(_) => Step::LoadingClose,
            Step::LoadingClose => Step::OpenGallery,
            Step::OpenGallery => Step::GalleryReady,
            Step::Validate => Step::StartValidate,
            Step::StartValidate => Step::Validating,
            Step::OpenSample => Step::Sample,
            Step::ProgressiveOpen(_) => Step::ProgressiveDetail,
            Step::ProgressiveClose => Step::ProgressiveClosed,
            Step::ConfidenceLayer(shown) => Step::ConfidenceLayerReady(shown),
            Step::ValidationOriginal => Step::ValidationOriginalReady,
            Step::HideBoxes => Step::HiddenBoxes,
            Step::ValidationLayer(detail, index) => Step::ValidationLayerReady(detail, index),
            Step::CloseSample => Step::ClosedSample,
            Step::Explore => Step::Gallery,
            Step::Predict => Step::Source(SourceKind::CompiledDataset),
            Step::Source(kind) => Step::SourceReady(kind),
            Step::ResizeMethod(index) => Step::ResizeMethodReady(index),
            Step::InspectPrediction => Step::InspectedPrediction,
            Step::SavingControl(kind) => Step::SavingReady(kind),
            Step::PredictionReport(kind) => Step::SavingReady(kind),
            Step::StartPredict(kind) => Step::Predicting(kind),
            Step::StartWithoutMedia(kind) => Step::WithoutMediaRunning(kind),
            Step::Pause => Step::Paused,
            Step::Resume => Step::VideoEnd,
            Step::Restart => Step::Restarted,
            Step::Stop => Step::Stopped,
            Step::Export => Step::PrepareExport,
            Step::StartExport => {
                self.export_pixels = false;
                self.primary_pixels[3] = false;
                self.primary_reveal[3] = None;
                Step::Exporting
            }
            Step::StopExport => Step::ExportStopped,
            Step::ExportReturn => Step::Pixels(Picture::Narrow, 0),
            Step::Theme => Step::Dark,
            _ => {
                driver.fail("Unexpected workflow click continuation");
                return;
            }
        });
        if matches!(
            step,
            Step::ExploreTransfer(1 | 2) | Step::SystemInfo | Step::SystemClose
        ) {
            driver.activate_with_keyboard(
                control,
                matches!(step, Step::ExploreTransfer(1) | Step::SystemClose),
            );
        } else if let Step::PrecisionSelect(_, stage) = step {
            driver.activate_with_keyboard(control, stage % 2 == 0);
        } else if matches!(step, Step::CloseSample | Step::ValidationOriginal) {
            driver.activate_with_keyboard(control, step == Step::ValidationOriginal);
        } else if !click(input) {
            driver.fail("Workflow pointer dispatch failed");
        }
    }
    /// Reconcile active workflow steps with current settings, operation progress and rendered
    /// evidence.
    pub(super) fn advance_workflows(
        &mut self,
        widgets: &mut widget_ops::RevealState,
        driver: &mut Driver,
        step: Step,
        model: &ApplicationModel,
        settings: &settings::SettingsModel,
        active: FeatureId,
        surface: Option<crate::presentation_surface::Surface>,
        router: &crate::view::router::Router,
    ) -> Task<RootMessage> {
        if let Step::Review(stage) = step {
            return self
                .review
                .advance(widgets, driver, stage, model, settings, active, router);
        }
        if let Step::Screen(stage) = step {
            return self
                .screen
                .advance(widgets, driver, stage, model, settings, active, surface);
        }
        if let Step::Scratch(stage) = step {
            return self
                .scratch
                .advance(widgets, driver, stage, model, settings, router);
        }
        let train = model.workflow.training.as_ref();
        let validation = model.workflow.validation.as_ref();
        let prediction = model.predict_snapshot.as_ref();
        if crate::integration_control::reporting_enabled() {
            let work = match step {
                Step::Training
                | Step::TrainingResize
                | Step::TrainingRecovery
                | Step::HiddenTrain
                | Step::Trained
                | Step::Keypoints(keypoints::Stage::Training | keypoints::Stage::PoseTraining) => {
                    train.map(|value| (FeatureId::Train, &value.local))
                }
                Step::Validating
                | Step::ProgressiveSettling
                | Step::Keypoints(keypoints::Stage::Validating) => {
                    validation.map(|value| (FeatureId::Validate, &value.operation))
                }
                Step::Predicting(_)
                | Step::WithoutMediaRunning(_)
                | Step::VideoEnd
                | Step::Restarted
                | Step::Stopped
                | Step::Keypoints(keypoints::Stage::Predicting) => {
                    prediction.map(|value| (FeatureId::Predict, &value.operation))
                }
                Step::Exporting
                | Step::ExportStopped
                | Step::Keypoints(keypoints::Stage::Exporting) => model
                    .workflow
                    .export
                    .as_ref()
                    .map(|value| (FeatureId::Export, value)),
                _ => None,
            };
            if let Some((feature, operation)) =
                work.filter(|(_, operation)| operation.active && operation.progress.sequence > 0)
            {
                let current = (
                    feature,
                    operation.generationfrontier,
                    operation.progress.sequence,
                );
                if self.work_progress != Some(current) {
                    self.work_progress = Some(current);

                    reporting::record!(
                        "integration.workflow.operation_progress",
                        primary(feature),
                        &format!("{step:?}"),
                        [current.1 as f64, current.2 as f64, 0.0, 0.0],
                    );
                }
            }
        }
        if let Step::Keypoints(stage) = step {
            if stage == keypoints::Stage::CompileOptions && router.train.compile_options_visible() {
                return self.workflow_step(driver, Step::Keypoints(keypoints::Stage::Overwrite));
            }
            if stage == keypoints::Stage::Overwrite && !router.train.compile_options_visible() {
                return Task::none();
            }
            return self
                .keypoints
                .advance(widgets, driver, stage, model, settings, active, surface);
        }
        let settled = !settings.has_local_edits();
        let entry = match step {
            Step::StartTrain => Some(FeatureId::Train),
            Step::StartValidate => Some(FeatureId::Validate),
            Step::Source(SourceKind::CompiledDataset) => Some(FeatureId::Predict),
            Step::PrepareExport => Some(FeatureId::Export),
            _ => None,
        };
        if let Some(feature) = entry.filter(|feature| {
            active == *feature && settled && !self.gpu_completed[gpu_index(*feature)]
        }) {
            let inventory = some_or_wait!(
                model
                    .settings_snapshot
                    .as_ref()
                    .map(|snapshot| &snapshot.cudadevices)
            );
            let Some(device) = inventory.last() else {
                return driver.fail_task("Workflow GPU inventory is empty");
            };
            self.gpu_target = device.ordinal;
            self.gpu_revision = 0;
            self.gpu_return = Some(step);
            return self.workflow_step(driver, Step::GpuReady(feature));
        }
        if let Step::GpuReady(feature) = step {
            reporting::record!(
                "integration.workflow_gpu_state",
                gpu_name(feature),
                &format!(
                    "settled={settled} editable={} active={} selected={:?} draft={:?}",
                    model.settings_edit_available(),
                    model.primary_action_active(feature),
                    model.settings_snapshot.as_ref().map(|snapshot| {
                        crate::view_model::selected_gpu_ordinals(feature, &snapshot.settingsstate)
                    }),
                    settings
                        .draft
                        .as_ref()
                        .map(|draft| { crate::view_model::selected_gpu_ordinals(feature, draft) }),
                ),
                [
                    model
                        .settings_snapshot
                        .as_ref()
                        .map_or(0, |snapshot| snapshot.revision) as f64,
                    self.gpu_revision as f64,
                    self.gpu_target as f64,
                    0.0,
                ],
            );
            if !settled {
                return Task::none();
            }
            let snapshot = some_or_wait!(model.settings_snapshot.as_ref());
            if self.gpu_revision != 0 && snapshot.revision <= self.gpu_revision {
                return Task::none();
            }
            self.gpu_revision = 0;
            let selected =
                crate::view_model::selected_gpu_ordinals(feature, &snapshot.settingsstate);
            if selected != [self.gpu_target] {
                let device = if selected.contains(&self.gpu_target) {
                    *selected
                        .iter()
                        .find(|device| **device != self.gpu_target)
                        .unwrap()
                } else {
                    self.gpu_target
                };
                return self.workflow_step(driver, Step::GpuSelect(feature, device));
            }
            self.gpu_completed[gpu_index(feature)] = true;
            reporting::record!(
                "integration.workflow_gpu_selected",
                gpu_name(feature),
                "settled",
                [
                    self.gpu_target as f64,
                    snapshot.revision as f64,
                    snapshot.cudadevices.len() as f64,
                    1.0,
                ],
            );
            let native_precision = match feature {
                FeatureId::Train => true,
                FeatureId::Validate => {
                    snapshot.settingsstate.workflows.validate.modelinput
                        == crate::generated::ModelArtifactInputKind::Weights
                }
                FeatureId::Predict => {
                    snapshot.settingsstate.workflows.predict.modelinput
                        == crate::generated::ModelArtifactInputKind::Weights
                }
                _ => false,
            };
            if feature != FeatureId::Export && !native_precision {
                reporting::record!(
                    "integration.workflow_precision_selected",
                    gpu_name(feature),
                    "artifact",
                    [snapshot.revision as f64, 1.0, 0.0, 0.0],
                );
            }
            if native_precision {
                self.precision_original =
                    Some(workflow_precision(feature, &snapshot.settingsstate));
                return Task::batch([
                    self.workflow_step(driver, Step::PrecisionReady(feature, 0)),
                    iced::advanced::widget::operate(GpuLayout::new(feature, "light")),
                ]);
            }
            let Some(next) = self.gpu_return.take() else {
                return driver.fail_task("Missing GPU selection continuation");
            };
            return Task::batch([
                self.workflow_step(driver, next),
                iced::advanced::widget::operate(GpuLayout::new(feature, "light")),
            ]);
        }
        if let Step::GpuSelect(feature, device) = step {
            self.gpu_revision = model
                .settings_snapshot
                .as_ref()
                .map_or(0, |snapshot| snapshot.revision);
            return self.workflow_control(
                widgets,
                driver,
                format!("{}.gpu.device.{device}", gpu_name(feature)),
            );
        }
        if let Step::PrecisionReady(feature, stage) = step {
            if !settled {
                return Task::none();
            }
            let snapshot = some_or_wait!(model.settings_snapshot.as_ref());
            let Some(original) = self.precision_original else {
                return driver.fail_task("Missing precision selection continuation");
            };
            let target = [
                crate::generated::ComputePrecision::Float32,
                crate::generated::ComputePrecision::Float16,
                crate::generated::ComputePrecision::BFloat16,
                original,
            ][usize::from(stage)];
            if workflow_precision(feature, &snapshot.settingsstate) != target {
                return self.workflow_step(driver, Step::PrecisionSelect(feature, stage));
            }
            reporting::record!(
                "integration.workflow_precision_selected",
                gpu_name(feature),
                precision_suffix(target),
                [snapshot.revision as f64, 1.0, 0.0, 0.0],
            );
            if stage < 3 {
                return self.workflow_step(driver, Step::PrecisionReady(feature, stage + 1));
            }
            self.precision_original = None;
            let Some(next) = self.gpu_return.take() else {
                return driver.fail_task("Missing precision selection return");
            };
            return self.workflow_step(driver, next);
        }
        if let Step::PrecisionSelect(feature, stage) = step {
            let Some(original) = self.precision_original else {
                return driver.fail_task("Missing precision selection start");
            };
            let precision = [
                crate::generated::ComputePrecision::Float32,
                crate::generated::ComputePrecision::Float16,
                crate::generated::ComputePrecision::BFloat16,
                original,
            ][usize::from(stage)];
            return self.workflow_control(
                widgets,
                driver,
                format!(
                    "{}.precision.{}",
                    gpu_name(feature),
                    precision_suffix(precision)
                ),
            );
        }
        let record = train.and_then(|value| value.metrics.as_ref());
        let live_record = train.map(|run| &run.local).zip(record);
        if crate::integration_control::reporting_enabled() {
            for (feature, operation) in [
                (FeatureId::Train, train.map(|value| &value.local)),
                (
                    FeatureId::Validate,
                    validation.map(|value| &value.operation),
                ),
                (FeatureId::Predict, prediction.map(|value| &value.operation)),
                (FeatureId::Export, model.workflow.export.as_ref()),
            ] {
                if let Some(operation) = operation {
                    let generation = operation.generationfrontier;
                    let previous = &mut self.gpu_admitted[gpu_index(feature)];
                    if generation > *previous {
                        *previous = generation;
                        reporting::record!(
                            "integration.workflow.operation_admitted",
                            gpu_name(feature),
                            "snapshot",
                            [generation as f64, 0.0, 0.0, 0.0],
                        );
                    }
                }
            }
        }
        if let Step::Pixels(Picture::Progress, index)
        | Step::AwaitPixels(Picture::Progress, index)
        | Step::VerifyProgress(index) = step
        {
            let dark = settings
                .draft
                .as_ref()
                .is_some_and(|draft| draft.ui.darkmode);
            if let Some(task) = self.progress.observe(driver, index, live_record, dark) {
                return task;
            }
            if matches!(step, Step::VerifyProgress(_)) {
                return self.workflow_control(widgets, driver, BAR_ID);
            }
        }
        let success = |value: &crate::generated::ComputeUiState| {
            !value.active && value.terminal.outcome == ComputeOperationOutcome::Succeeded
        };
        // Observe the primary through normal scrolling before progressing to
        // another card. Native progress may increase the setup column height.
        let primary_observation = match step {
            Step::Training => train.map(|value| (0, FeatureId::Train, &value.local)),
            Step::Validating => validation.map(|value| (1, FeatureId::Validate, &value.operation)),
            Step::Predicting(_) => {
                prediction.map(|value| (2, FeatureId::Predict, &value.operation))
            }
            Step::Exporting => model
                .workflow
                .export
                .as_ref()
                .map(|value| (3, FeatureId::Export, value)),
            _ => None,
        };
        if let Some((index, feature, operation)) = primary_observation
            && !self.primary_pixels[index]
            && model.primary_action_active(feature)
        {
            // A location completion immediately re-enters advance. Reveal once
            // per native progress change, then let rendering and transport run.
            let revision = (operation.generationfrontier, operation.progress.sequence);
            if !widgets.location_pending() && self.primary_reveal[index] != Some(revision) {
                self.primary_reveal[index] = Some(revision);
                return self.workflow_control(widgets, driver, primary(feature));
            }
            return Task::none();
        }
        match step {
            Step::Train | Step::ReturnTrain | Step::Theme | Step::ExportReturn => self
                .workflow_control(
                    widgets,
                    driver,
                    crate::view::navigation::stable_id(FeatureId::Train),
                ),
            Step::TrainingFixtureSelector => {
                if self.source_fixture.is_none() {
                    self.source_fixture = TrainingFixture::new(model);
                }
                let Some(fixture) = &mut self.source_fixture else {
                    return driver.fail_task("Native training fixture template unavailable");
                };
                fixture.prepare_stage(0);
                self.workflow_control(widgets, driver, "train.metrics.sources")
            }
            Step::TrainingFixture(index) => {
                if self.source_fixture.is_none() {
                    self.source_fixture = TrainingFixture::new(model);
                }
                let Some(fixture) = &mut self.source_fixture else {
                    return driver.fail_task("Native training fixture template unavailable");
                };
                fixture.prepare_stage(index);
                if let Some(control) = fixture.source_control(index) {
                    self.workflow_control(widgets, driver, control)
                } else {
                    self.workflow_step(driver, Step::TrainingFixtureReady(index))
                }
            }
            Step::TrainingFixtureReady(index) => {
                if !self
                    .source_fixture
                    .as_mut()
                    .is_some_and(|fixture| fixture.ready(index))
                {
                    return driver
                        .fail_task("Training source input or rebase changed retained identity");
                }
                self.workflow_step(driver, Step::Pixels(Picture::Sources, index))
            }
            Step::StartTrain
                if active == FeatureId::Train
                    && settled
                    && settings.draft.as_ref().is_some_and(|draft| {
                        model.compute_start_available(draft, FeatureId::Train)
                    }) =>
            {
                self.workflow_control(widgets, driver, primary(FeatureId::Train))
            }
            Step::Training => {
                let recovery = driver.viewer_scenario == "workflows-oom";
                let sequence = some_or_wait!(self.progress.retain_training(live_record, recovery));
                #[cfg(target_arch = "wasm32")]
                if !super::canvas_size_js(1234.0, 1000.0) {
                    return driver.fail_task("Cannot resize during active training");
                }
                self.hidden_sequence = sequence;
                self.workflow_step(
                    driver,
                    if recovery {
                        Step::TrainingRecovery
                    } else {
                        Step::TrainingResize
                    },
                )
            }
            Step::TrainingResize => {
                #[cfg(target_arch = "wasm32")]
                if !super::canvas_size_settled_js(1234.0, 1000.0) {
                    return Task::none();
                }
                self.workflow_step(driver, Step::Pixels(Picture::Progress, 0))
            }
            Step::TrainingRecovery if train.is_some_and(|value| success(&value.local)) => {
                let Some(record) = record.filter(|value| value.sequence > self.hidden_sequence)
                else {
                    return driver.fail_task("Training did not advance after the resize failure");
                };
                completed(
                    "train-after-graphics-failure",
                    [record.progress.globaloptimizerstep as f64, 0.0, 0.0, 0.0],
                );
                driver.advance_to(Phase::Complete)
            }
            Step::LeaveTrain | Step::Validate => {
                if step == Step::LeaveTrain {
                    self.hidden_sequence = record.unwrap().sequence;
                }
                self.workflow_control(
                    widgets,
                    driver,
                    crate::view::navigation::stable_id(FeatureId::Validate),
                )
            }
            Step::HiddenTrain
                if active == FeatureId::Validate
                    && record.is_some_and(|value| value.sequence > self.hidden_sequence) =>
            {
                self.workflow_step(driver, Step::ReturnTrain)
            }
            Step::Trained
                if active == FeatureId::Train
                    && !self.validation_bar_seen
                    && self.progress.retain_validation(live_record) =>
            {
                self.workflow_step(driver, Step::Pixels(Picture::Progress, 1))
            }
            Step::Trained
                if active == FeatureId::Train
                    && train.is_some_and(|value| success(&value.local)) =>
            {
                if !self.validation_bar_seen {
                    return driver.fail_task(
                        "Training finished before a scheduled validation bar was observed",
                    );
                }
                let Some(record) = record else {
                    return driver.fail_task("Completed training has no metric history");
                };
                if record.progress.globaloptimizerstep <= 1 || record.progress.val.is_none() {
                    return driver
                        .fail_task("Training did not publish loss and validation metrics");
                }
                completed(
                    "train",
                    [
                        record.sequence as f64,
                        record.progress.globaloptimizerstep as f64,
                        0.0,
                        0.0,
                    ],
                );
                self.workflow_step(driver, Step::Pixels(Picture::Train, 0))
            }
            Step::ChartLegend
            | Step::ChartPan
            | Step::ChartLegendChanged
            | Step::ChartPanned
            | Step::ChartRetained(_)
            | Step::ChartScrolled(_, _) => {
                // Observation is effect-only and never collected in ordinary quiet runs.
                if !crate::integration_control::reporting_enabled() {
                    return driver.fail_task("Chart retained-view acceptance requires reporting");
                }
                let view = some_or_wait!(router.train.metrics().chart_view(Chart::Loss));
                let sequence = record.map(|record| record.sequence);
                if self.chart_sequence.is_some() && self.chart_sequence != sequence {
                    return driver
                        .fail_task("Chart retention input overlapped a training data update");
                }
                match step {
                    Step::ChartLegend => {
                        self.chart_sequence = sequence;
                        self.chart_view = Some(view.clone());
                        self.workflow_control(widgets, driver, view.legend_control)
                    }
                    Step::ChartLegendChanged => {
                        let previous = self.chart_view.as_ref().unwrap();
                        if previous.legend_collapsed == view.legend_collapsed
                            || previous.ranges != view.ranges
                        {
                            return driver
                                .fail_task("Ordinary legend input did not change only the legend");
                        }
                        self.chart_view = Some(view);
                        completed("chart_legend", [1.0, 0.0, 0.0, 0.0]);
                        self.workflow_step(driver, Step::ChartPan)
                    }
                    Step::ChartPan => {
                        self.workflow_control(widgets, driver, view.plot_area_control)
                    }
                    Step::ChartPanned => {
                        let previous = self.chart_view.as_ref().unwrap();
                        if previous.ranges == view.ranges
                            || previous.legend_collapsed != view.legend_collapsed
                        {
                            return driver
                                .fail_task("Ordinary chart pan did not change the camera");
                        }
                        reporting::chart_view("panned", &view);
                        self.chart_view = Some(view);
                        completed("chart_pan", [1.0, 0.0, 0.0, 0.0]);
                        self.workflow_step(driver, Step::ChartWheel(0, false))
                    }
                    Step::ChartRetained(retention) => {
                        if !self.retained(driver, &view, retention.name()) {
                            return Task::none();
                        }
                        if view.visible == (retention == Retention::Hidden) {
                            return driver.fail_task(
                                "Chart visibility input did not change dashboard membership",
                            );
                        }
                        if retention == Retention::Expanded
                            && view.plot_bounds.width
                                <= self.chart_view.as_ref().unwrap().plot_bounds.width
                        {
                            return driver.fail_task(
                                "Expanded chart did not publish its larger plot rectangle",
                            );
                        }
                        if retention == Retention::Navigation && active != FeatureId::Train {
                            return Task::none();
                        }
                        completed(
                            &format!("chart_retained_{}", retention.name()),
                            [
                                view.plot_bounds.width as f64,
                                view.plot_bounds.height as f64,
                                0.0,
                                0.0,
                            ],
                        );
                        self.chart_view = Some(view);
                        let next = match retention {
                            Retention::Expanded => Step::ChartWheel(0, true),
                            Retention::Back => Step::ChartSelector,
                            Retention::Hidden => Step::ChartAbsent,
                            Retention::Revealed => Step::ChartLeave,
                            Retention::Navigation => {
                                self.chart_sequence = None;
                                Step::ChartAspect(0)
                            }
                        };
                        self.workflow_step(driver, next)
                    }
                    Step::ChartScrolled(index, expanded) => {
                        if expanded && index % 2 == 1 {
                            let previous = self.chart_view.as_ref().unwrap();
                            if previous.ranges == view.ranges
                                || previous.legend_collapsed != view.legend_collapsed
                            {
                                return driver.fail_task(
                                    "Expanded chart wheel did not zoom its retained camera",
                                );
                            }
                            reporting::chart_view("wheel_zoom", &view);
                            self.chart_view = Some(view);
                        } else if !self.retained(driver, &view, "wheel") {
                            return Task::none();
                        }
                        if widgets.begin_location() {
                            // Observe the same target without revealing it again: scrolling
                            // here would erase evidence of page movement caused by the wheel.
                            locate(self.chart_wheel_control(index, expanded), driver.generation)
                        } else {
                            Task::none()
                        }
                    }
                    _ => unreachable!(),
                }
            }
            Step::ChartSettle(retention) => {
                driver.phase = Phase::Workflows(Step::ChartSettlePending(retention));
                if !widget_ops::chart_input(None, false) {
                    driver.fail("Chart render settlement failed");
                }
                Task::none()
            }
            Step::ChartWheelSettle(index, expanded) => {
                driver.phase = Phase::Workflows(Step::ChartWheelSettling(index, expanded));
                if !widget_ops::chart_input(None, false) {
                    driver.fail("Chart wheel settlement failed");
                }
                Task::none()
            }
            Step::ChartWheel(index, expanded) => {
                let control = self.chart_wheel_control(index, expanded);
                self.workflow_control(widgets, driver, control)
            }
            Step::ChartSelector | Step::ChartCloseSelector => {
                self.workflow_control(widgets, driver, "train.metrics.charts")
            }
            Step::ChartAbsent => {
                if widgets.begin_location() {
                    locate("train.metrics.chart.Loss".into(), driver.generation)
                } else {
                    Task::none()
                }
            }
            Step::ChartHide | Step::ChartShow => {
                self.workflow_control(widgets, driver, "train.metrics.visible.Loss")
            }
            Step::ChartLeave => self.workflow_control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Validate),
            ),
            Step::ChartAway if active == FeatureId::Validate => {
                self.workflow_step(driver, Step::ChartReturn)
            }
            Step::ChartReturn => self.workflow_control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Train),
            ),
            Step::ChartPlot(..) => self.workflow_control(widgets, driver, "train.metrics.plot"),
            Step::ChartGrid(..) => {
                if !widgets.begin_location() {
                    return Task::none();
                }
                let generation = driver.generation;
                let prepared = router.train.metrics().prepared_page();
                widget_ops::after_presentation(()).then(move |_| {
                    iced::advanced::widget::operate(chart_grid::Observation::new(prepared)).map(
                        move |observed| {
                            RootMessage::Integration(super::Message::Scoped {
                                generation,
                                receipt: None,
                                message: Box::new(super::Message::ChartGridMeasured(observed)),
                            })
                        },
                    )
                })
            }
            Step::ChartNextPage(_, page, _) => {
                self.workflow_control(widgets, driver, format!("train.metrics.page.{page}"))
            }
            Step::ChartFirstPage | Step::PerformancePage(_) => {
                let (page, next) = match step {
                    Step::PerformancePage(index) => {
                        let Some(page) = self.performance_pages[index as usize] else {
                            return driver
                                .fail_task("Performance chart was absent from all observed pages");
                        };
                        (page, Step::PerformanceExpand(index))
                    }
                    _ => (0, Step::ChartLegend),
                };
                if page == self.chart_page {
                    self.workflow_step(driver, next)
                } else {
                    self.workflow_control(widgets, driver, format!("train.metrics.page.{page}"))
                }
            }
            Step::AdditionalGroup(chart) => self.workflow_control(
                widgets,
                driver,
                format!("train.metrics.group.{:?}", chart.group()),
            ),
            Step::AdditionalToggle(chart) => {
                self.workflow_control(widgets, driver, format!("train.metrics.visible.{chart:?}"))
            }
            Step::PerformanceGroup => self.workflow_control(
                widgets,
                driver,
                format!(
                    "train.metrics.group.{:?}",
                    chart_grid::PERFORMANCE[0].group()
                ),
            ),
            Step::ExpandChart => {
                self.workflow_control(widgets, driver, "train.metrics.expand.Loss")
            }
            Step::BackToCharts => self.workflow_control(widgets, driver, "train.metrics.back"),
            Step::ChartAspect(index) => {
                let aspect = crate::generated::WORKSPACE_ASPECT_RATIO_VALUES[index as usize];
                self.workflow_control(widgets, driver, aspect_ratio::presentation(aspect).id)
            }
            Step::ChartAspectReady(index) if settled => {
                let aspect = crate::generated::WORKSPACE_ASPECT_RATIO_VALUES[index as usize];
                if settings
                    .draft
                    .as_ref()
                    .is_none_or(|s| s.ui.workspaceaspectratio != aspect)
                {
                    // Pointer dispatch is asynchronous: settled old settings
                    // can precede the click. Wait for the requested value;
                    // the existing phase deadline bounds missing delivery.
                    return Task::none();
                }
                completed(
                    &format!("chart_aspect_{index}"),
                    [
                        index as f64,
                        f64::from(aspect_ratio::presentation(aspect).height_factor),
                        0.0,
                        0.0,
                    ],
                );
                self.workflow_step(
                    driver,
                    if index as usize + 1 < crate::generated::WORKSPACE_ASPECT_RATIO_VALUES.len() {
                        Step::ChartAspect(index + 1)
                    } else {
                        Step::PerformanceSelector
                    },
                )
            }
            Step::NoImageWorkspace => widgets.arm(driver, "workflow.visual.workspace"),
            Step::PerformanceSelector
            | Step::PerformanceClose
            | Step::PerformanceResetSelector
            | Step::PerformanceResetClose => {
                self.workflow_control(widgets, driver, "train.metrics.charts")
            }
            Step::PerformanceToggle(index) | Step::PerformanceExpand(index) => {
                let chart = chart_grid::PERFORMANCE[index as usize];
                let action = if matches!(step, Step::PerformanceToggle(_)) {
                    "visible"
                } else {
                    "expand"
                };
                self.workflow_control(widgets, driver, format!("train.metrics.{action}.{chart:?}"))
            }
            Step::PerformanceBack(_) => {
                self.workflow_control(widgets, driver, "train.metrics.back")
            }
            Step::PerformanceReset => self.workflow_control(widgets, driver, "train.metrics.reset"),
            // Removing the inline override changes CSS before Winit has
            // delivered the new logical size. Do not reveal an atlas across
            // two different root viewports.
            #[cfg(target_arch = "wasm32")]
            Step::NoValidationAspect
                if !super::canvas_size_settled_js(
                    f64::from(model.window_width),
                    f64::from(model.window_height),
                ) =>
            {
                Task::none()
            }
            Step::TrainAspect | Step::NoValidationAspect => {
                widgets.arm(driver, "workflow.workspace.aspect")
            }
            Step::SystemInfo => widgets.arm(driver, crate::view::status::INFO_ID),
            Step::SystemCheck
                if model.system_info.is_some()
                    && !model.has_pending(
                        crate::generated::ApplicationIntentEndpoint::SettingsSetup,
                    ) =>
            {
                widgets.arm_revealed(driver, "system_info.Check")
            }
            Step::SystemSlots => {
                let info = some_or_wait!(model.system_info.as_ref());
                use crate::generated::{SetupAction, SetupPhase};
                if info.action != SetupAction::Check
                    || !matches!(info.phase, SetupPhase::Complete | SetupPhase::Failed)
                {
                    return Task::none();
                }
                if info.kernel.is_empty()
                    || info.operation == 0
                    || info.slotcount == 0
                    || info.slotbytes == 0
                    || (info.phase == SetupPhase::Failed && info.detail.is_empty())
                {
                    return driver
                        .fail_task("System Info lacks native setup results or source capacity");
                }
                widgets.arm_revealed(driver, "system_info.slots")
            }
            Step::SystemClose => widgets.arm(driver, crate::view::settings::CLOSE_ID),
            Step::PrepareExplore => self.workflow_control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Explore),
            ),
            Step::LoadingOptions | Step::LoadingClose
                if active == FeatureId::Explore && settled =>
            {
                if step == Step::LoadingClose
                    && explore_transfer(model) != Some(crate::generated::SourceTransfer::H2d)
                {
                    return Task::none();
                }
                widgets.arm_revealed(driver, "explore.dataset.loading.toggle")
            }
            Step::ExploreTransfer(stage) if active == FeatureId::Explore && settled => {
                use crate::generated::SourceTransfer::{Auto, DmaRequired, H2d};
                let fields = some_or_wait!(model.settings_snapshot.as_ref().and_then(|s| {
                    crate::generated::data_loading_binding(active, &s.settingsstate)
                }));
                let (expected, target) = match stage {
                    0 => (H2d, DmaRequired),
                    1 => (DmaRequired, DmaRequired),
                    2 => (DmaRequired, Auto),
                    _ => (Auto, H2d),
                };
                if fields.sourcetransfer.value != expected {
                    return Task::none();
                }
                transfer_control(widgets, driver, &fields.sourcetransfer, false, Some(target))
            }
            Step::OpenGallery
                if active == FeatureId::Explore && settled && model.explore_open_available() =>
            {
                widgets.arm_revealed(driver, crate::view::explore::OPEN_ID)
            }
            Step::GalleryReady if ready_gallery_tile(model).is_some() => {
                self.workflow_step(driver, Step::Validate)
            }
            Step::StartValidate
                if active == FeatureId::Validate
                    && settled
                    && settings.draft.as_ref().is_some_and(|draft| {
                        model.compute_start_available(draft, FeatureId::Validate)
                    }) =>
            {
                self.workflow_control(widgets, driver, primary(FeatureId::Validate))
            }
            Step::Validating
                if !self.progressive_opened
                    && validation.is_some_and(|value| value.operation.active) =>
            {
                let (receipt, metadata) =
                    some_or_wait!(paired_validation(crate::view::validate::samples::ATLAS_ID));
                let index = some_or_wait!(progressive_tile(
                    &metadata,
                    validation.unwrap().operation.generationfrontier
                ));
                self.progressive_selection =
                    Some(metadata.samples[index as usize].identity.clone());
                self.progressive_receipt = Some(receipt);
                self.workflow_step(driver, Step::ProgressiveOpen(index))
            }
            Step::ProgressiveOpen(index) if model.validation_navigation_available() => {
                let Some(snapshot) = validation.filter(|value| value.operation.active) else {
                    return driver.fail_task("Validation finished before progressive selection");
                };
                let (receipt, metadata) =
                    some_or_wait!(paired_validation(crate::view::validate::samples::ATLAS_ID));
                if progressive_tile(&metadata, snapshot.operation.generationfrontier) != Some(index)
                    || self.progressive_selection.as_ref()
                        != Some(&metadata.samples[index as usize].identity)
                {
                    return self.workflow_step(driver, Step::Validating);
                }
                self.progressive_receipt = Some(receipt);
                self.workflow_control(widgets, driver, crate::view::validate::samples::ATLAS_ID)
            }
            Step::ProgressiveDetail if validation.is_some_and(|value| value.detail) => {
                let snapshot = validation.unwrap();
                let (_, metadata) = some_or_wait!(paired_validation("validate.detail.image"));
                if !metadata.detail {
                    return Task::none();
                }
                let Some(identity) = self.progressive_selection.as_ref() else {
                    return driver.fail_task("Missing progressive selection identity");
                };
                let ready = metadata
                    .samples
                    .iter()
                    .filter(|sample| sample.available)
                    .count();
                if !snapshot.operation.active
                    || identity.generation != snapshot.operation.generationfrontier
                    || snapshot.selected.as_ref() != Some(identity)
                    || metadata.selected.as_ref() != Some(identity)
                    || ready == 0
                    || ready >= metadata.samples.len()
                {
                    reporting::record!(
                        "integration.validation.progressive_mismatch",
                        "validate.detail.image",
                        &format!(
                            "active={}; generation={}; expected={identity:?}; selected={:?}; drawn={:?}; ready={ready}/{}; content={}/{}; progress={:?}",
                            snapshot.operation.active,
                            snapshot.operation.generationfrontier,
                            snapshot.selected,
                            metadata.selected,
                            metadata.samples.len(),
                            snapshot.contentidentity,
                            metadata.contentidentity,
                            snapshot.operation.progress,
                        ),
                        [
                            metadata.frame.revision,
                            snapshot.sampleselectionrevision,
                            0,
                            0
                        ],
                    );
                    return driver.fail_task(
                        "Validation detail did not open on the selected progressive generation",
                    );
                }
                self.progressive_opened = true;
                reporting::record!(
                    "integration.validation_progressive",
                    &format!("{}:{}", identity.generation, identity.datasetindex),
                    "opened",
                    [
                        snapshot.operation.generationfrontier as f64,
                        ready as f64,
                        1.0,
                        metadata.frame.revision as f64,
                    ],
                );
                self.workflow_step(driver, Step::ProgressiveSettling)
            }
            Step::ProgressiveSettling
                if validation.is_some_and(|value| success(&value.operation)) =>
            {
                self.workflow_step(driver, Step::ProgressiveClose)
            }
            Step::ProgressiveClose if model.validation_navigation_available() => {
                self.workflow_control(widgets, driver, "validate.detail.close")
            }
            Step::ProgressiveClosed
                if validation.is_some_and(|value| {
                    !value.detail && value.sampleavailable.iter().all(|ready| *ready)
                }) =>
            {
                let snapshot = validation.unwrap();
                let (_, metadata) =
                    some_or_wait!(paired_validation(crate::view::validate::samples::ATLAS_ID));
                if metadata.detail
                    || metadata.samples.iter().any(|sample| {
                        !sample.available
                            || sample.identity.generation != snapshot.operation.generationfrontier
                    })
                {
                    return Task::none();
                }
                self.restoration_revision = metadata.frame.revision;
                reporting::record!(
                    "integration.validation_progressive",
                    crate::view::validate::samples::ATLAS_ID,
                    "closed",
                    [
                        snapshot.operation.generationfrontier as f64,
                        metadata.samples.len() as f64,
                        0.0,
                        metadata.frame.revision as f64,
                    ],
                );
                self.workflow_step(driver, Step::Validating)
            }
            // Native metrics finish before the asynchronous sample renderer
            // necessarily publishes its final atlas. Await that same generation.
            Step::Validating
                if validation.is_some_and(|value| {
                    success(&value.operation)
                        && value.sampleavailable.iter().all(|available| *available)
                        && value.sampleidentities.iter().all(|identity| {
                            identity.generation == value.operation.generationfrontier
                        })
                }) =>
            {
                let snapshot = validation.unwrap();
                if !self.progressive_opened {
                    return driver.fail_task("Validation completed without active detail coverage");
                }
                if snapshot.operation.output.directory.is_empty()
                    || !snapshot
                        .operation
                        .output
                        .artifacts
                        .iter()
                        .any(|path| path.ends_with("/report.json"))
                {
                    return driver.fail_task("Validation did not publish its admitted output directory and completed report");
                }
                if snapshot.operation.output.completedsamples != 6
                    || snapshot.operation.output.samplesdirectory.is_empty()
                    || snapshot.operation.output.recentsample.is_empty()
                {
                    return driver
                        .fail_task("Validation did not publish its six required rendered samples");
                }
                reporting::emit(|sink| {
                    for identity in &snapshot.sampleidentities {
                        sink.record(
                            "integration.validation_saved_sample",
                            &snapshot.operation.output.samplesdirectory,
                            &format!("sample-{}.png", identity.datasetindex),
                            [
                                identity.generation as f64,
                                identity.datasetindex as f64,
                                snapshot.operation.output.completedsamples as f64,
                                0.0,
                            ],
                        );
                    }
                });
                let mut identities = std::collections::BTreeSet::new();
                if snapshot.metrics.is_none()
                    || !snapshot
                        .sampleidentities
                        .iter()
                        .all(|id| identities.insert((id.generation, id.datasetindex)))
                {
                    return driver.fail_task(
                        "Validation did not produce metrics and six distinct retained samples",
                    );
                }
                completed(
                    "validation",
                    [
                        snapshot.operation.terminal.completed as f64,
                        identities.len() as f64,
                        snapshot.detailrows as f64,
                        0.0,
                    ],
                );
                self.confidence_metrics = snapshot.metrics.clone();
                self.confidence_generation = snapshot.operation.generationfrontier;
                if settings
                    .draft
                    .as_ref()
                    .unwrap()
                    .workflows
                    .validate
                    .display
                    .confidencethreshold
                    != 0.4
                {
                    return driver.fail_task("Validation confidence did not start at its default");
                }
                self.restoration_pixels = true;
                self.workflow_step(driver, Step::Pixels(Picture::Validation, 0))
                    .chain(iced::advanced::widget::operate(ValidationLayout::new(
                        "atlas",
                    )))
            }
            Step::ConfidenceEdit(_) => self.workflow_control(
                widgets,
                driver,
                crate::generated::constraint_workflowsvalidatedisplayconfidencethreshold()
                    .stable_field_id
                    .to_string(),
            ),
            Step::ConfidenceReady(stage) if settled && self.confidence_delivered => {
                let expected = match stage {
                    0..=5 => 0.437,
                    7 => 1.0,
                    _ => 0.0,
                };
                let native = some_or_wait!(model.settings_snapshot.as_ref());
                if native
                    .settingsstate
                    .workflows
                    .validate
                    .display
                    .confidencethreshold
                    != expected
                    || settings
                        .draft
                        .as_ref()
                        .unwrap()
                        .workflows
                        .validate
                        .display
                        .confidencethreshold
                        != expected
                {
                    driver.fail_detail(|| {
                        format!(
                            "Validation confidence edit {stage}: expected {expected}, native {}, draft {}",
                            native.settingsstate.workflows.validate.display.confidencethreshold,
                            settings.draft.as_ref().unwrap().workflows.validate.display.confidencethreshold,
                        ).into()
                    });
                    return Task::none();
                }
                let snapshot = some_or_wait!(validation);
                if snapshot.metrics != self.confidence_metrics
                    || snapshot.operation.generationfrontier != self.confidence_generation
                {
                    return driver.fail_task(
                        "Display confidence changed validation results or restarted inference",
                    );
                }
                reporting::record!(
                    "integration.validation_confidence_edit",
                    "Display confidence",
                    "native-settled",
                    [
                        stage as f64,
                        expected as f64,
                        native.revision as f64,
                        snapshot.operation.generationfrontier as f64,
                    ],
                );
                self.workflow_step(
                    driver,
                    match stage {
                        0..=5 => Step::ConfidenceEdit(stage + 1),
                        6 => Step::ConfidenceLayer(false),
                        _ => Step::Pixels(Picture::Confidence, stage),
                    },
                )
            }
            Step::ConfidenceLayer(_) if model.validation_navigation_available() => {
                self.workflow_control(widgets, driver, "validate.gt.layer")
            }
            Step::ConfidenceLayerReady(shown)
                if validation.is_some_and(|snapshot| {
                    snapshot.overlays.groundtruthlayer == shown
                        && snapshot.overlayselection.value == snapshot.overlays
                }) =>
            {
                self.workflow_step(
                    driver,
                    if shown {
                        Step::ConfidenceLayoutResize(2560)
                    } else {
                        Step::Pixels(Picture::Confidence, 6)
                    },
                )
            }
            Step::ConfidenceLayoutResize(width) => {
                driver.phase = Phase::Workflows(Step::ConfidenceLayoutReady(width));
                #[cfg(target_arch = "wasm32")]
                if !super::canvas_size_js(f64::from(width), 1000.0) {
                    driver.fail("Cannot resize validation for preview and GPU controls");
                }
                Task::none()
            }
            Step::ConfidenceLayoutReady(width) => {
                #[cfg(target_arch = "wasm32")]
                if !super::canvas_size_settled_js(f64::from(width), 1000.0)
                    || model.window_width != width
                    || model.window_height != 1000
                {
                    return Task::none();
                }
                let (stage, next) = if width == 2560 {
                    (
                        "wide",
                        Step::ConfidenceLayoutResize(crate::view::PAGE_MIN_WIDTH as u32),
                    )
                } else {
                    ("narrow", Step::ConfidenceLayoutRestore)
                };
                driver.phase = Phase::Workflows(next);
                Task::batch([
                    iced::advanced::widget::operate(ValidationLayout::new(stage)),
                    iced::advanced::widget::operate(GpuLayout::new(FeatureId::Validate, stage)),
                ])
            }
            Step::ConfidenceLayoutRestore => {
                #[cfg(target_arch = "wasm32")]
                super::restore_canvas_size_js();
                self.workflow_step(driver, Step::NoValidationAspect)
            }
            Step::OpenSample if model.validation_navigation_available() => {
                self.workflow_control(widgets, driver, crate::view::validate::samples::ATLAS_ID)
            }
            Step::Sample | Step::ValidationOriginalReady
                if validation.is_some_and(|value| value.detail) =>
            {
                let receipt = some_or_wait!(super::probe::current_receipt("validate.detail.image"));
                let (_, content) = some_or_wait!(crate::presentation_surface::drawable_validation(
                    receipt.surface
                ));
                let original = step == Step::Sample || self.validation_original == 1;
                let frame = content.frame();
                let mut expected_surface = receipt.surface;
                expected_surface.configure_original(frame, &content.metadata.frame, original);
                if receipt.surface.crop != expected_surface.crop
                    || receipt.surface.display_extent != expected_surface.display_extent
                {
                    return Task::none();
                }
                let extent = if original {
                    &frame.sourceextent
                } else {
                    &content.metadata.frame.extent
                };
                let expected = extent.width as f32 / extent.height as f32;
                if (receipt.image.width / receipt.image.height - expected).abs() > 0.01
                    || frame.sourceextent.width == frame.sourceextent.height
                    || self
                        .validation_frame
                        .is_some_and(|previous| previous.frame != receipt.surface.frame)
                {
                    super::reporting::record!(
                        "integration.validation.original_mismatch",
                        "validate.detail.image",
                        &format!(
                            "baseline={:?}; drawn={:?}; frame={:?}; original={original}; image={:?}",
                            self.validation_frame, receipt.surface, frame, receipt.image
                        ),
                        [self.validation_original as u64, 0, 0, 0],
                    );
                    return driver.fail_task(
                        "Validation Original changed native pixels or lost source-aspect placement",
                    );
                }
                completed(
                    "validation_original",
                    [
                        f64::from(u8::from(original)),
                        expected as f64,
                        receipt.image.width as f64,
                        receipt.image.height as f64,
                    ],
                );
                if step == Step::Sample {
                    self.validation_frame = Some(receipt.surface);
                    self.workflow_step(driver, Step::HideBoxes)
                } else {
                    self.validation_original += 1;
                    self.workflow_step(driver, Step::Pixels(Picture::Detail, 0))
                }
            }
            Step::ValidationOriginal if model.validation_navigation_available() => {
                let receipt = some_or_wait!(super::probe::current_receipt("validate.detail.image"));
                let (_, content) = some_or_wait!(crate::presentation_surface::drawable_validation(
                    receipt.surface
                ));
                // Overlay completion can replace a retained Upscale draw.
                // Finish its automatic viewer request and physical handoff
                // before measuring the local Original toggle.
                if model.has_pending(crate::generated::ApplicationIntentEndpoint::UpscaleStart)
                    || model.viewer_upscale_busy()
                    || model.has_pending(
                        crate::generated::ApplicationIntentEndpoint::PresentationSelect,
                    )
                    || Some(content.frame().source.kind) != model.foreground_visual()
                    || !validation.is_some_and(|snapshot| {
                        content.metadata.contentidentity == snapshot.contentidentity
                            && content.metadata.overlays == snapshot.overlays
                    })
                {
                    return Task::none();
                }
                self.validation_frame = Some(receipt.surface);
                self.workflow_control(widgets, driver, "validate.detail.original")
            }
            Step::HideBoxes if model.validation_navigation_available() => {
                self.workflow_control(widgets, driver, "validate.pred.boxes")
            }
            Step::HiddenBoxes
                if validation
                    .is_some_and(|value| value.detail && !value.overlays.predictionboxes) =>
            {
                self.workflow_step(driver, Step::Pixels(Picture::Detail, 0))
            }
            Step::ValidationLayer(_, index) if model.validation_navigation_available() => self
                .workflow_control(
                    widgets,
                    driver,
                    if index % 2 == 1 {
                        "validate.gt.layer"
                    } else {
                        "validate.pred.layer"
                    },
                ),
            Step::ValidationLayerReady(detail, index)
                if validation.is_some_and(|snapshot| {
                    snapshot.detail == detail
                        && snapshot.overlayselection.value == snapshot.overlays
                        && (
                            snapshot.overlays.groundtruthlayer,
                            snapshot.overlays.predictionlayer,
                        ) == layer_selection(index)
                }) =>
            {
                self.validation_layer = index;
                completed(
                    "validation_layer_settled",
                    [
                        f64::from(u8::from(detail)),
                        index as f64,
                        f64::from(u8::from(layer_selection(index).0)),
                        f64::from(u8::from(layer_selection(index).1)),
                    ],
                );
                self.workflow_step(
                    driver,
                    Step::Pixels(
                        if detail {
                            Picture::Detail
                        } else {
                            Picture::Validation
                        },
                        0,
                    ),
                )
            }
            Step::CloseSample if model.validation_navigation_available() => {
                self.workflow_control(widgets, driver, "validate.detail.close")
            }
            Step::ClosedSample if validation.is_some_and(|value| !value.detail) => {
                self.workflow_step(driver, Step::Explore)
            }
            Step::Explore => self.workflow_control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Explore),
            ),
            Step::Gallery if active == FeatureId::Explore && settled => {
                if explore_transfer(model) != Some(crate::generated::SourceTransfer::H2d) {
                    return driver.fail_task("Explore transfer changed after leaving the page");
                }
                self.workflow_step(driver, Step::Pixels(Picture::Gallery, 0))
            }
            Step::Predict => self.workflow_control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Predict),
            ),
            Step::Source(kind) if active == FeatureId::Predict && settled => {
                let Some(&(_, selector, _)) =
                    PREDICTION_SOURCES.iter().find(|entry| entry.0 == kind)
                else {
                    return driver.fail_task("Unexpected prediction source in rendered scenario");
                };
                self.workflow_control(widgets, driver, selector)
            }
            Step::SourceReady(kind)
                if settled
                    && settings
                        .draft
                        .as_ref()
                        .is_some_and(|value| value.workflows.predict.source.kind == kind) =>
            {
                self.generation = prediction.map_or(0, |value| value.operation.generationfrontier);
                self.saving_redraw_ready = true;
                self.workflow_step(driver, Step::SourceFields(kind, 0, false))
            }
            Step::SourceFields(_, index, browse) if widgets.begin_location() => {
                let (kind, _, expected_id) = PREDICTION_SOURCES[index];
                let Some(field) = settings
                    .draft
                    .as_ref()
                    .and_then(|draft| crate::generated::prediction_source_field(draft, kind))
                else {
                    return driver.fail_task("Prediction source has no projected settings field");
                };
                let id = field.constraint.stable_field_id;
                if id != expected_id {
                    return driver.fail_task("Prediction source field lost its stable identity");
                }
                locate(
                    if browse {
                        format!("dialog.{id}")
                    } else {
                        id.to_string()
                    },
                    driver.generation,
                )
            }
            Step::SourceOptions(kind) => {
                if kind == SourceKind::SingleImage {
                    return self.workflow_step(driver, Step::ResizeMethod(0));
                }
                widget_ops::scroll_control_into_view(
                    "predict.card.output".into(),
                    AnnotationReveal::Control,
                )
                .chain(self.workflow_step(
                    driver,
                    if kind == SourceKind::CompiledDataset {
                        Step::InspectPrediction
                    } else {
                        Step::SavingControl(kind)
                    },
                ))
            }
            Step::ResizeMethod(index) => self.workflow_control(
                widgets,
                driver,
                [
                    "predict.resampling.torch",
                    "predict.resampling.torch_antialias",
                    "predict.resampling.native",
                    "predict.resampling.torch_antialias",
                ][usize::from(index)],
            ),
            Step::ResizeMethodReady(index) if settled => {
                use crate::generated::RgbResizeMethod;
                let expected = [
                    RgbResizeMethod::TorchBilinear,
                    RgbResizeMethod::TorchBilinearAntialias,
                    RgbResizeMethod::Native,
                    RgbResizeMethod::TorchBilinearAntialias,
                ][usize::from(index)];
                if settings
                    .draft
                    .as_ref()
                    .is_none_or(|draft| draft.workflows.predict.request.resizemethod != expected)
                {
                    return Task::none();
                }
                reporting::record!(
                    "integration.rgb_resampling",
                    "predict.resampling",
                    "rendered-image-selection",
                    [index as f64, expected as u8 as f64, 1.0, 1.0],
                );
                if index < 3 {
                    return self.workflow_step(driver, Step::ResizeMethod(index + 1));
                }
                widget_ops::scroll_control_into_view(
                    "predict.card.output".into(),
                    AnnotationReveal::Control,
                )
                .chain(self.workflow_step(driver, Step::SavingControl(SourceKind::SingleImage)))
            }
            Step::InspectPrediction => {
                self.inspection_revision = prediction.map_or(0, |value| value.revision);
                self.workflow_control(widgets, driver, "predict.save.inspect")
            }
            Step::InspectedPrediction
                if prediction.is_some_and(|value| {
                    value.revision > self.inspection_revision
                        && !value.inspection.active
                        && settings
                            .draft
                            .as_ref()
                            .and_then(|draft| {
                                crate::generated::prediction_source_field(
                                    draft,
                                    SourceKind::CompiledDataset,
                                )
                            })
                            .is_some_and(|field| value.inspection.path == field.value)
                }) =>
            {
                let count = settings.draft.as_ref().and_then(|draft| {
                    crate::view::predict::output::matching_count(model, &draft.workflows.predict)
                });
                if count.is_none() {
                    return driver.fail_task("prediction dataset saving inspection did not return the selected source count");
                }
                self.workflow_step(driver, Step::SavingControl(SourceKind::CompiledDataset))
            }
            Step::SavingControl(kind) => {
                if kind == SourceKind::SingleImage {
                    self.workflow_step(driver, Step::SavingReady(kind))
                } else if !std::mem::take(&mut self.saving_redraw_ready) {
                    Task::none()
                } else {
                    self.workflow_control(
                        widgets,
                        driver,
                        if kind == SourceKind::CompiledDataset {
                            "predict.save.percent"
                        } else {
                            "predict.save.video.full"
                        },
                    )
                }
            }
            Step::PredictionReport(_) => {
                self.workflow_control(widgets, driver, "predict.save.json")
            }
            Step::SavingReady(kind) if settled => {
                let draft = some_or_wait!(settings.draft.as_ref());
                if kind != SourceKind::VideoFile && draft.workflows.predict.writereportjson {
                    return self.workflow_step(driver, Step::PredictionReport(kind));
                }
                let saving = &draft.workflows.predict.saving;
                let valid = match kind {
                    SourceKind::CompiledDataset => {
                        saving.compiledenabled
                            && saving.compiledmode
                                == crate::generated::PredictionCompiledSampling::Percent
                            && saving.compiledpercent == 10
                    }
                    SourceKind::SingleImage => saving.singleenabled,
                    SourceKind::VideoFile => {
                        saving.videoenabled
                            && saving.videomode == crate::generated::PredictionVideoSaving::Full
                    }
                    _ => false,
                };
                if !valid {
                    return driver
                        .fail_task("prediction saving controls did not preserve source defaults");
                }
                reporting::emit(|sink| {
                    let scenario = PREDICTION_SOURCES
                        .iter()
                        .position(|entry| entry.0 == kind)
                        .unwrap();
                    sink.record(
                        "integration.prediction.saving",
                        "",
                        "source-default",
                        [scenario as f64, 1.0, 0.0, 0.0],
                    )
                });
                self.workflow_step(driver, Step::StartPredict(kind))
            }
            Step::StartPredict(_) | Step::Restart
                if settings.draft.as_ref().is_some_and(|draft| {
                    model.compute_start_available(draft, FeatureId::Predict)
                }) =>
            {
                self.workflow_control(widgets, driver, primary(FeatureId::Predict))
            }
            Step::Predicting(kind)
                if prediction
                    .is_some_and(|value| value.operation.generationfrontier > self.generation) =>
            {
                let snapshot = prediction.unwrap();
                if kind == SourceKind::VideoFile {
                    if snapshot.operation.active && snapshot.operation.progress.completed >= 2 {
                        self.video_index = snapshot.operation.progress.completed;
                        return self.workflow_step(driver, Step::Pause);
                    }
                } else if success(&snapshot.operation) {
                    let picture = if kind == SourceKind::CompiledDataset {
                        Picture::Compiled
                    } else {
                        Picture::Image
                    };
                    let image = some_or_wait!(crate::presentation_surface::metadata::offered::<
                        crate::generated::PredictImageMetadata,
                    >());
                    if image.labels.is_empty() {
                        return driver
                            .fail_task("Prediction has no class labels or confidence values");
                    }
                    if !prediction_output_evidence(
                        snapshot,
                        if kind == SourceKind::CompiledDataset {
                            "compiled"
                        } else {
                            "image"
                        },
                    ) {
                        return driver.fail_task(
                            "Prediction samples did not publish their completed output",
                        );
                    }
                    completed(
                        picture.name(),
                        [
                            snapshot.operation.terminal.completed as f64,
                            image.labels.len() as f64,
                            0.0,
                            0.0,
                        ],
                    );
                    return self.workflow_step(driver, Step::WithoutMediaConfigure(kind));
                }
                Task::none()
            }
            Step::WithoutMediaConfigure(kind) => {
                self.generation = prediction.map_or(0, |value| value.operation.generationfrontier);
                self.workflow_step(driver, Step::WithoutMediaReady(kind))
                    .chain(Task::done(media_saving(model, settings, kind, false)))
            }
            Step::WithoutMediaReady(kind)
                if settled
                    && settings.draft.as_ref().is_some_and(|draft| {
                        let saving = &draft.workflows.predict.saving;
                        !(if kind == SourceKind::CompiledDataset {
                            saving.compiledenabled
                        } else {
                            saving.singleenabled
                        })
                    }) =>
            {
                self.workflow_step(driver, Step::StartWithoutMedia(kind))
            }
            Step::StartWithoutMedia(_)
                if settings.draft.as_ref().is_some_and(|draft| {
                    model.compute_start_available(draft, FeatureId::Predict)
                }) =>
            {
                self.workflow_control(widgets, driver, primary(FeatureId::Predict))
            }
            Step::WithoutMediaRunning(kind)
                if prediction.is_some_and(|value| {
                    value.operation.generationfrontier > self.generation
                        && success(&value.operation)
                }) =>
            {
                let snapshot = prediction.unwrap();
                let output = &snapshot.operation.output;
                if output.directory.is_empty()
                    || output.completedsamples != 0
                    || !output.artifacts.is_empty()
                {
                    return driver.fail_task(
                        "Media-disabled prediction lost its directory or unexpectedly wrote output",
                    );
                }
                reporting::record!(
                    "integration.prediction.no_output",
                    &output.directory,
                    if kind == SourceKind::CompiledDataset {
                        "compiled"
                    } else {
                        "image"
                    },
                    [snapshot.operation.terminal.completed as f64, 0.0, 0.0, 0.0],
                );
                self.workflow_step(driver, Step::RestoreMedia(kind))
                    .chain(Task::done(media_saving(model, settings, kind, true)))
            }
            Step::RestoreMedia(kind)
                if settled
                    && settings.draft.as_ref().is_some_and(|draft| {
                        let saving = &draft.workflows.predict.saving;
                        if kind == SourceKind::CompiledDataset {
                            saving.compiledenabled
                        } else {
                            saving.singleenabled
                        }
                    }) =>
            {
                self.workflow_step(
                    driver,
                    Step::Pixels(
                        if kind == SourceKind::CompiledDataset {
                            Picture::Compiled
                        } else {
                            Picture::Image
                        },
                        0,
                    ),
                )
            }
            Step::Pause | Step::Resume if model.predict_pause_available() => {
                self.workflow_control(widgets, driver, "predict.pause")
            }
            Step::Paused
                if prediction.is_some_and(|value| value.paused && value.operation.active) =>
            {
                self.workflow_step(driver, Step::Resume)
            }
            Step::VideoEnd if prediction.is_some_and(|value| success(&value.operation)) => {
                let snapshot = prediction.unwrap();
                if snapshot.operation.terminal.completed <= self.video_index {
                    return driver.fail_task("Video did not continue through EOF after resuming");
                }
                if !prediction_output_evidence(snapshot, "video") {
                    return driver.fail_task("Video did not publish Matroska without JSON");
                }
                completed(
                    "video",
                    [snapshot.operation.terminal.completed as f64, 0.0, 0.0, 0.0],
                );
                self.generation = snapshot.operation.generationfrontier;
                self.workflow_step(driver, Step::Pixels(Picture::Video, 0))
            }
            Step::Restarted
                if prediction.is_some_and(|value| {
                    value.operation.generationfrontier > self.generation
                        && value.operation.active
                        // The fixture is 2 fps: pass a source-time keyframe so
                        // Stop tests a completed cluster, not an unfinished tail.
                        && value.operation.progress.completed >= 4
                }) =>
            {
                self.workflow_step(driver, Step::Stop)
            }
            Step::Stop if model.compute_stop_available(FeatureId::Predict) => {
                self.workflow_control(widgets, driver, primary(FeatureId::Predict))
            }
            Step::Stopped
                if prediction.is_some_and(|value| {
                    !value.operation.active
                        && value.operation.terminal.outcome == ComputeOperationOutcome::Cancelled
                }) =>
            {
                if !prediction_output_evidence(prediction.unwrap(), "stop") {
                    return driver
                        .fail_task("Stopped video did not retain its partial Matroska output");
                }
                completed(
                    "stop",
                    [
                        prediction.unwrap().operation.terminal.completed as f64,
                        0.0,
                        0.0,
                        0.0,
                    ],
                );
                self.workflow_step(driver, Step::Pixels(Picture::Stop, 0))
            }
            Step::Export => self.workflow_control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Export),
            ),
            Step::PrepareExport
                if active == FeatureId::Export
                    && settled
                    && settings.draft.as_ref().is_some_and(|draft| {
                        model.model_selection_available(draft, FeatureId::Export)
                    }) =>
            {
                self.generation = model
                    .workflow
                    .export
                    .as_ref()
                    .map_or(0, |operation| operation.generationfrontier);
                driver.phase = Phase::Workflows(Step::StartExport);
                Task::done(RootMessage::ModelSelection(
                    FeatureId::Export,
                    crate::view::workflow::model_card::Message::WeightsPrepare,
                ))
            }
            Step::StartExport
                if settings.draft.as_ref().is_some_and(|draft| {
                    model.compute_start_available(draft, FeatureId::Export)
                }) =>
            {
                self.workflow_control(widgets, driver, primary(FeatureId::Export))
            }
            Step::Exporting
                if model.workflow.export.as_ref().is_some_and(|operation| {
                    operation.generationfrontier > self.generation && operation.active
                }) =>
            {
                if self.export_pixels {
                    self.workflow_step(driver, Step::StopExport)
                } else {
                    self.workflow_control(widgets, driver, primary(FeatureId::Export))
                }
            }
            Step::StopExport if model.compute_stop_available(FeatureId::Export) => {
                self.workflow_control(widgets, driver, primary(FeatureId::Export))
            }
            Step::ExportStopped
                if model.workflow.export.as_ref().is_some_and(|operation| {
                    !operation.active
                        && operation.terminal.outcome == ComputeOperationOutcome::Cancelled
                }) =>
            {
                completed(
                    if self.export_narrow {
                        "export_stop_narrow_dark"
                    } else {
                        "export_stop"
                    },
                    [
                        model.workflow.export.as_ref().unwrap().generationfrontier as f64,
                        0.0,
                        0.0,
                        0.0,
                    ],
                );
                self.workflow_step(
                    driver,
                    if self.export_narrow {
                        Step::ExportReturn
                    } else {
                        Step::Theme
                    },
                )
            }
            Step::Dark if active == FeatureId::Train && settled => {
                driver.phase = Phase::Workflows(Step::DarkReady);
                Task::done(RootMessage::Settings(settings::Message::DarkModeChanged(
                    true,
                )))
            }
            Step::DarkReady
                if settled
                    && settings
                        .draft
                        .as_ref()
                        .is_some_and(|value| value.ui.darkmode) =>
            {
                completed("theme", [1.0, 0.0, 0.0, 0.0]);
                Task::batch([
                    self.workflow_step(driver, Step::Pixels(Picture::Theme, 0)),
                    iced::advanced::widget::operate(GpuLayout::new(FeatureId::Train, "dark")),
                ])
            }
            Step::Narrow => {
                match annotation_layout_scale(driver.input_scale, model.window_width as f32, true) {
                    Ok(scale) => {
                        self.narrow_scale = scale;
                        driver.phase = Phase::Workflows(Step::NarrowReady);
                        Task::done(RootMessage::Settings(settings::Message::UiScaleChanged(
                            scale,
                        )))
                        .chain(Task::done(RootMessage::Settings(
                            settings::Message::UiScaleReleased,
                        )))
                    }
                    Err(_) => driver.fail_task("Workflow cannot reach its minimum-width layout"),
                }
            }
            Step::NarrowReady
                if settled && (driver.input_scale - self.narrow_scale).abs() < 0.001 =>
            {
                self.export_narrow = true;
                Task::batch([
                    self.workflow_step(driver, Step::Export),
                    iced::advanced::widget::operate(GpuLayout::new(FeatureId::Train, "narrow")),
                ])
            }
            Step::Pixels(picture, index) => {
                // Navigation settles independently of the click that selected Train.
                // Reveal against the destination tree, including its retained scroll.
                if (picture.chart() || picture == Picture::Progress) && active != FeatureId::Train {
                    return Task::none();
                }
                self.caption_patches.clear();
                self.caption_receipt = None;
                self.gallery_tile.clear();
                self.confidence_facts.clear();
                if picture.chart() {
                    if widgets.location_pending() {
                        return Task::none();
                    }
                    let metrics = self
                        .source_fixture
                        .as_ref()
                        .map_or_else(|| router.train.metrics(), |fixture| &fixture.metrics);
                    let kind = match picture {
                        Picture::Sources => Some(Chart::Ap),
                        Picture::Performance => Some(chart_grid::PERFORMANCE[index as usize]),
                        _ => None,
                    };
                    let plot = some_or_wait!(metrics.visible_plot(kind));
                    self.curve.capture(plot, driver.input_scale);
                    self.pixel_source = 0;
                    self.pixel_presentation = 0;
                    let area = plot.plot_area_control_id();
                    return self.workflow_control(widgets, driver, area);
                }
                self.curve.samples.clear();
                if picture == Picture::Progress {
                    self.pixel_source = 0;
                    self.pixel_presentation = 0;
                } else {
                    let surface = some_or_wait!(surface);
                    let drawn = if matches!(
                        picture,
                        Picture::Validation | Picture::Detail | Picture::Confidence
                    ) {
                        crate::presentation_surface::drawable_validation(surface)
                            .filter(|(_, content)| {
                                // Native completion can precede the graphics handoff.
                                // Measure the view only when its paired image has
                                // the requested atlas/detail shape and overlay state.
                                content.metadata.detail == (picture == Picture::Detail)
                                    && (!self.restoration_pixels
                                        || content.metadata.frame.revision
                                            == self.restoration_revision)
                                    && (picture != Picture::Confidence
                                        || (content.metadata.display.confidencethreshold
                                            == if index == 7 { 1.0 } else { 0.0 }
                                            && !content.metadata.overlays.groundtruthlayer
                                            && content.metadata.overlays.predictionlayer))
                                    && (picture == Picture::Confidence
                                        || (
                                            content.metadata.overlays.groundtruthlayer,
                                            content.metadata.overlays.predictionlayer,
                                        ) == layer_selection(self.validation_layer))
                                    && validation.is_some_and(|snapshot| {
                                        content.metadata.overlays == snapshot.overlays
                                    })
                                    && (picture != Picture::Detail
                                        || !content.metadata.overlays.predictionboxes)
                            })
                            .and_then(|(surface, content)| {
                                let receipt =
                                    super::probe::current_receipt(&picture.control(index))?;
                                if receipt.surface.frame != surface.frame {
                                    return None;
                                }
                                if picture == Picture::Confidence {
                                    let scores: Vec<_> = content
                                        .metadata
                                        .samples
                                        .iter()
                                        .filter(|s| s.available)
                                        .flat_map(|s| &s.labels)
                                        .filter(|l| !l.groundtruth)
                                        .map(|l| l.confidence)
                                        .collect();
                                    self.confidence_facts.extend([
                                        content.metadata.display.confidencethreshold as f64,
                                        scores.len() as f64,
                                        scores.iter().copied().fold(f32::INFINITY, f32::min) as f64,
                                        scores.iter().copied().fold(f32::NEG_INFINITY, f32::max)
                                            as f64,
                                        content.metadata.frame.cleanrevision as f64,
                                        self.confidence_generation as f64,
                                        model.settings_snapshot.as_ref().unwrap().revision as f64,
                                    ]);
                                }
                                validation_caption_patches(
                                    &content,
                                    &receipt,
                                    index,
                                    &mut self.caption_patches,
                                );
                                self.caption_receipt = Some(receipt);
                                Some(surface)
                            })
                    } else if picture == Picture::Gallery {
                        ready_gallery_tile(model).map(|(receipt, tile)| {
                            let surface = receipt.surface;
                            self.gallery_tile.extend(tile);
                            self.caption_receipt = Some(receipt);
                            surface
                        })
                    } else {
                        crate::presentation_surface::drawable_prediction(surface)
                            .map(|(surface, _)| surface)
                    };
                    let Some(frame) = drawn.and_then(|value| value.frame) else {
                        reporting::emit(|sink| {
                            let candidate =
                                crate::presentation_surface::drawable_validation(surface);
                            sink.record(
                                "integration.workflow.pixel_wait",
                                &picture.control(index),
                                &format!(
                                    "picture={picture:?}; foreground={:?}; surface={:?}; native(detail,selected,content,overlays)={:?}; drawn(frame,detail,selected,content,overlays)={:?}; receipt={:?}",
                                    model.foreground_visual(),
                                    surface.frame,
                                    validation.map(|snapshot| (
                                        snapshot.detail,
                                        &snapshot.selected,
                                        snapshot.contentidentity,
                                        &snapshot.overlays,
                                    )),
                                    candidate.as_ref().map(|(surface, content)| (
                                        surface.frame,
                                        content.metadata.detail,
                                        &content.metadata.selected,
                                        content.metadata.contentidentity,
                                        &content.metadata.overlays,
                                    )),
                                    super::probe::current_receipt(&picture.control(index))
                                        .map(|receipt| receipt.surface.frame),
                                ),
                                [
                                    u64::from(index),
                                    u64::from(self.validation_layer),
                                    self.restoration_revision,
                                    u64::from(self.restoration_pixels),
                                ],
                            )
                        });
                        return Task::none();
                    };
                    self.pixel_source = frame.content_sequence;
                    self.pixel_presentation = frame.presentation_revision;
                }
                self.workflow_control(widgets, driver, picture.control(index))
            }
            _ => Task::none(),
        }
    }
}

/// Construct an immediate settings edit for compiled or single-image prediction media output.
fn media_saving(
    model: &ApplicationModel,
    settings: &settings::SettingsModel,
    kind: SourceKind,
    enabled: bool,
) -> RootMessage {
    use crate::generated::settings_access::{
        PredictDraft, field_workflows::field_predict::field_saving,
    };
    let draft = PredictDraft::optional(
        settings.draft.as_ref(),
        model.workflow_settings_edit_available(FeatureId::Predict),
        settings.scope(),
    );
    let edit = if kind == SourceKind::CompiledDataset {
        draft
            .bind(field_saving::field_compiled_enabled::FIELD)
            .edit(enabled)
    } else {
        draft
            .bind(field_saving::field_single_enabled::FIELD)
            .edit(enabled)
    };
    let action = crate::view::predict::output::Action::Edit(settings::EditCadence::Immediate, edit);
    RootMessage::Workspace(crate::view::router::Message::Predict(
        crate::view::predict::Message::Saving(action),
    ))
}

/// Read the settled Explore transfer choice when a settings binding exists.
fn explore_transfer(model: &ApplicationModel) -> Option<crate::generated::SourceTransfer> {
    crate::generated::data_loading_binding(
        FeatureId::Explore,
        &model.settings_snapshot.as_ref()?.settingsstate,
    )
    .map(|fields| fields.sourcetransfer.value)
}

/// Check the mounted transfer grid, calibration check mark and keyboard eligibility before input.
#[derive(Clone)]
struct TransferLayout {
    /// Track each choice's identity, bounds, focus eligibility and check mark.
    cells: Vec<(String, Rectangle, bool, bool)>,
    /// Stable control identity for the currently selected transfer value.
    selected: String,
    /// Expect the chosen calibration option to be checked and excluded from Tab traversal.
    calibration: bool,
}
impl TransferLayout {
    /// Prepare an observation slot for each generated source transfer choice.
    fn new(
        field: &crate::generated::WorkflowSettingsField<crate::generated::SourceTransfer>,
        calibration: bool,
    ) -> Self {
        let name = |value| format!("{}.{value:?}", field.constraint.stable_field_id);
        Self {
            cells: crate::generated::SOURCE_TRANSFER_VALUES
                .iter()
                .map(|&value| (name(value), Rectangle::default(), false, false))
                .collect(),
            selected: name(field.value),
            calibration,
        }
    }
}
impl iced::advanced::widget::Operation<bool> for TransferLayout {
    /// Inspect every descendant for transfer controls and their labels.
    fn traverse(
        &mut self,
        visit: &mut dyn FnMut(&mut dyn iced::advanced::widget::Operation<bool>),
    ) {
        visit(self)
    }
    /// Associate measured button bounds with the matching transfer identity.
    fn container(&mut self, id: Option<&iced::widget::Id>, bounds: Rectangle) {
        if let Some(id) = id
            && let Some(cell) = self.cells.iter_mut().find(|cell| cell.0 == id.to_string())
        {
            cell.1 = bounds;
        }
    }
    /// Check that a keyboard stop occupies the corresponding transfer button rectangle.
    fn focusable(
        &mut self,
        id: Option<&iced::widget::Id>,
        bounds: Rectangle,
        _: &mut dyn iced::advanced::widget::operation::Focusable,
    ) {
        if let Some(id) = id
            && let Some(cell) = self.cells.iter_mut().find(|cell| cell.0 == id.to_string())
        {
            cell.2 = cell.1 == bounds;
        }
    }
    /// Match a check-marked label to the button containing its center.
    fn text(&mut self, _: Option<&iced::widget::Id>, bounds: Rectangle, text: &str) {
        if text.starts_with("✓ ")
            && let Some(cell) = self
                .cells
                .iter_mut()
                .find(|cell| cell.1.contains(bounds.center()))
        {
            cell.3 = true;
        }
    }
    /// Require visible aligned rows of one or two buttons with expected selection and focus
    /// behavior.
    fn finish(&self) -> iced::advanced::widget::operation::Outcome<bool> {
        let mut columns = 0;
        let valid =
            self.cells
                .iter()
                .enumerate()
                .all(|(index, (name, bounds, enabled, checked))| {
                    let selected = self.calibration && name == &self.selected;
                    if bounds.width <= 0.0
                        || bounds.height <= 0.0
                        || *enabled == selected
                        || *checked != selected
                    {
                        return false;
                    }
                    if index == 0 {
                        return true;
                    }
                    let previous = self.cells[index - 1].1;
                    let same_row = (bounds.y - previous.y).abs() < 0.5;
                    if index == 1 {
                        columns = if same_row { 2 } else { 1 };
                    }
                    if index % columns == 0 {
                        (bounds.x - self.cells[0].1.x).abs() < 0.5
                            && bounds.y >= previous.y + previous.height - 0.5
                    } else {
                        same_row && bounds.x >= previous.x + previous.width - 0.5
                    }
                });
        iced::advanced::widget::operation::Outcome::Some(valid)
    }
}

/// Reveal the transfer target only after layout validation, reporting empty bounds on failure.
fn transfer_control(
    widgets: &mut widget_ops::RevealState,
    driver: &Driver,
    field: &crate::generated::WorkflowSettingsField<crate::generated::SourceTransfer>,
    calibration: bool,
    target: Option<crate::generated::SourceTransfer>,
) -> Task<RootMessage> {
    if !widgets.begin_location() {
        return Task::none();
    }
    let control = target
        .map(|value| format!("{}.{value:?}", field.constraint.stable_field_id))
        .unwrap_or_else(|| "deployment.source.NormalizedArray".into());
    let layout = TransferLayout::new(field, calibration);
    let generation = driver.generation;
    widget_ops::after_presentation(())
        .then(move |()| iced::advanced::widget::operate(layout.clone()))
        .then(move |valid| {
            if valid {
                reveal_control(control.clone(), generation, AnnotationReveal::Control)
            } else {
                Task::done(RootMessage::Integration(super::Message::Scoped {
                    generation,
                    receipt: None,
                    message: Box::new(super::Message::Located {
                        input_area: None,
                        control: format!(
                            "{} (transfer grid, check mark or focus eligibility invalid)",
                            control
                        ),
                        bounds: Rectangle::default(),
                    }),
                }))
            }
        })
}

/// Measure validation previews and their overlay controls in a single traversal.
struct ValidationLayout {
    /// Identify the atlas or viewport configuration being inspected.
    stage: &'static str,
    /// Collect named groups, preview geometry and label rectangles together.
    bounds: std::collections::BTreeMap<String, Rectangle>,
}
impl ValidationLayout {
    /// Start a fresh validation layout observation for this configuration.
    fn new(stage: &'static str) -> Self {
        Self {
            stage,
            bounds: Default::default(),
        }
    }
}
impl iced::advanced::widget::Operation<RootMessage> for ValidationLayout {
    /// Visit the complete validation subtree for geometry measurements.
    fn traverse(
        &mut self,
        operate: &mut dyn FnMut(&mut dyn iced::advanced::widget::Operation<RootMessage>),
    ) {
        operate(self);
    }
    /// Retain bounds for the sample atlas and both overlay groups.
    fn container(&mut self, id: Option<&iced::advanced::widget::Id>, bounds: Rectangle) {
        for control in [
            "validate.samples.atlas",
            "validate.gt.group",
            "validate.pred.group",
        ] {
            if id == Some(&iced::advanced::widget::Id::from(control)) {
                self.bounds.insert(control.to_owned(), bounds);
            }
        }
    }
    /// Locate ground truth, detection and preview confidence captions by displayed text.
    fn text(&mut self, _id: Option<&iced::advanced::widget::Id>, bounds: Rectangle, text: &str) {
        if [
            "Ground truth",
            "Detections",
            "Display confidence (preview only)",
        ]
        .contains(&text)
        {
            self.bounds.insert(text.to_owned(), bounds);
        }
    }
    /// Report captured controls and labels separately without issuing a workspace action.
    fn finish(&self) -> iced::advanced::widget::operation::Outcome<RootMessage> {
        for (control, bounds) in &self.bounds {
            reporting::record!(
                if control.starts_with("validate.") {
                    "integration.validation_layout"
                } else {
                    "integration.validation_text"
                },
                control,
                self.stage,
                [bounds.x, bounds.y, bounds.width, bounds.height].map(f64::from),
            );
        }
        iced::advanced::widget::operation::Outcome::None
    }
}

/// Map train, validate, predict and export to their four evidence slots.
fn gpu_index(feature: FeatureId) -> usize {
    match feature {
        FeatureId::Train => 0,
        FeatureId::Validate => 1,
        FeatureId::Predict => 2,
        FeatureId::Export => 3,
        _ => unreachable!(),
    }
}
/// Resolve the stable control prefix for a compute workflow.
fn gpu_name(feature: FeatureId) -> &'static str {
    match feature {
        FeatureId::Train => "train",
        FeatureId::Validate => "validate",
        FeatureId::Predict => "predict",
        FeatureId::Export => "export",
        _ => unreachable!(),
    }
}
/// Read native training, validation or prediction request precision.
fn workflow_precision(
    feature: FeatureId,
    settings: &crate::generated::GuiSettingsState,
) -> crate::generated::ComputePrecision {
    match feature {
        FeatureId::Train => settings.workflows.train.request.precision,
        FeatureId::Validate => settings.workflows.validate.request.precision,
        FeatureId::Predict => settings.workflows.predict.request.precision,
        _ => unreachable!(),
    }
}
/// Convert the selected compute precision to its radio button suffix.
fn precision_suffix(precision: crate::generated::ComputePrecision) -> &'static str {
    match precision {
        crate::generated::ComputePrecision::Float32 => "fp32",
        crate::generated::ComputePrecision::Float16 => "fp16",
        crate::generated::ComputePrecision::BFloat16 => "bf16",
    }
}
/// Collect GPU card, output and precision geometry with keyboard eligibility.
struct GpuLayout {
    /// Restrict measurements to controls belonging to this compute workflow.
    feature: FeatureId,
    /// Label the active viewport or theme used for GPU measurement.
    stage: &'static str,
    /// Pair each measured rectangle with matching focus eligibility.
    bounds: std::collections::BTreeMap<String, (Rectangle, bool)>,
}
impl GpuLayout {
    /// Initialize an empty GPU layout inspection for one workflow and presentation.
    fn new(feature: FeatureId, stage: &'static str) -> Self {
        Self {
            feature,
            stage,
            bounds: Default::default(),
        }
    }
}
impl iced::advanced::widget::Operation<RootMessage> for GpuLayout {
    /// Walk all child widgets to discover GPU controls and caption geometry.
    fn traverse(
        &mut self,
        operate: &mut dyn FnMut(&mut dyn iced::advanced::widget::Operation<RootMessage>),
    ) {
        operate(self);
    }
    /// Capture the output and GPU cards and their precision option rectangles.
    fn container(&mut self, id: Option<&iced::advanced::widget::Id>, bounds: Rectangle) {
        for suffix in [
            "card.output",
            "card.gpu",
            "precision.fp32",
            "precision.fp16",
            "precision.bf16",
        ] {
            let control = format!("{}.{suffix}", gpu_name(self.feature));
            if id == Some(&iced::advanced::widget::Id::from(control.clone())) {
                self.bounds.insert(control, (bounds, false));
            }
        }
    }
    /// Mark keyboard eligibility when a focusable widget matches the measured rectangle.
    fn focusable(
        &mut self,
        id: Option<&iced::widget::Id>,
        bounds: Rectangle,
        _: &mut dyn iced::advanced::widget::operation::Focusable,
    ) {
        if let Some((actual, eligible)) = id.and_then(|id| self.bounds.get_mut(&id.to_string())) {
            *eligible = *actual == bounds;
        }
    }
    /// Associate precision captions only with options containing the text center.
    fn text(&mut self, _: Option<&iced::widget::Id>, bounds: Rectangle, text: &str) {
        if matches!(text, "FP32" | "AMP FP16" | "AMP BF16")
            && self.bounds.iter().any(|(control, (radio, _))| {
                control.contains(".precision.") && radio.contains(bounds.center())
            })
        {
            self.bounds.insert(
                format!("{}.label.{text}", gpu_name(self.feature)),
                (bounds, false),
            );
        }
    }
    /// Report all geometry and include precision keyboard eligibility for the light layout.
    fn finish(&self) -> iced::advanced::widget::operation::Outcome<RootMessage> {
        for (control, (bounds, eligible)) in &self.bounds {
            reporting::emit(|sink| {
                if self.stage == "light" && control.contains(".precision.") {
                    sink.record(
                        "integration.workflow_precision_focus",
                        control,
                        "editable",
                        [f64::from(u8::from(*eligible)), 0.0, 0.0, 0.0],
                    );
                }
                sink.record(
                    "integration.workflow_gpu_layout",
                    control,
                    self.stage,
                    [
                        bounds.x as f64,
                        bounds.y as f64,
                        bounds.width as f64,
                        bounds.height as f64,
                    ],
                )
            });
        }
        iced::advanced::widget::operation::Outcome::None
    }
}
