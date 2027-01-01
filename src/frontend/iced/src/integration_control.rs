use crate::generated::{
    FeatureId, IntegrationProgressClass, IntegrationScreenScenario, IntegrationSender,
    integration_receipt_valid,
};
use crate::integration_control::probe::{reset_observer, surface_draw_stream};
use crate::integration_control::widget_ops::click;
use crate::message::Message as RootMessage;
use crate::view::{annotation, explore, train};
use crate::view_model::{ApplicationModel, ConnectionState};
use iced::advanced::widget::operation::InputArea;
use iced::{Rectangle, Task};
/// Unwrap an observation or return an empty task until the next ordinary wake.
macro_rules! some_or_wait {
    ($observation:expr $(,)?) => {
        match $observation {
            Some(value) => value,
            None => return iced::Task::none(),
        }
    };
}

mod dataset_presentation;
/// Exercise settings, navigation and application lifetime through the installed controls.
mod lifecycle;
pub(crate) use dataset_presentation::{
    TextKind as DatasetTextKind, observe_text as observe_dataset_text,
};
mod pixel_checks;
mod probe;
/// Check retained Explore state across redraws, replacements and input.
mod retained;
mod widget_ops;
pub use pixel_checks::{AtlasDraw, FpsPixelOutcome, ProbeOutcome};
pub(crate) use pixel_checks::{report_atlas_draw, sample_boundary_pixels};
#[cfg(target_arch = "wasm32")]
pub(crate) use probe::inspected_products;
#[cfg(test)]
pub(crate) use probe::tests::ProbeFixture;
pub use probe::{ProbeReceipt, ViewerDraw};
pub(crate) use probe::{record_probe_draw, report_surface_draw, report_workspace_fps};
/// Drive annotation editing and verify its rendered results.
mod annotation_checks;
/// Compare annotation images and metadata with the expected document.
mod annotation_product;
mod reporting;
pub(crate) use reporting::metric_projection as report_metric_projection;
pub(crate) use reporting::primary_action_draw;
pub(crate) use reporting::rendered::{
    ButtonSample, observe_card, observe_checkbox, observe_navigation,
};
pub(crate) mod status;
pub(crate) mod training_fixture;
mod workflows;

thread_local! {
    //// Enable draw notifications to the browser driver on this thread.
    static DRIVER_ENABLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
    //// Permit fixture pixel checks while reporting is active.
    static PIXEL_FIXTURE_ENABLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
    //// Gate diagnostic collection on the current UI thread.
    static REPORTING_ENABLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
    //// Observe atlas completion without injecting another input event.
    static COMPLETION_WITHOUT_INPUT: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

/// Configure reporting and pixel checks, cancelling outstanding observations when disabled.
pub(crate) fn initialize_reporting(enabled: bool, pixel_fixture: bool) {
    let disabling = !enabled && reporting_enabled();
    REPORTING_ENABLED.with(|flag| flag.set(enabled));
    if disabling {
        crate::presentation_surface::reset_reconstruction_probe();
        // Cancellation belongs to the still-running scenario, even though its
        // diagnostic receipts are about to retire. It also wakes pre-capture FPS.
        let output = probe::scenario_output();
        if let Some(mut output) = output {
            output.receipt = None;
            output.probe = None;
            output.send(Message::ReportingDisabled);
        }
        reset_observer();
    }
    PIXEL_FIXTURE_ENABLED.with(|flag| flag.set(enabled && pixel_fixture));
    #[cfg(target_arch = "wasm32")]
    initialize_js(enabled);
    COMPLETION_WITHOUT_INPUT.with(|flag| flag.set(false));
}

/// Check whether this thread should collect integration evidence.
pub(crate) fn reporting_enabled() -> bool {
    REPORTING_ENABLED.with(std::cell::Cell::get)
}

/// Report a revealed widget's identity and scroll bounds.
pub(crate) fn report_focus_reveal(
    id: &iced::advanced::widget::Id,
    bounds: &crate::view::shared::scroll::ControlBounds,
) {
    reporting::record!(
        "integration.focus_reveal",
        &format!("{id:?}"),
        &format!("{bounds:?}"),
        [0.0; 4],
    );
}

/// Send paired source and presentation revisions to an enabled browser driver.
pub(crate) fn notify_driver_draw(
    control: &'static str,
    source_revision: u64,
    presentation_revision: u64,
) {
    if !DRIVER_ENABLED.with(std::cell::Cell::get) {
        return;
    }
    #[cfg(target_arch = "wasm32")]
    driver_draw_js(control, source_revision, presentation_revision);
    #[cfg(not(target_arch = "wasm32"))]
    let _ = (control, source_revision, presentation_revision);
}

/// Locate the dataset controls in the Explore layout.
pub const EXPLORE_DATASET_PANE: &str = explore::DATASET_PANE_ID;
/// Target the Explore inspector during pane measurements.
pub const EXPLORE_DETAILS_PANE: &str = explore::DETAILS_PANE_ID;
/// Dismiss the Explore detail view through its regular control.
pub const EXPLORE_DETAIL_CLOSE: &str = explore::DETAIL_CLOSE_ID;

/// Associate atlas observations and pointer input with the gallery workspace.
const EXPLORE_GALLERY: &str = explore::GALLERY_WORKSPACE_ID;

/// Schedule an annotation action through the application workspace router.
fn annotation_message(message: annotation::Message) -> Task<RootMessage> {
    Task::done(RootMessage::Workspace(
        crate::view::router::Message::Annotation(message),
    ))
}

/// Deliver an Explore action through ordinary workspace message handling.
fn explore_message(message: explore::Message) -> Task<RootMessage> {
    Task::done(RootMessage::Workspace(
        crate::view::router::Message::Explore(message),
    ))
}

/// Record label RGB, catalog size and overlay flags against the displayed frame.
pub(crate) fn report_viewer_label(
    category: u16,
    color: iced::Color,
    catalog_count: usize,
    overlay: &crate::generated::ExploreOverlay,
    frame: crate::presentation_surface::FrameReady,
    detail: bool,
) {
    reporting::record!(
        "integration.viewer_label_rgb",
        explore::DETAIL_LABELS_ID,
        "actual-iced-label",
        [
            f64::from(category),
            f64::from(color.r),
            f64::from(color.g),
            f64::from(color.b),
        ],
    );
    reporting::record!(
        "integration.viewer_label_catalog",
        explore::DETAIL_LABELS_ID,
        "full-native-catalog",
        [
            f64::from(category),
            catalog_count as f64,
            f64::from(u8::from(overlay.showboxes)),
            f64::from(u8::from(overlay.showmasks)),
        ],
    );
    reporting::record!(
        "integration.viewer_label_frame",
        explore::DETAIL_LABELS_ID,
        if detail {
            "exact-scene-product"
        } else {
            "gallery-atlas"
        },
        [
            frame.presentation_revision,
            frame.content_sequence,
            frame.content_session,
            u64::from(overlay.showboxes),
        ],
    );
}
/// Toggle augmentation through the rendered Explore controls.
pub const EXPLORE_AUGMENTATION_TOGGLE: &str = explore::AUGMENTATION_TOGGLE_ID;
/// Request a different augmentation of the selected sample.
pub const EXPLORE_AUGMENTATION_REROLL: &str = explore::AUGMENTATION_REROLL_ID;
/// Change gallery order through the dataset shuffle action.
pub const EXPLORE_RESHUFFLE: &str = explore::RESHUFFLE_ID;
/// Select the original image for comparison with processed detail.
pub const EXPLORE_DETAIL_ORIGINAL: &str = explore::DETAIL_ORIGINAL_ID;
/// Locate basic, fast and neural upscaling controls in scenario order.
pub const EXPLORE_UPSCALE_ACTIONS: [&str; 3] = [
    explore::DETAIL_UPSCALE_BASIC_ID,
    explore::DETAIL_UPSCALE_FAST_ID,
    explore::DETAIL_UPSCALE_NEURAL_ID,
];

// Fixture demand windows are disjoint and separated beyond the native four
// neighbour rows. This does not change the producer's admission/cache policy.

/// Match annotation pointer events to the document workspace.
const ANNOTATION_SURFACE: &str = annotation::WORKSPACE_ID;

/// Route asynchronous input, layout and rendering results back to the active scenario.
#[derive(Debug, Clone)]
pub enum Message {
    /// Apply a metrics update to the isolated training fixture.
    TrainingFixture(
        /// Chart interaction or projection update for the fixture.
        crate::view::metrics::Message,
    ),
    /// Compare copied status selection text with the expected excerpt.
    StatusSelectionRead(
        /// Shared clipboard contents or the selection read error.
        Result<std::sync::Arc<iced::clipboard::Content>, iced::clipboard::Error>,
    ),
    /// Check the complete notice copied by the status action.
    StatusClipboardRead(
        /// Text returned after Copy, or the clipboard failure.
        Result<std::sync::Arc<iced::clipboard::Content>, iced::clipboard::Error>,
    ),
    /// Submit one dataset render for layout and observation-budget checks.
    DatasetDrawn(
        /// Geometry and presentation facts captured together during the draw.
        dataset_presentation::Frame,
    ),
    /// Complete a dataset canvas check if its request still matches.
    DatasetPixels(
        /// Distinguish this capture from earlier requests for the same view.
        u64,
        /// Identify the dataset state sampled by the browser.
        u16,
        /// Report observed pixel counts, invalidation or failure.
        pixel_checks::ProbeOutcome,
    ),
    /// Toggle the dataset fixture's diagnostics disclosure.
    DatasetDisclosureToggle,
    /// Release the dataset input wait or fail an invalidated delivery.
    DatasetInputDelivered(
        /// Input step to enter after successful dispatch.
        u8,
        /// Whether the browser completed the requested dataset interaction.
        bool,
    ),
    /// Apply canvas evidence for a primary button only while its draw remains current.
    PrimaryActionPixels {
        /// Stable identity of the sampled action.
        control: String,
        /// Whether the rendered button showed the active appearance.
        active: bool,
        /// Draw token checked before lifecycle and workflow consumers receive the result.
        token: u32,
    },
    /// Return measured status geometry for the waiting exercise.
    StatusMeasured {
        /// Status operation that requested the layout pass.
        stage: u32,
        /// Widget rectangles in the exercise's requested order.
        bounds: Vec<Rectangle>,
    },
    /// Resume a status interaction after browser input finishes.
    #[cfg(target_arch = "wasm32")]
    StatusExercised {
        /// Exercise step that initiated the browser action.
        stage: u32,
        /// Whether the requested status gesture succeeded.
        success: bool,
    },
    /// Request widget bounds for a drawn primary action.
    PrimaryActionMeasure {
        /// Name of the action frame to locate.
        control: String,
        /// Associate the measurement with its original button draw.
        token: u32,
    },
    /// Supply primary action geometry for browser pixel sampling.
    PrimaryActionMeasured {
        /// Action whose frame and label were measured.
        control: String,
        /// Reject results from a superseded action draw.
        token: u32,
        /// Frame, button, viewport and label rectangles in that order.
        bounds: [Rectangle; 4],
    },
    /// Resume validation confidence editing after browser input.
    #[cfg(any(target_arch = "wasm32", test))]
    ConfidenceInputDelivered(
        /// Confidence edit step awaiting delivery.
        u8,
        /// Whether the confidence control received the scripted input.
        bool,
    ),
    /// Return canvas evidence for a live screen checkpoint.
    ScreenPixels(
        /// Identify the screen condition under inspection.
        workflows::live_screen::Check,
        /// Pixel observations or the reason sampling did not complete.
        ProbeOutcome,
    ),
    /// Resolve a Live review capture against its initiating receipt.
    ReviewPixels(
        /// Select the review image or control being checked.
        workflows::live_review::Pixel,
        /// Browser result for the requested review sample.
        ProbeOutcome,
    ),
    /// Report completion of a scripted Live review gesture.
    #[cfg(any(target_arch = "wasm32", test))]
    ReviewDelivered(
        /// Review step that issued the gesture.
        workflows::live_review::Stage,
        /// Whether review input completed before the request was invalidated.
        bool,
    ),
    /// Report whether the requested screen transition settled.
    #[cfg(any(target_arch = "wasm32", test))]
    ScreenSettled(
        /// Screen checkpoint awaiting presentation stability.
        workflows::live_screen::Check,
        /// Whether the browser reached the requested settled state.
        bool,
    ),
    /// Resume a screen check after input dispatch.
    #[cfg(any(target_arch = "wasm32", test))]
    ScreenInputDelivered(
        /// Screen operation that scheduled the input.
        workflows::live_screen::Check,
        /// Whether the requested screen input completed successfully.
        bool,
    ),
    /// Notify the keypoint scenario of camera crop input completion.
    #[cfg(any(target_arch = "wasm32", test))]
    CameraCropInputDelivered(
        /// Whether the browser delivered the crop gesture.
        bool,
    ),
    /// Complete a Train from-scratch appearance check.
    ScratchPixels {
        /// Mode transition whose appearance is under test.
        stage: u8,
        /// Control position within this mode's sample sequence.
        index: u8,
        /// Observed colors or invalidation of the scratch capture.
        outcome: ProbeOutcome,
    },
    /// Resolve a workflow image check against its expected sample.
    WorkflowPixels {
        /// Kind of workflow view captured by the browser.
        picture: workflows::Picture,
        /// Distinguish successive samples of the same workflow view.
        index: u8,
        /// Outcome of the workflow canvas comparison.
        outcome: ProbeOutcome,
    },
    /// Begin checking the workspace frame-rate overlay after a draw.
    WorkspaceFpsDrawn(
        /// Clipped overlay geometry, theme and measured frame interval.
        reporting::FpsEvidence,
    ),
    /// Return the canvas result for the frame-rate overlay.
    WorkspaceFpsPixels(
        /// Distinguish captured evidence from cancellation, invalidation or failure.
        FpsPixelOutcome,
    ),
    /// Cancel pending frame-rate observations when reporting stops.
    ReportingDisabled,
    /// Bind a callback to one scenario run and optionally one draw.
    Scoped {
        /// Run identity used to discard callbacks from prior scenarios.
        generation: u64,
        /// Optional draw evidence required to accept this completion.
        receipt: Option<ProbeReceipt>,
        /// Owned callback payload unwrapped after scope validation.
        message: Box<Message>,
    },
    /// Tie a pending completion to the particular probe that requested it.
    ProbeCompleted {
        /// Shared identity compared by allocation to reject replaced probes.
        owner: std::sync::Arc<()>,
        /// Result released only after probe ownership is confirmed.
        message: Box<Message>,
    },
    /// Wake the next phase after a local transition without waiting for redraw.
    Advance,
    /// Notify workflow checks that a redraw opportunity occurred.
    WorkflowRedraw,
    /// Resume the current numeric or scrolling exercise after wheel dispatch.
    NumberWheelDelivered,
    /// Complete a pending Enter or Space activation.
    KeyboardActivated(
        /// Whether keyboard traversal and activation succeeded.
        bool,
    ),
    /// Continue chart checks after the browser input and render callback.
    ChartInputDelivered(
        /// Whether the chart interaction remained valid through delivery.
        bool,
    ),
    /// Return widget-tree evidence for the training chart layout.
    ChartGridMeasured(
        /// Measured plot positions and dimensions for the grid check.
        workflows::chart_grid::Observation,
    ),
    /// Signal delivery of malformed text to the numeric editor.
    NumberInvalidDelivered,
    /// Resolve preparation of the Explore integer paste fixture.
    NumberClipboardPrepared {
        /// Settings revision recorded before the clipboard write.
        revision: u64,
        /// Clipboard write success or failure before the paste shortcut.
        result: Result<(), iced::clipboard::Error>,
    },
    /// Signal completion of the numeric paste shortcut.
    NumberPasteDelivered(
        /// Whether the browser delivered the paste gesture.
        bool,
    ),
    /// Verify the numeric editor's own clipboard read.
    NumberPasteRead {
        /// Stable identifier of the editor that requested paste.
        target: String,
        /// Shared clipboard value or read failure observed by the editor.
        result: Result<std::sync::Arc<iced::clipboard::Content>, iced::clipboard::Error>,
    },
    /// Release the retained gallery gesture wait after mouse dispatch.
    GalleryMouseDelivered,
    /// Compare rendered upscale detail with the requested source and presentation.
    UpscalePixels {
        /// Content sequence of the sampled source image.
        source: u64,
        /// Presentation revision displaying the upscale result.
        presentation: u64,
        /// Canvas comparison evidence for the processed detail image.
        outcome: ProbeOutcome,
    },
    /// Return the geometry and input region of a requested widget.
    Located {
        /// Stable widget identity checked against the waiting phase.
        control: String,
        /// Located control rectangle in the measured layout.
        bounds: Rectangle,
        /// Optional interactive region used to place browser input.
        input_area: Option<InputArea>,
    },
    /// Associate a rendered surface with its source and presentation.
    SurfaceDrawn {
        /// Display revision carried by the completed surface draw.
        presentation_revision: u64,
        /// Source content sequence rendered by that presentation.
        source_revision: u64,
        /// Optional viewer-specific geometry and metadata from the draw.
        viewer: Option<ViewerDraw>,
    },
    /// Report the visible gallery atlas and its clipping geometry.
    AtlasDrawn {
        /// Content sequence identifying the atlas product.
        source_revision: u64,
        /// Bit mask for boxes, masks and labels in ascending bit order.
        visibility: u8,
        /// Atlas height hidden above the viewport in logical pixels.
        clipped_top: f32,
        /// Atlas height hidden below the viewport in logical pixels.
        clipped_bottom: f32,
        /// Logical pixel height of one square gallery row.
        row_extent: f32,
        /// Retain the exact rendered atlas for subsequent pixel checks.
        receipt: AtlasDraw,
    },
    /// Signal that the gallery workspace rendered a particular frame.
    GalleryDrawn {
        /// Presentation revision observed in the gallery draw.
        presentation_revision: u64,
        /// Gallery content sequence paired with that revision.
        source_revision: u64,
    },
    /// Resolve a source image sample or class swatch against the original annotation request.
    AnnotationPixels {
        /// Source revision of the sampled image, or zero for the class swatch.
        revision: u64,
        /// Expected and matching sample counts, invalidation or failure.
        outcome: ProbeOutcome,
    },
    /// Compare the color sampler's rendered state with its native availability.
    AnnotationControlPixels {
        /// Tool glyph comparison, accepted only when the single expected sample matches.
        outcome: ProbeOutcome,
    },
    /// Complete a gallery pixel sample with its originating draw.
    AtlasPixels {
        /// Original atlas frame and geometry used for sampling.
        receipt: AtlasDraw,
        /// Result of inspecting the requested atlas regions.
        outcome: ProbeOutcome,
    },
    /// Resolve the rendered atlas composition check.
    AtlasComposition {
        /// Draw that supplied the sampled overlay and image positions.
        receipt: AtlasDraw,
        /// Canvas evidence for how the atlas layers were combined.
        outcome: ProbeOutcome,
    },
}

/// Borrow a newer settings snapshot only after all local edits settle.
fn settled_settings_snapshot<'a>(
    model: &'a ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
    after_revision: u64,
) -> Option<&'a crate::generated::SettingsUiState> {
    if settings.has_local_edits() {
        return None;
    }
    model
        .settings_snapshot
        .as_ref()
        .filter(|snapshot| snapshot.revision > after_revision)
}

/// Return baseline, draft or applied fallback, applied scale and snapshot revision for diagnostics.
fn ui_scale_evidence(
    model: &ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
    baseline: f32,
    applied: f32,
) -> [f64; 4] {
    [
        f64::from(baseline),
        f64::from(
            settings
                .draft
                .as_ref()
                .map_or(applied, |draft| draft.ui.uiscale),
        ),
        f64::from(applied),
        model
            .settings_snapshot
            .as_ref()
            .map_or(0.0, |snapshot| snapshot.revision as f64),
    ]
}

#[cfg(target_arch = "wasm32")]
#[wasm_bindgen::prelude::wasm_bindgen(module = "/src/integration_control/browser.mjs")]
extern "C" {
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationFpsDraw)]
    //// Bind the rendered counter values to the browser's latest overlay draw.
    fn fps_draw_js(control: &str, values: &[f64]);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationFpsCurrent)]
    //// Check that both the original canvas and counter sample are current.
    fn fps_current_js(receipt: &wasm_bindgen::JsValue, values: &[f64]) -> bool;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationFpsPixels)]
    //// Request overlay dimensions and backing pixels for classification in Rust.
    fn fps_pixels_js(
        receipt: &wasm_bindgen::JsValue,
        values: &[f64],
        scale: f64,
        completed: &wasm_bindgen::JsValue,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationInitialize)]
    //// Install or remove browser reporting hooks and invalidate retired callbacks.
    fn initialize_js(enabled: bool);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationExpectInitialAtlas)]
    //// Arm the first gallery capture to detect intervening input.
    fn expect_initial_atlas_js();
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationExpectExploreWithdrawal)]
    //// Begin observing gallery withdrawal with control replies held.
    fn expect_explore_withdrawal_js();
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationDriver)]
    //// Enable browser input scheduling or retire the driver and its callbacks.
    fn initialize_driver_js(enabled: bool);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationDriverDraw)]
    //// Publish a rendered revision pair to unblock matching pointer actions.
    fn driver_draw_js(control: &str, source: u64, presentation: u64);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationResetScenario)]
    //// Renew browser scenario ownership while preserving driver and reporting enablement.
    fn reset_scenario_js();
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationReceipt)]
    //// Associate a control's draw key and native revisions with the current canvas geometry.
    fn receipt_js(control: &str, receipt: &str, source: u64, presentation: u64);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationProbe)]
    //// Capture the browser owner and draw identity for a later canvas check.
    fn capture_probe_js(control: &str) -> wasm_bindgen::JsValue;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationBoundaryPixels)]
    //// Submit boundary sample points with exact frame identities for diagnostic readback.
    fn boundary_pixels_js(
        points: &[f32],
        fields: &str,
        control: &str,
        source: u64,
        presentation: u64,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationAtlasComposition)]
    //// Compare composited atlas samples against expected colors for this draw.
    fn atlas_composition_js(
        receipt: &wasm_bindgen::JsValue,
        points: &[f32],
        cards: &[u32],
        fields: &str,
        source: u64,
        presentation: u64,
        columns: u32,
        completed: &wasm_bindgen::JsValue,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationAnnotationSwatch)]
    //// Sample an annotation swatch or tool glyph within its CSS bounds.
    fn annotation_swatch_js(
        receipt: &wasm_bindgen::JsValue,
        css_bounds: &[f64],
        color: &[f64],
        control: &str,
        detail: &str,
        button: bool,
        completed: &wasm_bindgen::JsValue,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationAnnotationPixels)]
    //// Check document-space annotation samples against a specific presented canvas.
    fn annotation_pixels_js(
        receipt: &wasm_bindgen::JsValue,
        css_bounds: &[f64],
        extent: &[f64],
        probes: &[f64],
        source: u64,
        presentation: u64,
        completed: &wasm_bindgen::JsValue,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationAtlasPixels)]
    //// Count visible gallery patches and nonblack results for the requested frame.
    fn atlas_pixels_js(
        receipt: &wasm_bindgen::JsValue,
        rectangles: &[f32],
        cards: &[u32],
        fields: &str,
        source_revision: u64,
        presentation_revision: u64,
        completed: &wasm_bindgen::JsValue,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationFullscreen)]
    //// Request entering or leaving browser fullscreen mode.
    fn fullscreen_js(enabled: bool);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationCanvasSize)]
    //// Apply a temporary canvas size in CSS pixels and report admission.
    fn canvas_size_js(width: f64, height: f64) -> bool;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationCanvasSizeSettled)]
    //// Check requested CSS dimensions and backing resolution after resize.
    fn canvas_size_settled_js(width: f64, height: f64) -> bool;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationRestoreCanvasSize)]
    //// Remove temporary sizing and restore the canvas's saved inline styles.
    fn restore_canvas_size_js();
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationFullscreenSettled)]
    //// Require completion of the fullscreen request and matching document state.
    fn fullscreen_settled_js(enabled: bool) -> bool;

    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationUpscalePixels)]
    //// Sample the upscale image checksum and highlighted action pixels.
    fn upscale_pixels_js(
        receipt: &wasm_bindgen::JsValue,
        image_pixels: &[f32],
        button_css: &[f32],
        primary: &[u8],
        source: u64,
        presentation: u64,
        completed: &wasm_bindgen::JsValue,
    );

    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationWorkflowKeys)]
    //// Traverse signed Tab stops or activate the focused control with Enter or Space in a separate
    //// request.
    fn workflow_keys_js(steps: i32, activate: bool, space: bool, completed: &wasm_bindgen::JsValue);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationClick)]
    //// Dispatch a click at finite canvas-relative CSS coordinates, returning zero on rejection.
    fn click_js(x: f64, y: f64) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationKeypointPixels)]
    //// Check keypoint overlays against the requested source and presentation.
    fn keypoint_pixels_js(
        receipt: &wasm_bindgen::JsValue,
        source: u64,
        presentation: u64,
        patches: &[f64],
        region: &[f64],
        empty: bool,
        analyzed: bool,
        stage: &str,
        oks: &[f64],
        completed: &wasm_bindgen::JsValue,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationReport)]
    //// Submit diagnostic identities without rounding them through JavaScript numbers.
    fn completed_ids_js(event: &str, control: &str, detail: &str, a: u64, b: u64, c: u64, d: u64);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationReviewInput)]
    //// Dispatch a Live review gesture against a matching draw receipt.
    fn review_input_js(
        receipt: &wasm_bindgen::JsValue,
        key: &str,
        points: &[f32],
        completed: &wasm_bindgen::JsValue,
    ) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationReviewPixels)]
    //// Check Live review canvas regions for this stage and draw key.
    fn review_pixels_js(
        receipt: &wasm_bindgen::JsValue,
        key: &str,
        stage: &str,
        points: &[f32],
        completed: &wasm_bindgen::JsValue,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationScreenPixels)]
    //// Sample the screen fixture's image and controls against the expected draw.
    fn screen_pixels_js(
        receipt: &wasm_bindgen::JsValue,
        key: &str,
        stage: &str,
        fields: &str,
        facts: &[f64],
        image: &[f32],
        crop: &[f32],
        boxes: &[f32],
        skeleton_bounds: &[f64],
        host: bool,
        completed: &wasm_bindgen::JsValue,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationScratchPixels)]
    //// Inspect a revealed Train control using its mode and expected palette.
    fn scratch_pixels_js(
        control: &str,
        bounds: &[f64],
        palette: &[u8],
        stage: u8,
        index: u8,
        completed: &wasm_bindgen::JsValue,
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationWorkflowPixels)]
    //// Capture a workflow view after presentation opportunities and report observed pixels.
    fn workflow_pixels_js(
        control: &str,
        css_bounds: &[f64],
        chart: bool,
        progress: &[f64],
        source: u64,
        presentation: u64,
        caption_stage: i32,
        caption_case: u32,
        caption_patches: &[f64],
        completed: &wasm_bindgen::JsValue,
        gallery_tile: &[f64],
        confidence: &[f64],
        restored_atlas: bool,
        curve: &[f64],
    );
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationClickAfterSurfaceDraw)]
    //// Queue a click until the required surface revision or an allowed successor appears.
    fn click_after_surface_draw_js(
        x: f64,
        y: f64,
        control: &str,
        source_revision: u64,
        allow_newer: bool,
    ) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationHoverAfterSurfaceDraw)]
    //// Queue pointer movement for the exact requested source draw.
    fn hover_after_surface_draw_js(x: f64, y: f64, control: &str, source_revision: u64) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationSweep)]
    //// Sweep the pointer through a measured rectangle and report dispatch admission.
    fn sweep_js(x: f64, y: f64, width: f64, height: f64) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationWheel)]
    //// Inject wheel input with explicit Control state and pixel or line units.
    fn wheel_js(x: f64, y: f64, delta: f64, control: bool, pixels: bool) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationChartInput)]
    //// Exercise chart zoom or pan and report completion after rendering opportunities.
    fn chart_input_js(
        x: f64,
        y: f64,
        width: f64,
        height: f64,
        pan: bool,
        completed: &wasm_bindgen::JsValue,
    ) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationPresentationSettled)]
    //// Wait two browser animation frames before resuming image checks.
    fn presentation_settled_js(completed: &wasm_bindgen::JsValue);
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationSliderDrag)]
    //// Drag a visible slider through measured positions, returning zero for unusable bounds.
    fn slider_drag_js(x: f64, y: f64, width: f64, height: f64) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationReplaceNumber)]
    //// Replace numeric text through keyboard input, optionally approaching by Tab.
    fn replace_number_js(
        x: f64,
        y: f64,
        value: &str,
        selection_length: u32,
        completed: &wasm_bindgen::JsValue,
        tab_direction: i8,
    ) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationConfidenceInput)]
    //// Schedule a validation confidence edit and notify after delivery and rendering.
    fn confidence_input_js(
        x: f64,
        y: f64,
        action: u8,
        value: &str,
        completed: &wasm_bindgen::JsValue,
    ) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationPasteNumber)]
    //// Focus the numeric control and trigger its ordinary paste shortcut.
    fn paste_number_js(x: f64, y: f64, completed: &wasm_bindgen::JsValue) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationCancelNumberEdit)]
    //// Retire any browser-owned numeric edit still in progress.
    fn cancel_number_edit_js();
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationAnnotationPointer)]
    //// Dispatch an annotation stroke in one to 256 steps, optionally holding the button.
    fn annotation_pointer_js(
        x: f64,
        y: f64,
        width: f64,
        height: f64,
        start_x: f64,
        start_y: f64,
        end_x: f64,
        end_y: f64,
        hold: bool,
        steps: u32,
    ) -> u32;
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationAnnotationRelease)]
    //// Complete the outstanding annotation stroke by releasing its held pointer.
    fn annotation_release_js();
    #[wasm_bindgen::prelude::wasm_bindgen(js_name = mmltkIntegrationWindowClose)]
    //// Queue window closure after two animation frames without waiting for the window to close.
    fn window_close_js() -> u32;
}

/// Identify conflicting fields observed at the same snapshot revision.
pub(crate) fn report_snapshot_conflict(family: &str, revision: u64, fields: &str) {
    reporting::record!(
        "integration.snapshot_conflict",
        family,
        fields,
        [revision as f64, 0.0, 0.0, 0.0],
    );
}

/// Record shader viewport dimensions with source and presentation revisions.
pub(crate) fn report_surface_geometry(
    control: &'static str,
    revision: u64,
    source_revision: u64,
    geometry: Rectangle,
) {
    reporting::record!(
        "integration.surface_geometry",
        control,
        "shader-viewport",
        (
            [revision, source_revision],
            [f64::from(geometry.width), f64::from(geometry.height)],
        ),
    );
}

/// Pair the rendered container size with the exported native frame dimensions.
pub(crate) fn report_surface_container(
    control: &'static str,
    revision: u64,
    source_revision: u64,
    bounds: Rectangle,
    content_width: u32,
    content_height: u32,
) {
    reporting::record!(
        "integration.surface_container",
        control,
        "rendered-contain-container",
        (
            [revision, source_revision],
            [f64::from(bounds.width), f64::from(bounds.height)],
        ),
    );
    reporting::record!(
        "integration.surface_content",
        control,
        "exported-native-frame",
        [
            revision,
            source_revision,
            u64::from(content_width),
            u64::from(content_height),
        ],
    );
}

/// Report the surface's physical-to-logical scale against its revision pair.
pub(crate) fn report_surface_scale(
    control: &'static str,
    revision: u64,
    source_revision: u64,
    scale: f32,
) {
    reporting::record!(
        "integration.surface_scale",
        control,
        "physical-to-logical",
        (
            [revision, source_revision],
            [f64::from(scale), f64::from(scale)],
        ),
    );
}

/// Record annotation input or an admitted Explore pointer with a position.
pub(crate) fn report_workspace_mouse(mouse: &crate::generated::WorkspaceMouse) {
    reporting::emit(|sink| {
        if mouse.source == crate::generated::PresentationSourceKind::Annotation {
            sink.record(
                "integration.annotation_mouse",
                ANNOTATION_SURFACE,
                &format!("epoch={}; point={:?}", mouse.documentepoch, mouse.point),
                [
                    mouse.kind as u8 as u64,
                    mouse.button as u8 as u64,
                    mouse.clickcount as u64,
                    mouse.brushradius as u64,
                ],
            );
            return;
        }
        if mouse.source != crate::generated::PresentationSourceKind::Explore {
            return;
        }
        let Some(point) = &mouse.point else {
            return;
        };
        sink.record(
            "integration.explore_mouse",
            EXPLORE_GALLERY,
            "shared-input-admitted",
            [
                f64::from(point.x),
                f64::from(point.y),
                mouse.kind as u8 as f64,
                mouse.button as u8 as f64,
            ],
        );
    });
}

/// Compute gallery scroll diagnostics lazily while reporting is enabled.
pub(crate) fn report_gallery_scroll(detail: &str, values: impl FnOnce() -> [f64; 4]) {
    reporting::record!(
        "integration.gallery_scroll",
        EXPLORE_GALLERY,
        detail,
        values(),
    );
}

/// Track the annotation copy fixture across changes in UI scale.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum CopyScaleStage {
    /// Check imported annotations in the wide layout.
    Wide,
    /// Inspect wrapping at the scale that produces a narrow layout.
    Narrow,
    /// Return to the original scale after the copy checks.
    Restore,
}
/// Assign each phase to the component responsible for advancing it.
#[derive(Clone, Copy)]
enum PhaseOwner {
    /// Wait for connection, settings and usable window dimensions.
    Bootstrap,
    /// Dispatch a product workflow with its current step.
    Workflows(
        /// Identify the precise subscenario operation to advance.
        workflows::Step,
    ),
    /// Check and restore the workspace frame-rate display.
    Fps,
    /// Handle retained images, gallery interactions and Explore controls.
    Retained,
    /// Run settings, dataset and application lifetime checks.
    Lifecycle,
    /// Exercise annotation controls and document edits.
    Annotation,
    /// Wait for asynchronous completion or remain in a terminal state.
    Callback,
}

/// Declare each scenario phase together with its handler and deadline class.
macro_rules! phases {
    (Workflows($step:ty) $workflow_class:ident;
     $($owner:ident $class:ident {
         $($name:ident $(($($ty:ty),+))? $({$($fields:tt)*})?,)+
     })+) => {
        #[derive(Debug, Clone, PartialEq, Eq)]
        //// Identify the current acceptance operation and retain its continuation data.
        enum Phase {
            Workflows($step),
            $($($name $(($($ty),+))? $({$($fields)*})?,)+)+
        }

        impl Phase {
            //// Resolve the responsible handler and native progress category together.
            fn route(&self) -> (PhaseOwner, IntegrationProgressClass) {
                match self {
                    Self::Workflows(step) => (PhaseOwner::Workflows(*step), IntegrationProgressClass::$workflow_class),
                    $($(| Self::$name { .. })+ => (PhaseOwner::$owner, IntegrationProgressClass::$class),)+
                }
            }

            //// Select the timeout category for the current operation.
            fn deadline_class(&self) -> IntegrationProgressClass {
                self.route().1
            }
        }
    };
}

phases! {
    //// Delegate progress to a product workflow scenario.
    Workflows(
        //// Workflow operation and associated continuation state.
        workflows::Step) Work;
    Bootstrap Startup {
        //// Require connected settings, window dimensions and fixture paths before driving input.
        AwaitBootstrap,
    }
    Fps Interaction {
        //// Wait for an enabled, settled frame counter and matching gallery draw.
        AwaitWorkspaceFps,
        //// Collect counter pixels or rearm after scale or draw changes.
        AwaitWorkspaceFpsPixels,
        //// Reapply the original performance display preference.
        RestoreWorkspaceFps,
        //// Confirm the draft and native snapshot both reflect the restored preference.
        AwaitWorkspaceFpsRestored,
    }
    Lifecycle Work {
        //// Require active native progress before accepting a successful compile.
        AwaitCompileProgress,
        //// Locate the progress display while compilation is still running.
        CompileProgress,
        //// Inspect the busy compile action and exercise Stop on the first run.
        CompileActionWithProgress,
        //// Await successful completion of the replacement compile.
        AwaitCompileCompletion,
    }
    Lifecycle Interaction {
        //// Locate and click the Settings navigation entry.
        SettingsOpen,
        //// Wait for the settings model to report an open dialog.
        AwaitSettings,
        //// Measure the dialog before visiting its controls.
        SettingsModal,
        //// Locate a settings group in display order.
        SettingsGroup(
            //// Zero-based position in the settings group list.
            usize),
        //// Save the applied scale and drag the visible slider.
        SettingsScaleDrag,
        //// Detect a draft scale change during the gesture.
        AwaitSettingsScaleDrag,
        //// Wait for release to apply the edited scale.
        AwaitSettingsScaleRelease,
        //// Require a newer settled snapshot matching the applied scale.
        AwaitSettingsScaleSnapshot,
        //// Wait for the original scale in the draft before releasing.
        AwaitSettingsScaleRestoreDraft,
        //// Check both applied and persisted scale against the baseline.
        AwaitSettingsScaleRestored,
        //// Remember the frame counter preference and click its toggle.
        SettingsShowFps,
        //// Wait for the draft visibility flag to invert.
        AwaitSettingsShowFps,
        //// Verify the changed visibility in a newer settled snapshot.
        AwaitSettingsShowFpsChangedSnapshot,
        //// Click the counter toggle again to restore its baseline.
        SettingsRestoreShowFps,
        //// Observe the restored display preference in the draft.
        AwaitSettingsShowFpsRestored,
        //// Confirm restoration in the persisted settings view.
        AwaitSettingsShowFpsSnapshot,
        //// Measure a numeric setting and its rendered parts.
        SettingsNumeric {
            //// Position within the audited numeric settings.
            index: usize,
            //// Choose the control, label or value with indices zero through two.
            part: usize },
        //// Check the dialog footer before inspecting Reset.
        SettingsFooter,
        //// Locate Reset without modifying the saved settings.
        SettingsReset,
        //// Click the dialog's close control.
        SettingsClose,
        //// Wait for dismissal before navigating to Train.
        AwaitSettingsClosed,
        //// Select Train through the navigation widget.
        TrainNavigation,
        //// Require Train to become active before continuing.
        AwaitTrain,
        //// Select a workflow page once route changes are available.
        PageNavigation(
            //// Destination feature whose navigation control must be clicked.
            FeatureId),
        //// Wait for the router to activate the requested workflow.
        AwaitPage(
            //// Expected active feature after navigation.
            FeatureId),
        //// Measure a named workflow region and record its geometry.
        PageRegion {
            //// Feature whose layout supplies the region.
            page: FeatureId,
            //// Position within that page's measured regions.
            index: usize },
        //// Reveal the current workflow's primary action for sampling.
        PagePrimary(
            //// Feature owning the action under inspection.
            FeatureId),
        //// Wait for primary button evidence when reporting is enabled.
        AwaitPagePrimary(
            //// Page whose action must provide the sample.
            FeatureId),
        //// Inspect Train's model selection card before its children.
        TrainModelCard,
        //// Locate a model card control in the prescribed sequence.
        TrainModelPart(
            //// Index into the model card's measured children.
            usize),
        //// Check model progress placement before moving to other workflows.
        TrainModelProgress,
        //// Navigate back to Train after checking page layouts.
        ReturnTrain,
        //// Resume advanced settings inspection once Train is active.
        AwaitReturnTrain,
        //// Locate an advanced training field and capture numeric baselines when needed.
        AdvancedField(
            //// Position in the advanced control traversal.
            usize),
        //// Click a numeric field edge to test unintended changes.
        AdvancedSpinnerEdge {
            //// Advanced numeric control selected for the edge test.
            index: usize,
            //// Choose the upper edge first and the lower edge second.
            upper: bool },
        //// Check that an edge click preserved the original value.
        AdvancedSpinnerVerify {
            //// Control whose draft value must match its baseline.
            index: usize,
            //// Identify which edge was clicked before verification.
            upper: bool },
        //// Send wheel input over an advanced numeric control.
        AdvancedSpinnerWheel(
            //// Field receiving the wheel gesture.
            usize),
        //// Ensure scrolling did not change the advanced setting.
        AdvancedSpinnerWheelVerify(
            //// Field whose value is compared after scrolling.
            usize),
        //// Replace selected text in an advanced numeric editor.
        AdvancedNumericEdit(
            //// Editor receiving the prepared numeric replacement.
            usize),
        //// Wait for the advanced draft to match the typed target.
        AwaitAdvancedNumericDraft(
            //// Draft member being checked for the edit.
            usize),
        //// Check a newer settled snapshot for the numeric target.
        AwaitAdvancedNumericSnapshot(
            //// Advanced field to read from the persisted settings.
            usize),
        //// Select match-free assignment in the supervision controls.
        AdvancedAssignment,
        //// Confirm the match-free choice in the local training draft.
        AwaitAdvancedAssignmentDraft,
        //// Require native confirmation of the assignment policy.
        AwaitAdvancedAssignmentSnapshot,
        //// Measure one control exposed by match-free assignment.
        AdvancedMatchFree(
            //// Position among the three match-free fields.
            usize),
        //// Invert the current denoising setting using its checkbox.
        AdvancedDenoisingToggle,
        //// Observe the requested denoising state in the draft.
        AwaitAdvancedDenoisingDraft,
        //// Wait for the settled denoising preference before inspecting its fields.
        AwaitAdvancedDenoisingSnapshot,
        //// Locate an individual denoising parameter.
        AdvancedDenoising(
            //// Position among the four denoising controls.
            usize),
        //// Inspect expanded advanced panel geometry without intervening edits.
        AdvancedLayout(
            //// Index spanning panel, supervision and augmentation measurements.
            usize),
        //// Request an inactive operation to produce a real rejection notice.
        TriggerError,
        //// Open the status overlay through its trigger.
        StatusTrigger,
        //// Prepare isolated notices for staged status interactions.
        StatusFixtureBegin,
        //// Switch to the healthy status case or resume Train.
        StatusFixtureEnd,
        //// Read back and compare the complete copied notice.
        AwaitStatusClipboard,
        //// Validate the initial notification before inspecting status controls.
        AwaitStatusNotice,
        //// Locate the open panel before exercising its contents.
        StatusPanel,
        //// Click Copy on the selected notice.
        StatusCopy,
        //// Match the copy completion to the expected notice.
        AwaitStatusCopy,
        //// Remove the notice through its Dismiss button.
        StatusDismiss,
        //// Wait for an empty notice list before proceeding.
        AwaitStatusDismissed,
        //// Scroll to the beginning of the training card.
        TrainCard,
        //// Open the dataset compilation settings.
        CompileOptions,
        //// Check that expansion has exposed the lower dimensions control.
        CompileOptionsVisible {
            //// Remember whether the disclosure was already clicked.
            clicked: bool },
        //// Verify placement of the dataset directory chooser.
        DatasetBrowse,
        //// Save benchmark settings and toggle the dataset override.
        BenchmarkOverride,
        //// Observe the inverted override in the Train draft.
        AwaitBenchmarkOverride,
        //// Verify the native snapshot accepted the override change.
        AwaitBenchmarkChangedSnapshot,
        //// Return the benchmark override to its previous value.
        BenchmarkRestore,
        //// Wait for the original override in the draft.
        AwaitBenchmarkRestored,
        //// Confirm the restored override reached native settings.
        AwaitBenchmarkSnapshot,
        //// Exercise a benchmark option through pointer or keyboard input.
        BenchmarkChoice(
            //// Option and interaction selected by the benchmark sequence.
            usize),
        //// Verify benchmark selection after disclosure and settings updates.
        AwaitBenchmarkChoice(
            //// Choice whose local and native effects are pending.
            usize),
        //// Supply the fixture source through the Train dataset action.
        DatasetSource,
        //// Require the draft source path to equal the requested directory.
        AwaitDatasetSource,
        //// Set the compiled dataset destination through its ordinary action.
        CompiledDirectory,
        //// Check that the draft retained the output directory.
        AwaitCompiledDirectory,
        //// Click a perceptual compilation option in the current configuration.
        PerceptualControl(
            //// Toggle step mapped to the affected perceptual option.
            usize),
        //// Verify accumulated perceptual changes against the original settings.
        AwaitPerceptualControl(
            //// Last applied toggle included in the expected state.
            usize),
        //// Enable explicit image dimensions in the compilation options.
        CompileDimensions,
        //// Require settled dimensions and the corresponding rendered layout.
        AwaitCompileDimensions,
        //// Select the target resize policy through its visible control.
        CompileResizeMode,
        //// Check resize mode after pending settings edits settle.
        AwaitCompileResizeMode,
        //// Submit the fixture's requested training resolution.
        CompileResolution,
        //// Observe that resolution in the draft before checking native state.
        AwaitCompileResolution,
        //// Wait for paths, dimensions and resize policy to agree before compilation.
        AwaitDatasetSettings(
            //// Settings revision observed on entering the dataset check.
            u64),
        //// Reveal and activate the dataset compile action.
        Compile,
        //// Verify the interrupted generation reached a cancelled terminal state.
        AwaitCompileCancelled,
        //// Check dataset fixture layout and pixels before advancing.
        DatasetFixture(
            //// Case offset from the dataset fixture key base.
            u8),
        //// Inspect an expanded or collapsed diagnostics presentation.
        DatasetDisclosure(
            //// Disclosure state index used to match the rendered dataset frame.
            u8),
        //// Drive a measured interaction within the dataset card.
        DatasetInput(
            //// Operation index used to select input and expected rendering.
            u8),
        //// Locate the terminal dataset status before opening Explore.
        DatasetStatus,
    }
    Retained Work {
        //// Detect loss of the viewer connection before testing recovery.
        ViewerAwaitDisconnect,
        //// Verify retained upscale state when the viewer reconnects.
        ViewerReconnect,
        //// Check default upscaling of the 384-pixel square fixture.
        ViewerSquareBasic,
        //// Require gallery mode after leaving the preexisting detail view.
        AwaitExploreGallery,
        //// Wait for Explore preparation and pending settings edits to settle.
        AwaitExplorePreparation(
            //// Snapshot revision that the completed preparation must exceed.
            u64),
        //// Observe a usable opened dataset and its first gallery publication.
        AwaitExploreReady,
        //// Wait for the first gallery patches before changing the grid.
        AwaitExploreInitialPatch {
            //// Minimum Explore state revision for the initial tiles.
            revision: u64,
            //// Earliest image revision eligible for the opening check.
            frame_revision: u64 },
        //// Confirm the measured grid respects the available image capacity.
        AwaitExploreExactGrid(
            //// Baseline snapshot revision before the grid measurement change.
            u64),
        //// Check tile publication after the exact grid measurement.
        AwaitExploreExactGridPatch {
            //// Lower bound on the resized gallery's control revision.
            revision: u64,
            //// Earliest atlas revision acceptable for the resized grid.
            frame_revision: u64 },
        //// Evaluate the draft and native effects of an Explore integer gesture.
        AwaitExploreNumeric {
            //// Integer field under examination.
            index: u8,
            //// Gesture or restoration step whose result is pending.
            step: u8 },
        //// Verify that the gallery adopted shuffled ordering.
        AwaitExplorePolicyOrder(
            //// Explore revision before selecting shuffle.
            u64),
        //// Check the updated lower bound of the dataset range.
        AwaitExplorePolicyRange(
            //// State revision preceding the range edit.
            u64),
        //// Wait for confirmation that overlay classes were cleared.
        AwaitExplorePolicyOverlay(
            //// Baseline revision for hiding all overlay classes.
            u64),
        //// Confirm that all overlay classes are selected.
        AwaitExploreOverlayAll(
            //// Control revision preceding selection of all classes.
            u64),
        //// Verify subset mode after toggling the first class.
        AwaitExploreOverlaySubset(
            //// Revision before the individual class change.
            u64),
        //// Wait for the restored class selection and matching offered image.
        AwaitExploreOverlayRestored(
            //// Explore revision before restoring every class.
            u64),
        //// Require a newer fully drawn gallery with augmentation enabled and the seed still zero.
        AwaitExploreAugmentationToggle {
            //// Control state preceding the augmentation switch.
            revision: u64,
            //// Image revision that must advance when augmentation changes.
            frame_revision: u64 },
        //// Require the augmentation seed to reach one and a fully drawn gallery to replace the
        //// previous atlas.
        AwaitExploreAugmentationReroll {
            //// Snapshot baseline for the reroll request.
            revision: u64,
            //// Previous atlas revision excluded from reroll evidence.
            frame_revision: u64 },
        //// Require a new visible order while preserving augmentation.
        AwaitExploreReshuffle {
            //// Snapshot revision before requesting another shuffle.
            revision: u64,
            //// Earlier image revision that the reordered gallery must surpass.
            frame_revision: u64,
            //// Ordering seed that must advance on reshuffle.
            shuffle_seed: u64,
            //// Image transformation seed that must remain unchanged.
            augmentation_seed: u64,
            //// Fingerprint of visible indices that the new ordering must differ from.
            order_signature: u64,
        },
        //// Wait for sampleable gallery content after the placeholder.
        AwaitGalleryPatch {
            //// Baseline control state at the card measurement.
            revision: u64,
            //// Atlas publication baseline for the populated card.
            frame_revision: u64 },
        //// Scroll to a disjoint gallery row after drawing the incumbent atlas.
        GalleryColdRead(
            //// Requested first row of the cold viewport.
            u32),
        //// Match the new gallery generation and its layout to the requested window.
        AwaitGalleryColdRead(
            //// Expected first row in both viewport and published layout.
            u32,
            //// Generation that occupied the gallery before the jump.
            u64),
        //// Dispatch a pointer sweep over the gallery workspace.
        GallerySweep,
        //// Check the post-sweep viewport against the saved baseline.
        AwaitGallerySweep,
        //// Wait for editable viewport state before requesting later rows.
        GalleryLaterReady,
        //// Require the gallery to advance beyond its previous visible row.
        AwaitGalleryScroll(
            //// First visible row before activating Later.
            u32),
        //// Check the selected image and corresponding detail product.
        AwaitDetail(
            //// Expected image index from the clicked gallery cell.
            u32),
        //// Confirm the crop changed without replacing or resizing the native image.
        AwaitDetailOriginal {
            //// Control revision that must advance on crop selection.
            revision: u64,
            //// Native product revision required to stay unchanged.
            frame_revision: u64,
            //// Expected uncropped image width in pixels.
            padded_width: u32,
            //// Expected uncropped image height in pixels.
            padded_height: u32,
        },
        //// Check that Fit centers the image and contains it within the viewer.
        AwaitDetailFit,
        //// Wait for restoration of the saved gallery column count.
        AwaitAtlasColumns,
        //// Wait for the filter to produce an empty gallery.
        AwaitAtlasEmpty,
        //// Match the restored nonempty gallery after clearing the filter.
        AwaitAtlasRestored,
        //// Verify a settled fullscreen transition against the displayed atlas.
        AwaitAtlasWindow(
            //// Requested fullscreen state for this transition.
            bool),
        //// Check gallery clipping and publication at a scripted scroll position.
        AwaitAtlasScroll(
            //// Position in the atlas scroll sequence.
            u8),
        //// Require a current gallery draw at the resized dimensions.
        AwaitAtlasResizeGallery(
            //// Resize case whose gallery is being verified.
            u8),
        //// Wait for a settled detail draw in the resized viewer.
        AwaitAtlasResizeDetail(
            //// Resize case that selected the displayed sample.
            u8),
        //// Wait for the gallery measurement to reflect the latest size change.
        AwaitAtlasResizeMeasurement(
            //// Resize step awaiting updated layout geometry.
            u8),
        //// Require a measured and populated gallery before the return selection.
        AwaitAtlasReturnReady,
        //// Inspect successive dataset changes while detail remains open.
        AwaitAtlasAwayDetail(
            //// Filter or ordering operation in the detail sequence.
            u8,
            //// Previous control revision excluded from the detail check.
            u64),
        //// Wait for a confirmed gallery after a detail-side filter change.
        AwaitAtlasAwayFilter(
            //// Continuation index for the next selection during the filter exercise.
            u8,
            //// Explore revision before the change that returned to the gallery.
            u64),
        //// Verify preserved filter, shuffle order and seed after returning.
        AwaitAtlasAwayReturn,
        //// Reestablish the gallery fixture after inspecting away-state edits.
        AwaitAtlasAwayRestore,
        //// Check the detail selected from the restored gallery.
        AwaitAtlasReturnDetail,
        //// Exercise repeated viewport changes while retaining gallery state.
        AwaitAtlasOscillation(
            //// Current reversal in the viewport sequence.
            u8),
        //// Require a confirmed atlas for a deliberately held visible read.
        AwaitVisibleReadPixels(
            //// Compiled image index whose thumbnail read is held.
            u32,
            //// Held read generation setting the minimum gallery generation eligible for hover.
            u64),
        //// Wait for hover delivery over the delayed tile.
        AwaitVisibleReadHover(
            //// Compiled image index targeted by the placeholder hover.
            u32,
            //// Generation of the blocked thumbnail request carried across hover.
            u64),
        //// Select the delayed item after matching the current gallery draw.
        VisibleReadSelect(
            //// Compiled image index used to locate the clipped placeholder before selection.
            u32,
            //// Minimum selectable gallery generation, retained to identify the held read at
            //// release.
            u64),
        //// Confirm detail opens while the gallery read remains held.
        AwaitVisibleReadSelection(
            //// Item expected to open independently of thumbnail completion.
            u32,
            //// Held generation retained through the transition to detail.
            u64),
        //// Wait for gallery restoration following the delayed item selection.
        AwaitVisibleReadReturn(
            //// Visible item to track when leaving detail.
            u32,
            //// Original generation of the still-blocked read.
            u64),
        //// Scroll back and forth while the selected read is pending.
        AwaitVisibleReadOscillation(
            //// Item whose row anchors the alternating scroll offsets.
            u32,
            //// Generation carried to the eventual read release.
            u64,
            //// Ordinal of the current scroll reversal.
            u8),
        //// Check the delayed tile's final publication after releasing its read.
        AwaitVisibleReadComplete(
            //// Released item whose readiness must be confirmed.
            u32),
        //// Require two occupied presentation slots and a changed gallery frame.
        AwaitCapacitySlots(
            //// Source frame revision preceding the capacity exercise.
            u64),
        //// Confirm the atlas is drawn after a physical slot becomes available.
        AwaitCapacityRetry,
        //// Match atlas visibility bits against the scripted overlay combination.
        AwaitAtlasOverlay(
            //// Toggle sequence position selecting the expected gallery bit mask.
            usize),
        //// Verify viewer visibility and retained class selection across redraws.
        AwaitViewerOverlay(
            //// Toggle position identifying the expected detail overlay.
            usize),
        //// Locate an upscale method while retaining the input and output baselines.
        StartUpscale {
            //// Index into the ordered upscale controls.
            kernel: usize,
            //// Input frame width in pixels when the method was armed.
            source_width: u32,
            //// Input frame height in pixels when the method was armed.
            source_height: u32,
            //// Upscale system revision recorded before activating the control.
            upscale_revision: u64,
            //// Previously offered upscale image revision.
            upscale_frame_revision: u64,
            //// Display revision at the start of the upscale operation.
            presentation_revision: u64,
        },
        //// Verify the selected kernel, imported output, viewer draw and button pixels.
        AwaitUpscale {
            //// Expected method index in the native kernel list.
            kernel: usize,
            //// Original input width in pixels carried into output checks.
            source_width: u32,
            //// Original input height in pixels carried into output checks.
            source_height: u32,
            //// Saved system revision for identifying the originating upscale request.
            upscale_revision: u64,
            //// Reference image revision used to distinguish new and retained output.
            upscale_frame_revision: u64,
            //// Display revision a changed output must exceed.
            presentation_revision: u64,
        },
        //// Verify forward detail navigation and upscale settlement.
        AwaitNext(
            //// Image selected immediately before moving forward.
            u32),
        //// Verify backward navigation with the resulting viewer state.
        AwaitPrevious(
            //// Image selected immediately before moving back.
            u32),
        //// Require a gallery product after dismissing the detail overlay.
        AwaitDetailClose,
        //// Verify Explore withdrew the dataset and its image on Stop.
        AwaitExploreDatasetClosed {
            //// Control revision preceding the stop action.
            revision: u64,
            //// Last published image revision before dataset withdrawal.
            frame_revision: u64 },
        //// Require a new gallery publication after reopening Explore.
        AwaitExploreDatasetReopen {
            //// State revision recorded when the closed dataset was reopened.
            revision: u64,
            //// Previous image revision used to distinguish reopened content.
            frame_revision: u64 },
        //// Check detail can be displayed again after returning to the gallery.
        AwaitDetailAgain,
        //// Mark the scenario successful and stop scheduling further operations.
        Complete,
    }
    Retained Interaction {
        //// Suppress scenario advancement and allow outstanding fixture cleanup.
        Disabled,
        //// Check rendered gallery pixels at the requested grid width.
        AtlasPixelColumns(
            //// Target number of atlas columns.
            u32),
        //// Restore and check the previous grid width after pixel sampling.
        AtlasPixelRestore,
        //// Ensure a confirmed performance setting edit preserves the resident upscale.
        ViewerConfirmSettings,
        //// Check that restoring the preference keeps the same viewer request and output.
        ViewerRestoreSettings,
        //// Wait for departure to Train to clear active upscale demand.
        ViewerDepart,
        //// Check the viewer after navigating back to Explore.
        ViewerReenter,
        //// Activate Explore through its stable navigation control.
        ExploreNavigation,
        //// Wait for Explore to accept an open request with settled settings.
        AwaitExplore,
        //// Dismiss a retained detail view before starting a gallery exercise.
        ExploreCloseDetail,
        //// Open the dataset and arm observation without further input.
        ExploreOpen,
        //// Measure the Explore dataset pane before inspecting details.
        ExploreDatasetPane,
        //// Locate the details pane before exercising its numeric options.
        ExploreDetailsPane,
        //// Capture an editable Explore integer baseline and prepare its input sequence.
        ExploreNumericStart(
            //// Position in the Explore integer control list.
            u8),
        //// Reveal the current integer editor and dispatch its scripted gesture.
        ExploreNumericControl {
            //// Index selecting the stable numeric widget identity.
            index: u8,
            //// Select an edge click, wheel, invalid text, replacement or paste.
            step: u8 },
        //// Wait for a stable snapshot before changing the dataset order.
        ExplorePolicyOrderReady,
        //// Activate the shuffled ordering choice.
        ExplorePolicyOrder(
            //// Pre-click revision for detecting the ordering change.
            u64),
        //// Capture the current state before exercising the range shortcut.
        ExplorePolicyRangeReady,
        //// Click the option that starts the compiled range at one.
        ExplorePolicyRange(
            //// Pre-edit revision passed to range confirmation.
            u64),
        //// Save the current revision before changing overlay visibility.
        ExplorePolicyOverlayReady,
        //// Clear class overlays through the visible selection control.
        ExplorePolicyOverlay(
            //// State revision passed to the overlay confirmation check.
            u64),
        //// Reveal and click the gallery augmentation switch.
        ExploreAugmentationToggle {
            //// Explore revision retained for comparison after toggling.
            revision: u64,
            //// Atlas revision visible before switching augmentation.
            frame_revision: u64 },
        //// Activate the new-seed action for the current gallery.
        ExploreAugmentationReroll {
            //// Original control revision for the reroll gesture.
            revision: u64,
            //// Displayed frame revision before requesting a new seed.
            frame_revision: u64 },
        //// Request a fresh order and retain independent transformation evidence.
        ExploreReshuffle {
            //// Revision of the gallery state being shuffled.
            revision: u64,
            //// Image publication paired with the pre-shuffle order.
            frame_revision: u64,
            //// Starting shuffle seed for the ordered comparison.
            shuffle_seed: u64,
            //// Transformation seed saved to detect unintended changes.
            augmentation_seed: u64,
            //// Visible index fingerprint captured before reordering.
            order_signature: u64,
        },
        //// Locate the gallery card before checking its populated contents.
        ExploreCard {
            //// Explore snapshot accompanying the initial card request.
            revision: u64,
            //// Image revision remembered across the widget lookup.
            frame_revision: u64 },
        //// Activate Later using the current viewport as the baseline.
        GalleryLater(
            //// Initial row used to verify subsequent movement.
            u32),
        //// Click a tile using recorded gallery geometry.
        GalleryImage(
            //// Compiled image index expected from the saved center slot of the visible grid.
            u32),
        //// Toggle original dimensions while retaining the padded frame identity.
        DetailOriginal {
            //// Explore revision captured before the crop gesture.
            revision: u64,
            //// Current native detail publication to preserve.
            frame_revision: u64,
            //// Padded source width in pixels before cropping.
            padded_width: u32,
            //// Padded source height in pixels before cropping.
            padded_height: u32,
        },
        //// Activate Fit and request fresh viewer geometry.
        DetailFit,
        //// Open a gallery cell for viewer-specific checks.
        ViewerSelect,
        //// Verify rapid gallery changes settle with matching image and overlay evidence.
        ViewerRapidGallery,
        //// Wait for immediate Next and Previous requests to settle on image zero.
        ViewerRapidSelection(
            //// Detail revision preceding the paired navigation commands.
            u64),
        //// Wait for a local capacity outcome from an oversized column request.
        AwaitAtlasCapacity,
        //// Measure the rendered gallery capacity notice.
        AtlasCapacity,
        //// Submit the previously saved column count to the gallery.
        AtlasRestoreColumns,
        //// Locate the empty-result notice for the active filter.
        AtlasEmpty,
        //// Restore dataset class selection after the empty-result case.
        AtlasRestoreFilter,
        //// Save original gallery dimensions and start the resize sequence.
        AtlasResizeStart,
        //// Open a gallery sample at the current test size.
        AtlasResizeSelect(
            //// Size transition associated with the selected sample.
            u8),
        //// Reopen detail after restoring the gallery size.
        AtlasReturnSelect,
        //// Enter detail to exercise changes away from the gallery.
        AtlasAwaySelect(
            //// Operation index to resume once detail is visible.
            u8),
        //// Scroll the requested item into view while its read is held.
        VisibleReadScroll(
            //// Compiled index used to scroll half a row beyond the start of the target row.
            u32),
        //// Publish the release request before waiting for tile completion.
        VisibleReadRelease(
            //// Item whose delayed read should resume.
            u32,
            //// Original read generation required by the release receipt.
            u64),
        //// Release the held sample and trigger a boxes update under capacity pressure.
        CapacityPublish,
        //// Toggle one gallery overlay through its revealed checkbox.
        AtlasOverlay(
            //// Checkbox sequence index for gallery visibility coverage.
            usize),
        //// Change the corresponding overlay in the detail inspector.
        ViewerOverlay(
            //// Detail checkbox position within the visibility sequence.
            usize),
        //// Verify the detail viewer exposes no aspect-ratio selector.
        ViewerNoAspect,
        //// Activate forward navigation with Enter.
        DetailNext(
            //// Current selection recorded for the forward comparison.
            u32),
        //// Activate backward navigation with Space.
        DetailPrevious(
            //// Current selection recorded for the backward comparison.
            u32),
        //// Dismiss the measured detail overlay and request gallery evidence.
        DetailCloseEvidence,
        //// Activate Stop and track the current dataset publication.
        ExploreDatasetStop {
            //// Explore state captured before initiating withdrawal.
            revision: u64,
            //// Source frame tracked across the stop operation.
            frame_revision: u64 },
        //// Open the dataset again after confirming withdrawal.
        ExploreDatasetReopen {
            //// Closed-state baseline for the next open action.
            revision: u64,
            //// Image baseline carried into the reopened gallery check.
            frame_revision: u64 },
        //// Select a cell from the newly established gallery grid.
        GalleryReselect,
        //// Stop normal advancement after recording a scenario error.
        Failed,
    }
    Annotation Work {
        //// Build a populated annotation list with duplicates and a wrapping category.
        CopyListSetup {
            //// Select the next list edit or object selection.
            stage: u8,
            //// UI revision recorded for the last setup command.
            revision: u64 },
        //// Wait for sampled ink to reflect color-sampling availability.
        CopyCapabilityWait,
        //// Require matching annotations and canvas evidence for the current product.
        CopyProductWait,
        //// Wait for settings to retain the annotation export destination.
        CopyAwaitOutput,
        //// Observe the annotation document opened from Explore.
        AwaitAnnotation,
        //// Match an available frame to the current annotation product.
        AwaitAnnotationFrame(
            //// Interaction revision carried forward to pointer dispatch.
            u64),
        //// Check the resulting document and rendered pixels after a stroke.
        AwaitPointer(
            //// Interaction baseline used to detect the completed gesture.
            u64),
    }
    Annotation Interaction {
        //// Wait for the copied object to be selected and editable.
        CopyAwaitObject {
            //// Zero-based object position required by the editor.
            index: u16,
            //// Choose a mask paint or erase operation instead of selection.
            mask: bool },
        //// Activate Undo for the last edit to imported geometry.
        CopyUndo {
            //// Object whose previous state must be restored.
            index: u16,
            //// Retain whether the undone operation edited a mask.
            mask: bool },
        //// Confirm Undo restored the saved object exactly.
        CopyAwaitUndo {
            //// Scene position compared with the pre-edit object.
            index: u16,
            //// Mask-edit flag passed through to Redo.
            mask: bool },
        //// Reapply the imported object edit with the visible Redo control.
        CopyRedo {
            //// Edited object to examine after reapplication.
            index: u16,
            //// Carry the original mask mode through redo dispatch.
            mask: bool },
        //// Match the restored edit against the saved post-edit object.
        CopyAwaitRedo {
            //// Scene position expected to contain the reinstated edit.
            index: u16,
            //// Original operation kind retained with the pending redo.
            mask: bool },
        //// Confirm the selected object changed category.
        CopyAwaitClass {
            //// Object index used to compare the previous and current class.
            index: u16 },
        //// Measure annotation columns, lists and controls at the chosen scale.
        CopyLayout(
            //// Layout checkpoint selecting a control or swatch.
            u8),
        //// Resolve the sampled color for the measured annotation swatch.
        CopySwatchWait,
        //// Inspect the color sampler's appearance against its actual availability.
        CopyCapability,
        //// Verify the applied scale and resulting annotation layout.
        CopyAwaitScale(
            //// Requested layout profile or final scale restoration.
            CopyScaleStage),
        //// Begin matching annotation product samples to the offered frame.
        CopyProductStart,
        //// Activate Save for the imported document.
        CopySave,
        //// Require a completed save after annotation work settles.
        CopyAwaitSave,
        //// Invoke Annotate from the current Explore detail.
        OpenAnnotation,
        //// Check the annotation sidebar before choosing an editing tool.
        AnnotationSidebar {
            //// Interaction baseline retained while measuring the sidebar.
            revision: u64,
            //// Requested tool to activate after inspecting the panel.
            tool: crate::generated::AnnotationTool },
        //// Inspect the annotation timeline before selecting the tool.
        AnnotationTimeline {
            //// Pre-selection revision carried through timeline measurement.
            revision: u64,
            //// Editing mode to request after locating the timeline.
            tool: crate::generated::AnnotationTool },
        //// Measure the annotation operation area within the sidebar.
        AnnotationOperation {
            //// Current editor revision before checking operation controls.
            revision: u64,
            //// Tool choice preserved during operation inspection.
            tool: crate::generated::AnnotationTool },
        //// Locate the annotation Stop control without activating it.
        AnnotationStop {
            //// Interaction revision before measuring the Stop action.
            revision: u64,
            //// Pending tool selection passed to the timeline check.
            tool: crate::generated::AnnotationTool },
        //// Measure the brush radius control before targeting the document.
        AnnotationBrush {
            //// Editor revision for the upcoming brush gesture.
            revision: u64,
            //// Tool associated with the visible brush controls.
            tool: crate::generated::AnnotationTool },
        //// Find and select the requested annotation editing mode.
        AnnotationTool {
            //// Interaction revision immediately preceding tool activation.
            revision: u64,
            //// Target mode used to resolve the toolbar widget.
            tool: crate::generated::AnnotationTool },
        //// Check native tool selection and matching rendered annotation state.
        AwaitTool {
            //// Baseline used to recognize a changed interaction.
            revision: u64,
            //// Mode the editor must report before the gesture.
            tool: crate::generated::AnnotationTool },
        //// Locate the drawing area before requiring a sampleable frame.
        AnnotationSurface(
            //// Editor interaction revision associated with surface measurement.
            u64),
        //// Dispatch a measured stroke against the visible annotation image.
        AnnotationPointer(
            //// Interaction revision before the pointer sequence began.
            u64),
    }
    Callback Work {
        //// Wait for wheel delivery to the Explore integer field.
        AwaitExploreNumericWheel(
            //// Integer editor to check after the wheel event.
            u8),
        //// Wait for release of the invalid character in Explore.
        AwaitExploreNumericInvalid(
            //// Editor whose rejection of malformed input is being tested.
            u8),
        //// Wait for the test integer to reach the clipboard.
        AwaitExploreClipboard(
            //// Settings revision identifying this particular clipboard write.
            u64),
        //// Await native acknowledgement before scrolling to the delayed read.
        AwaitVisibleReadArm(
            //// Compiled image index to hold during the read exercise.
            u32),
        //// Require confirmation that the requested visible item is held.
        AwaitVisibleRead(
            //// Compiled index required to match the held-read receipt.
            u32),
        //// Wait for native completion gating before forcing a publication.
        AwaitCapacityArm,
        //// Wait for release of the held native completion before retrying.
        AwaitCapacityCompletion,
    }
    Callback Interaction {
        //// Resume spinner verification after wheel delivery.
        AwaitAdvancedSpinnerWheel(
            //// Advanced field awaiting the wheel event.
            usize),
        //// Drive one step of the status interaction fixture.
        StatusExercise(
            //// Step number shared by measurement, input and clipboard callbacks.
            u32),
    }
}

/// Permit route edits only with no local changes and editable native settings.
fn route_edit_available(
    model: &ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
) -> bool {
    !settings.has_local_edits() && model.settings_edit_available()
}

/// Retain fixture paths and ordered scenario choices across controller resets.
#[derive(Clone, Default)]
struct SessionInputs {
    /// Profile selecting the session's scenario and theme sequence.
    profile: String,
    /// Original dataset source restored after specialized cases.
    source: String,
    /// Default compiled output directory shared by session cases.
    compiled: String,
}

impl SessionInputs {
    /// Return the indexed scenario and dark-mode choice or none outside the profile.
    fn scenario(&self, index: usize) -> Option<(&'static str, bool)> {
        match self.profile.as_str() {
            "retained" => [
                ("square", false),
                ("", false),
                ("wide", false),
                ("tall", false),
                ("semantics", false),
                ("copy", false),
                ("copy", true),
                ("rapid", false),
            ]
            .get(index)
            .copied(),
            "dpi" => [("copy", false), ("copy", true), ("rapid", true)]
                .get(index)
                .copied(),
            "terminal" => [("terminal", false)].get(index).copied(),
            "sparse" => [("sparse", false)].get(index).copied(),
            _ => None,
        }
    }
}

/// Coordinate browser acceptance through ordinary application events and measured draws.
pub struct Controller {
    /// Shared run identity, pending input and phase transition state.
    driver: Driver,
    /// Explore and viewer evidence preserved across display changes.
    retained: retained::State,
    /// Imported document checks and annotation gesture history.
    annotation_scenario: annotation_checks::State,
    /// State for the selected end-to-end application workflow.
    workflows: workflows::State,
    /// Expected notices, clipboard proof and isolated status model.
    status: status::Evidence,
    /// Settings, page traversal and compilation checks for this run.
    lifecycle: lifecycle::State,
    /// Frame counter samples and restoration state.
    pixel_checks: pixel_checks::State,
    /// Pending draw and capture identities used to reject stale callbacks.
    probes: probe::Requests,
    /// Coordinate reveal, location and numeric input requests.
    widgets: widget_ops::RevealState,
}

/// Describe one pending keyboard traversal and activation.
struct KeyboardActivation {
    /// Stable widget target for keyboard focus.
    control: String,
    /// Use Space when set and Enter otherwise.
    space: bool,
    /// Prevent repeat dispatch while the first traversal is outstanding.
    started: bool,
}

/// Track scenario inputs, user actions and control channel progress.
struct Driver {
    /// Pending focus traversal, removed after the browser reports completion.
    keyboard: Option<KeyboardActivation>,
    /// Run-owned store for optional diagnostic observations.
    reporting: reporting::Owner,
    /// Observer identity used to scope asynchronous work, zero when disabled.
    generation: u64,
    /// Operation currently eligible to advance.
    phase: Phase,
    /// Request browser closure when the configured session is exhausted.
    window_close: bool,
    /// Dataset directory supplied to the training controls.
    dataset_source: String,
    /// Destination for compiled data and scenario output.
    compiled_directory: String,
    /// Text entered for the requested training image size.
    resolution: String,
    /// Scenario name selecting the bootstrap path and specialized checks.
    viewer_scenario: String,
    /// Typed screen case when the scenario name identifies one.
    screen_scenario: Option<IntegrationScreenScenario>,
    /// Original profile and input locations retained between scenarios.
    session: SessionInputs,
    /// One-based scenario identity echoed by native control receipts.
    control_sequence: u64,
    /// Last operation successfully published on the control connection.
    control_phase: Option<Phase>,
    /// Monotonic progress base before encoding the deadline category.
    control_progress: u64,
    /// Caller line retained for a failed scenario report.
    failure_line: u32,
    /// Failure detail truncated at a UTF-8 boundary to the protocol byte budget.
    failure: String,
    /// Optional session theme to establish before advancing the scenario.
    desired_dark: Option<bool>,
    /// Allow an existing compilation to supply this case's fixture.
    reuse_compiled: bool,
    /// Applied UI scale used to transform measured widget bounds for input.
    input_scale: f32,
}

impl Controller {
    /// Wrap content with the active metrics or dataset fixture only while reporting.
    pub(crate) fn view<'a>(
        &'a self,
        content: crate::fluent_theme::Element<'a, RootMessage>,
        model: &'a ApplicationModel,
    ) -> crate::fluent_theme::Element<'a, RootMessage> {
        if !reporting_enabled() {
            return content;
        }
        let generation = self.driver.generation;
        let content = self.workflows.fixture_view(content, generation);
        let content = if matches!(self.driver.phase, Phase::DatasetDisclosure(..)) {
            iced::widget::stack![
                content,
                iced::widget::container(
                    crate::view::diagnostics::view(model, &self.lifecycle.presentation.diagnostics)
                        .map(move |_| RootMessage::Integration(Message::Scoped {
                            generation,
                            receipt: None,
                            message: Box::new(Message::DatasetDisclosureToggle)
                        }))
                )
                .id("integration.dataset.fixture")
                .width(360)
                .style(crate::fluent_theme::container_shell)
            ]
            .into()
        } else {
            content
        };
        let (key, fixture, width) = match self.driver.phase {
            Phase::DatasetInput(index) => (dataset_presentation::input_key(index), None, 0.0),
            Phase::DatasetDisclosure(index) => (50 + u16::from(index), None, 0.0),
            Phase::DatasetFixture(index) => (
                200 + u16::from(index),
                self.lifecycle.presentation.fixture.as_ref(),
                if index % 18 < 9 { 224.0 } else { 360.0 },
            ),
            Phase::CompileDimensions => (40, None, 0.0),
            Phase::AwaitCompileDimensions => (41, None, 0.0),
            Phase::BenchmarkChoice(index) => (index as u16 + 20, None, 0.0),
            Phase::AwaitBenchmarkChoice(index) => (index as u16 + 1, None, 0.0),
            Phase::CompileProgress | Phase::CompileActionWithProgress => (100, None, 0.0),
            Phase::AwaitCompileCancelled => (101, None, 0.0),
            Phase::AwaitCompileCompletion => (102, None, 0.0),
            _ => (0, None, 0.0),
        };
        dataset_presentation::wrap(
            content,
            &self.driver.reporting,
            key,
            fixture,
            width,
            self.driver.input_scale,
            model.workflow.dataset.as_ref(),
        )
    }
    /// Subscribe to scoped input and relevant draw events while the driver runs.
    pub fn subscription(&self) -> iced::Subscription<Message> {
        if self.driver.running() {
            iced::Subscription::batch([
                if matches!(
                    self.driver.phase,
                    Phase::Workflows(workflows::Step::SavingControl(_))
                ) {
                    iced::window::frames()
                        .with(self.driver.generation)
                        .map(|(generation, _)| Message::Scoped {
                            generation,
                            receipt: None,
                            message: Box::new(Message::WorkflowRedraw),
                        })
                } else {
                    iced::Subscription::none()
                },
                if reporting_enabled()
                    || matches!(
                        self.driver.phase,
                        Phase::AwaitWorkspaceFps | Phase::AwaitWorkspaceFpsPixels
                    )
                {
                    // Keep the existing delivery owner until cancellation reaches
                    // the driver; disabling diagnostics must not drop its receiver.
                    iced::Subscription::run(surface_draw_stream)
                } else {
                    iced::Subscription::none()
                },
                iced::event::listen_with(|event, _, _| match event {
                    iced::Event::Clipboard(iced::advanced::clipboard::Event::Read {
                        target: Some(target),
                        result,
                    }) => Some(Message::NumberPasteRead { target, result }),
                    iced::Event::Mouse(iced::mouse::Event::WheelScrolled { .. }) => {
                        Some(Message::NumberWheelDelivered)
                    }
                    iced::Event::Keyboard(iced::keyboard::Event::KeyReleased { key, .. })
                        if key.as_ref() == iced::keyboard::Key::Character("x") =>
                    {
                        Some(Message::NumberInvalidDelivered)
                    }
                    iced::Event::Mouse(iced::mouse::Event::CursorMoved { .. }) => {
                        Some(Message::GalleryMouseDelivered)
                    }
                    _ => None,
                })
                .with(self.driver.generation)
                .map(|(generation, message)| Message::Scoped {
                    generation,
                    receipt: None,
                    message: Box::new(message),
                }),
            ])
        } else {
            iced::Subscription::none()
        }
    }

    /// Lazily observe a routed workspace action with its active page.
    pub fn observe_workspace_message<'a>(
        &self,
        payload: impl FnOnce() -> (&'a crate::view::router::Message, FeatureId),
    ) {
        self.observe_reporting(|reporting| {
            let (message, active) = payload();
            reporting.observe_workspace_message(message, active, &self.driver.phase);
        });
    }

    /// Run the observer only during an active reporting session.
    pub(crate) fn observe_reporting(&self, observe: impl FnOnce(&mut reporting::State)) {
        if self.driver.running() {
            self.driver.reporting.observe(observe);
        }
    }

    /// Initialize a fresh driver and observer or leave scenario execution disabled.
    pub fn new(
        enabled: bool,
        window_close: bool,
        dataset_source: String,
        compiled_directory: String,
        resolution: String,
        viewer_scenario: String,
    ) -> Self {
        DRIVER_ENABLED.with(|flag| flag.set(enabled));
        #[cfg(target_arch = "wasm32")]
        initialize_driver_js(enabled);
        let generation = if enabled { reset_observer() } else { 0 };
        Self {
            retained: retained::State::default(),
            annotation_scenario: annotation_checks::State::default(),
            workflows: workflows::State::default(),
            status: status::Evidence::default(),
            lifecycle: lifecycle::State::default(),
            pixel_checks: pixel_checks::State::default(),
            probes: probe::Requests::default(),
            widgets: widget_ops::RevealState::default(),
            driver: Driver {
                keyboard: None,
                reporting: reporting::Owner::new(),
                generation,
                phase: if enabled {
                    Phase::AwaitBootstrap
                } else {
                    Phase::Disabled
                },
                window_close,
                dataset_source,
                compiled_directory,
                resolution,
                screen_scenario: IntegrationScreenScenario::from_name(&viewer_scenario),
                viewer_scenario,
                session: SessionInputs::default(),
                control_sequence: 1,
                control_phase: None,
                control_progress: 0,
                failure_line: 0,
                failure: String::new(),
                desired_dark: None,
                reuse_compiled: false,
                input_scale: 1.0,
            },
        }
    }

    /// Replace settled scenario state and invalidate old callbacks, rejecting active or failed
    /// runs.
    pub(crate) fn reset_scenario(
        &mut self,
        dataset_source: String,
        compiled_directory: String,
        resolution: String,
        viewer_scenario: String,
    ) -> Result<(), &'static str> {
        if self.driver.running() || matches!(self.driver.phase, Phase::Failed) {
            return Err("scenario reset requires successful settlement");
        }
        let enabled = self.driver.generation != 0;
        *self = Self::new(
            enabled,
            self.driver.window_close,
            dataset_source,
            compiled_directory,
            resolution,
            viewer_scenario,
        );
        COMPLETION_WITHOUT_INPUT.with(|flag| flag.set(false));
        #[cfg(target_arch = "wasm32")]
        if enabled {
            reset_scenario_js();
        }
        Ok(())
    }

    /// Preserve original fixture paths and select the profile's first case and theme.
    pub(crate) fn configure_session(
        &mut self,
        profile: &str,
        square_source: String,
        square_compiled: String,
    ) {
        self.driver.session = SessionInputs {
            profile: profile.into(),
            source: self.driver.dataset_source.clone(),
            compiled: self.driver.compiled_directory.clone(),
        };
        if let Some((scenario, dark)) = self.driver.session.scenario(0) {
            self.driver.viewer_scenario = scenario.into();
            self.driver.screen_scenario = IntegrationScreenScenario::from_name(scenario);
            self.driver.desired_dark = Some(dark);
            self.driver.reuse_compiled = true;
            if scenario == "square" {
                self.driver.dataset_source = square_source;
                self.driver.compiled_directory = square_compiled;
                self.driver.resolution = "384".into();
            }
        } else {
            self.driver.reuse_compiled = profile != "compile";
        }
    }

    /// Validate sender, sequence and current phase before accepting a gate or advance receipt.
    pub(crate) fn receive_control_transition(
        &mut self,
        receipt: crate::generated::IntegrationControlReceipt,
    ) -> Result<(), &'static str> {
        use crate::generated::IntegrationControlKind as Kind;
        if !integration_receipt_valid(&receipt, IntegrationSender::Server) {
            self.driver.fail("invalid integration control policy");
            return Err("invalid integration control policy");
        }
        if receipt.kind != Kind::Advance {
            if receipt.sequence != self.driver.control_sequence {
                self.driver.fail("invalid capacity control identity");
                return Err("invalid capacity control identity");
            }
            let published = self.driver.control_published();
            if receipt.kind == Kind::ArtifactMutationReady {
                let transition = match self.driver.phase {
                    Phase::Workflows(step) => step.fixture_transition(self.driver.screen_scenario),
                    _ => Ok(None),
                };
                return match transition {
                    Ok(Some((ordinal, next))) if published && ordinal == receipt.compiledindex => {
                        self.driver.phase = Phase::Workflows(next);
                        Ok(())
                    }
                    Err(_) | Ok(Some((_, workflows::Step::Keypoints(_)))) => {
                        self.driver
                            .fail("Uncorrelated artifact mutation completion");
                        Err("artifact mutation order")
                    }
                    _ => Err("unexpected artifact mutation completion"),
                };
            }
            if receipt.kind == Kind::GalleryReadCompletionHeld {
                return self
                    .retained
                    .hold_gallery_completion(&mut self.driver, &receipt);
            }
            self.driver.phase = match (receipt.kind, &self.driver.phase) {
                (Kind::VisibleReadArmed, Phase::AwaitVisibleReadArm(index)) if published => {
                    Phase::VisibleReadScroll(*index)
                }
                (Kind::VisibleReadHeld, Phase::AwaitVisibleRead(index))
                    if receipt.compiledindex == *index =>
                {
                    Phase::AwaitVisibleReadPixels(*index, receipt.readgeneration)
                }
                (Kind::CapacityArmed, Phase::AwaitCapacityArm) if published => {
                    Phase::CapacityPublish
                }
                (Kind::CapacityCompletionReleased, Phase::AwaitCapacityCompletion) => {
                    Phase::AwaitCapacityRetry
                }
                _ => {
                    self.driver
                        .fail("duplicate, stale, or reordered capacity control");
                    return Err("duplicate, stale, or reordered capacity control");
                }
            };
            return Ok(());
        }
        if self.driver.control_sequence.checked_add(1) != Some(receipt.sequence)
            || !matches!(self.driver.phase, Phase::Complete)
            || !self.driver.control_published()
        {
            self.driver
                .fail("premature, duplicate or stale scenario advance");
            return Err("premature, duplicate or stale scenario advance");
        }
        let index = usize::try_from(receipt.sequence - 1).map_err(|_| "scenario index overflow")?;
        let Some((scenario, dark)) = self.driver.session.scenario(index) else {
            if self.driver.window_close {
                #[cfg(target_arch = "wasm32")]
                if window_close_js() != 1 {
                    self.driver.fail("Firefox window close dispatch failed");
                    return Err("Firefox window close dispatch failed");
                }
                self.driver.control_sequence = receipt.sequence;
                return Ok(());
            }
            self.driver.fail("advance beyond the configured workflow");
            return Err("advance beyond the configured workflow");
        };
        let session = self.driver.session.clone();
        self.reset_scenario(
            session.source.clone(),
            session.compiled.clone(),
            "512".into(),
            scenario.into(),
        )?;
        self.driver.session = session;
        self.driver.control_sequence = receipt.sequence;
        self.driver.desired_dark = Some(dark);
        self.driver.reuse_compiled = !scenario.is_empty();
        Ok(())
    }

    /// Remember the opened annotation request and document epoch for matching later draws.
    pub(crate) fn observe_annotation_open(
        &mut self,
        request: crate::generated::AnnotationOpen,
        document_epoch: u64,
    ) {
        if self.driver.running() {
            if matches!(
                self.driver.phase,
                Phase::Workflows(workflows::Step::Screen(_))
            ) {
                reporting::screen_annotation_open(&request);
                self.workflows.screen.annotation_open = Some((request.clone(), document_epoch));
            }
            self.annotation_scenario
                .observe_open(request, document_epoch);
        }
    }

    /// Save the prior Explore frame while waiting for the new dataset.
    pub(crate) fn observe_explore_open(&mut self, baseline: Option<crate::generated::VisualFrame>) {
        if self.driver.phase == Phase::AwaitExploreReady {
            self.retained.observe_open(baseline);
        }
    }

    #[cfg(test)]
    pub(crate) fn annotation_open_for_test(
        &self,
    ) -> Option<(&crate::generated::AnnotationOpen, u64)> {
        self.annotation_scenario.open_for_test()
    }

    /// Publish phase progress once per accepted transition, retrying capacity pressure and failing
    /// other delivery errors.
    pub(crate) fn publish_control(
        &mut self,
        connection: &mut crate::transport_connection::Connection,
    ) {
        if self.driver.generation == 0 || self.driver.control_published() {
            return;
        }
        if self.driver.viewer_scenario == "quiet"
            && matches!(self.driver.phase, Phase::Complete)
            && !connection.integration_pressure_settled()
        {
            return;
        }
        use crate::generated::IntegrationControlKind as Kind;
        let (kind, compiledindex, readgeneration) = match self.driver.phase {
            Phase::Disabled => return,
            Phase::Complete
            | Phase::Workflows(workflows::Step::Screen(
                workflows::live_screen::Stage::TimingReload,
            )) => (Kind::Settled, 0, 0),
            Phase::Workflows(step) => match step.fixture_transition(self.driver.screen_scenario) {
                Ok(Some((ordinal, _))) => (Kind::ArtifactMutationRequested, ordinal, 0),
                Ok(None) => (Kind::Progress, 0, 0),
                Err(reason) => {
                    self.driver.fail(reason);
                    (Kind::Failed, 0, 0)
                }
            },
            Phase::Failed => (Kind::Failed, 0, 0),
            Phase::AwaitCapacityArm => (Kind::CapacityArmRequested, 0, 0),
            Phase::AwaitVisibleReadArm(index) => (Kind::VisibleReadArmRequested, index, 0),
            Phase::VisibleReadRelease(index, generation) => {
                (Kind::VisibleReadReleaseRequested, index, generation)
            }
            _ => (Kind::Progress, 0, 0),
        };
        let class = self.driver.phase.deadline_class();
        let Some((base, progress)) = self
            .driver
            .control_progress
            .checked_add(IntegrationProgressClass::STEP)
            .and_then(|base| {
                base.checked_add(class.bits())
                    .map(|progress| (base, progress))
            })
        else {
            self.driver.fail("integration progress identity exhausted");
            return;
        };
        match connection.send_integration_control(crate::generated::IntegrationControlReceipt {
            kind,
            sequence: self.driver.control_sequence,
            progress,
            readgeneration,
            compiledindex,
            failure: self.driver.failure.clone(),
            failureline: if matches!(self.driver.phase, Phase::Failed) {
                self.driver.failure_line
            } else {
                0
            },
        }) {
            Ok(_) => {
                self.driver.control_phase = Some(self.driver.phase.clone());
                self.driver.control_progress = base;
            }
            Err(crate::transport_connection::OutboundSendError::Capacity) => {}
            Err(_) => self.driver.fail("integration control delivery failed"),
        }
    }

    /// Record the requested upscale kernel for retained viewer checks.
    pub(crate) fn observe_upscale_request(&mut self, kernel: crate::generated::UpscaleKernel) {
        self.retained.observe_upscale_request(&self.driver, kernel);
    }

    /// Defer automatic Basic upscaling while the semantics case inspects the original scene.
    pub(crate) fn hold_initial_upscale(&self) -> bool {
        // The semantics fixture must draw the original scene before testing
        // all derived methods. Other scenarios exercise automatic Basic.
        self.driver.viewer_scenario == "semantics"
            && matches!(
                self.driver.phase,
                Phase::AwaitDetail(_)
                    | Phase::DetailOriginal { .. }
                    | Phase::AwaitDetailOriginal { .. }
                    | Phase::DetailFit
                    | Phase::AwaitDetailFit
                    | Phase::ViewerOverlay(_)
                    | Phase::AwaitViewerOverlay(_)
            )
    }

    /// Validate the widget result and dispatch scaled input to the responsible scenario.
    pub(super) fn update_location(
        &mut self,
        control: String,
        bounds: Rectangle,
        input_area: Option<InputArea>,
    ) -> Option<train::Message> {
        self.widgets.location_completed();
        // Repeated clicks on a selectable caption can select a word. Use the
        // actual marker for activation and the full row for reveal and paint.
        let target = match input_area {
            Some(InputArea::Indicator { marker, .. })
                if widget_ops::contains_rectangle(bounds, marker) =>
            {
                marker
            }
            _ => bounds,
        };
        if matches!(self.driver.phase, Phase::Workflows(_)) {
            self.workflows
                .workflow_located(&mut self.driver, &control, bounds, target);
            return None;
        }
        if !self.probes.accept_location() {
            return None;
        }
        if matches!(self.driver.phase, Phase::ViewerNoAspect) {
            self.retained
                .viewer_selector_located(&mut self.driver, &self.probes, bounds);
            return None;
        }
        if bounds.width <= 0.0 || bounds.height <= 0.0 {
            if let Phase::CompileOptionsVisible { clicked } = self.driver.phase
                && control == lifecycle::COMPILE_DIMENSIONS
            {
                // A retained scenario may already have an open editor. After
                // an actual click, wait for its animation to expose the field.
                if !clicked {
                    self.driver.phase = Phase::CompileOptions;
                }
                return None;
            }

            reporting::record!(
                "integration.locate_failed",
                &control,
                "stable identity absent from rendered tree",
                [0.0; 4],
            );
            let phase = self.driver.phase.clone();
            self.driver.fail_detail(|| {
                format!("Iced widget operation could not locate {control} during {phase:?}").into()
            });
            return None;
        }
        self.driver
            .reporting
            .observe(|reporting| reporting.located(&self.driver.phase, &control, bounds));
        let owner = self.driver.phase.route().0;
        let expected = match owner {
            PhaseOwner::Lifecycle => self.lifecycle.expected_lifecycle(&self.driver),
            PhaseOwner::Retained => self.retained.expected_retained(&self.driver),
            PhaseOwner::Annotation => self
                .annotation_scenario
                .expected_annotation_checks(&self.driver),
            _ => None,
        };
        let Some(expected) = expected else {
            self.driver.fail("unexpected Iced widget operation result");
            return None;
        };
        if control != expected {
            self.driver
                .fail("Iced widget operation returned the wrong stable identity");
            return None;
        }
        let scale = self.driver.input_scale;
        self.driver
            .reporting
            .observe(|reporting| reporting.style(&control, bounds, input_area, scale));
        let step = match self.driver.phase {
            Phase::AdvancedSpinnerEdge { upper, .. } => Some(upper),
            Phase::ExploreNumericControl { step, .. } if step < 2 => Some(step == 0),
            _ => None,
        };
        let target = if let Some(increment) = step {
            let Some(InputArea::Stepper { increase, decrease }) = input_area else {
                self.driver.fail("Numeric input has no measured stepper");
                return None;
            };
            let button = if increment { increase } else { decrease };
            let Some(hit) = bounds.intersection(&button) else {
                self.driver.fail("Numeric stepper is outside the input");
                return None;
            };
            hit
        } else {
            target
        };
        let input_bounds =
            crate::presentation_surface::physical_bounds(target, self.driver.input_scale);
        match owner {
            PhaseOwner::Lifecycle => self.lifecycle.located_lifecycle(
                &mut self.driver,
                &mut self.widgets,
                bounds,
                input_bounds,
            ),
            PhaseOwner::Retained => self.retained.located_retained(
                &mut self.driver,
                &mut self.probes,
                &mut self.widgets,
                control,
                bounds,
                input_bounds,
            ),
            PhaseOwner::Annotation => self.annotation_scenario.located_annotation_checks(
                &mut self.driver,
                &mut self.probes,
                control,
                bounds,
                input_bounds,
            ),
            _ => unreachable!("only widget owners have an expected control"),
        }
    }

    /// Reject stale completions and route accepted callbacks to their scenario owner.
    pub(super) fn update_probe_message(&mut self, message: Message) -> Option<train::Message> {
        if !self
            .probes
            .accepts_message(&self.driver, &self.pixel_checks, &message)
        {
            return None;
        }
        let (message, request_receipt) = match message {
            Message::Scoped {
                message, receipt, ..
            } => (*message, receipt),
            message => (message, None),
        };
        let message = match message {
            Message::ProbeCompleted { message, .. } => *message,
            message => message,
        };
        let (control, bounds, input_area) = match message {
            Message::StatusSelectionRead(result) => {
                self.status.selection_read(&mut self.driver, result);
                return None;
            }
            Message::StatusClipboardRead(result) => {
                self.status.clipboard_read(&mut self.driver, result);
                return None;
            }
            Message::KeyboardActivated(success) => {
                if let Some(input) = self.driver.keyboard.take() {
                    if success {
                        reporting::record!(
                            "integration.workflow_keyboard",
                            &input.control,
                            if input.space { "Space" } else { "Enter" },
                            [1.0; 4],
                        );
                    } else {
                        self.driver.fail(&format!(
                            "Keyboard traversal or activation failed for {}",
                            input.control
                        ));
                    }
                }
                return None;
            }
            Message::DatasetInputDelivered(next, valid) => {
                self.lifecycle.presentation.input_pending = false;
                if valid {
                    self.driver.phase = Phase::DatasetInput(next);
                } else {
                    self.driver.fail("Dataset input delivery was invalidated");
                }
                return None;
            }
            Message::DatasetDisclosureToggle => {
                self.lifecycle
                    .presentation
                    .diagnostics
                    .update(crate::view::diagnostics::Message::Toggled);
                return None;
            }
            Message::DatasetDrawn(frame) => {
                let bounded = !(100..=102).contains(&frame.key);
                self.lifecycle.presentation.observe(frame);
                if bounded
                    && self.lifecycle.presentation.frames > dataset_presentation::OBSERVATION_BUDGET
                {
                    self.driver
                        .fail("Dataset observation exceeded its frame budget");
                }
                return None;
            }
            Message::DatasetPixels(request, key, outcome) => {
                if self.lifecycle.presentation.complete(request, key, outcome) {
                    self.driver
                        .fail("Dataset rendered pixel observation failed");
                }
                return None;
            }
            Message::StatusMeasured { stage, bounds } => {
                self.status.measured(&mut self.driver, stage, bounds);
                return None;
            }
            #[cfg(target_arch = "wasm32")]
            Message::StatusExercised { stage, success } => {
                self.status.exercised(&mut self.driver, stage, success);
                return None;
            }
            Message::PrimaryActionMeasure { control, token } => {
                self.driver.reporting.measure_primary(control, token);
                return None;
            }
            Message::PrimaryActionMeasured {
                control,
                token,
                bounds,
            } => {
                reporting::primary_action_measured(control, token, bounds);
                return None;
            }
            Message::PrimaryActionPixels {
                control,
                active,
                token,
            } => {
                if reporting::primary_action_current(&control, token) {
                    self.lifecycle.primary_action_pixels(&control, active);
                    self.workflows
                        .primary_action_pixels(&self.driver, &control, active);
                }
                return None;
            }
            #[cfg(any(target_arch = "wasm32", test))]
            Message::ConfidenceInputDelivered(stage, delivered) => {
                self.workflows
                    .confidence_input_delivered(&mut self.driver, stage, delivered);
                return None;
            }
            Message::TrainingFixture(message) => {
                self.workflows.fixture_update(message);
                return None;
            }
            Message::ReviewPixels(check, outcome) => {
                self.workflows
                    .review
                    .observed(&mut self.driver, check, outcome, request_receipt);
                return None;
            }
            #[cfg(any(target_arch = "wasm32", test))]
            Message::ReviewDelivered(stage, delivered) => {
                self.workflows.review.delivered(
                    &mut self.driver,
                    stage,
                    delivered,
                    request_receipt,
                );
                return None;
            }
            Message::ScreenPixels(check, outcome) => {
                self.workflows
                    .screen
                    .pixels(&mut self.driver, check, outcome);
                return None;
            }
            #[cfg(any(target_arch = "wasm32", test))]
            Message::ScreenSettled(check, settled) => {
                self.workflows
                    .screen
                    .settled(&mut self.driver, check, settled);
                return None;
            }
            #[cfg(any(target_arch = "wasm32", test))]
            Message::ScreenInputDelivered(check, delivered) => {
                self.workflows
                    .screen
                    .input_delivered(&mut self.driver, check, delivered);
                return None;
            }
            #[cfg(any(target_arch = "wasm32", test))]
            Message::CameraCropInputDelivered(delivered) => {
                self.workflows
                    .keypoints
                    .camera_crop_input_delivered(&mut self.driver, delivered);
                return None;
            }
            Message::ScratchPixels {
                stage,
                index,
                outcome,
            } => {
                self.workflows
                    .scratch
                    .pixels(&mut self.driver, stage, index, outcome);
                return None;
            }
            Message::WorkflowPixels {
                picture,
                index,
                outcome,
            } => {
                self.workflows
                    .workflow_pixels(&mut self.driver, picture, index, outcome);
                return None;
            }
            Message::ReportingDisabled => {
                if matches!(
                    self.driver.phase,
                    Phase::AwaitWorkspaceFps | Phase::AwaitWorkspaceFpsPixels
                ) {
                    self.pixel_checks.cancel_workspace_fps(&mut self.driver);
                }
                return None;
            }
            Message::WorkflowRedraw => {
                self.workflows.redraw(&self.driver);
                return None;
            }
            Message::Scoped { .. } | Message::ProbeCompleted { .. } | Message::Advance => {
                return None;
            }
            Message::ChartGridMeasured(observation) => {
                self.widgets.location_completed();
                self.workflows
                    .chart_grid_measured(&mut self.driver, observation);
                return None;
            }
            Message::ChartInputDelivered(delivered) => {
                if delivered {
                    self.workflows.chart_input_delivered(&mut self.driver);
                } else {
                    self.driver
                        .fail("Chart input/render callback was invalidated");
                }
                return None;
            }
            Message::NumberWheelDelivered => {
                self.retained.callback(
                    &mut self.driver,
                    &mut self.probes,
                    Message::NumberWheelDelivered,
                    request_receipt,
                );
                self.lifecycle.wheel_delivered(&mut self.driver);
                self.workflows.wheel_delivered(&mut self.driver);
                return None;
            }

            Message::Located {
                control,
                bounds,
                input_area,
            } => (control, bounds, input_area),
            message @ Message::GalleryDrawn { .. } => {
                self.retained.callback(
                    &mut self.driver,
                    &mut self.probes,
                    message,
                    request_receipt,
                );
                return None;
            }
            message @ Message::SurfaceDrawn { .. } => {
                self.retained.callback(
                    &mut self.driver,
                    &mut self.probes,
                    message,
                    request_receipt,
                );
                return None;
            }
            message @ (Message::AtlasComposition { .. }
            | Message::AtlasDrawn { .. }
            | Message::AtlasPixels { .. }
            | Message::GalleryMouseDelivered
            | Message::NumberClipboardPrepared { .. }
            | Message::NumberInvalidDelivered
            | Message::NumberPasteDelivered(_)
            | Message::NumberPasteRead { .. }
            | Message::UpscalePixels { .. }) => {
                self.retained.callback(
                    &mut self.driver,
                    &mut self.probes,
                    message,
                    request_receipt,
                );
                return None;
            }
            message @ (Message::AnnotationControlPixels { .. }
            | Message::AnnotationPixels { .. }) => {
                self.annotation_scenario.callback(
                    &mut self.driver,
                    &mut self.probes,
                    message,
                    request_receipt,
                );
                return None;
            }
            message @ (Message::WorkspaceFpsDrawn(_) | Message::WorkspaceFpsPixels(_)) => {
                self.pixel_checks
                    .callback(&mut self.driver, message, request_receipt);
                return None;
            }
        };
        self.update_location(control, bounds, input_area)
    }
    /// Check run, probe and draw ownership before acting on an asynchronous result.
    pub(crate) fn accepts_message(&self, message: &Message) -> bool {
        self.probes
            .accepts_message(&self.driver, &self.pixel_checks, message)
    }

    /// Observe current model and presentation state before advancing the responsible phase.
    fn advance_transition(
        // CLEANUP-IGNORE: Public advancement and its transition body take the same explicit inputs but perform different lifecycle work.
        &mut self,
        model: &ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
        applied_scale: f32,
        router: &crate::view::router::Router,
        active: FeatureId,
        surface: Option<crate::presentation_surface::Surface>,
        status_open: bool,
    ) -> Task<RootMessage> {
        let frame = surface.and_then(|surface| surface.frame);
        self.driver.report_phase_progress();
        if !self.driver.running() {
            return Task::none();
        }
        if let Some(dark) = self.driver.desired_dark {
            let Some(snapshot) = model.settings_snapshot.as_ref() else {
                return Task::none();
            };
            if settings.has_local_edits() {
                return Task::none();
            }
            if snapshot.settingsstate.ui.darkmode != dark {
                return Task::done(RootMessage::Settings(
                    crate::view::settings::Message::DarkModeChanged(dark),
                ));
            }
            self.driver.desired_dark = None;
        }
        if !reporting_enabled()
            && matches!(
                self.driver.phase,
                Phase::AwaitWorkspaceFps | Phase::AwaitWorkspaceFpsPixels
            )
        {
            self.pixel_checks.cancel_workspace_fps(&mut self.driver);
        }
        self.driver.input_scale = applied_scale;
        self.probes.observe_presentation(&mut self.driver, frame);
        self.driver
            .reporting
            .observe(|reporting| reporting.explore_snapshot(model, settings));
        if !self.status.permits(&self.driver.phase, model) {
            let phase = self.driver.phase.clone();
            self.driver.fail_detail(|| {
                match model.notices.latest() {
                    Some(notice) => format!(
                        "{:?}: unexpected session notification {} during {phase:?}: {}",
                        notice.error.kind, notice.id.0, notice.error.detail
                    ),
                    None => format!("Unexpected session notification state during {phase:?}"),
                }
                .into()
            });
            return Task::none();
        }
        // Browser input is delivered asynchronously. Locate the overlay only
        // after the owning component has observed its opening interaction.
        if matches!(self.driver.phase, Phase::StatusPanel) && !status_open {
            return Task::none();
        }
        match self.driver.phase.route().0 {
            PhaseOwner::Bootstrap => self.driver.bootstrap(&mut self.widgets, model),
            PhaseOwner::Workflows(step) => self.workflows.advance_workflows(
                &mut self.widgets,
                &mut self.driver,
                step,
                model,
                settings,
                active,
                surface,
                router,
            ),
            PhaseOwner::Fps => self.pixel_checks.advance_pixel_checks(
                &mut self.driver,
                model,
                settings,
                applied_scale,
            ),
            PhaseOwner::Retained => self.retained.advance_retained(
                &mut self.driver,
                &mut self.pixel_checks,
                &mut self.probes,
                &mut self.widgets,
                model,
                settings,
                router,
                active,
                surface,
            ),
            PhaseOwner::Lifecycle => self.lifecycle.advance_lifecycle(
                &mut self.driver,
                &mut self.widgets,
                model,
                settings,
                applied_scale,
                active,
            ),
            PhaseOwner::Annotation => self.annotation_scenario.advance_annotation_checks(
                &mut self.widgets,
                &mut self.driver,
                &mut self.probes,
                model,
                settings,
                applied_scale,
                active,
                surface,
            ),
            PhaseOwner::Callback => Task::none(),
        }
    }
}

#[cfg(test)]
pub(crate) mod tests;

impl Driver {
    /// Check whether the current operation already reached the control channel.
    fn control_published(&self) -> bool {
        self.control_phase.as_ref() == Some(&self.phase)
    }

    /// Exclude disabled, terminal and pending timing-reload phases from active work.
    pub(super) fn running(&self) -> bool {
        !matches!(
            self.phase,
            Phase::Disabled
                | Phase::Complete
                | Phase::Failed
                | Phase::Workflows(workflows::Step::Screen(
                    workflows::live_screen::Stage::TimingReload,
                ))
        )
    }
    /// Mark failure and return a task that schedules no continuation.
    #[track_caller]
    pub(super) fn fail_task(&mut self, detail: &str) -> Task<RootMessage> {
        self.fail(detail);
        Task::none()
    }
    /// Report a scenario error at its caller's source line.
    #[track_caller]
    pub(super) fn fail(&mut self, detail: &str) {
        self.fail_detail(|| std::borrow::Cow::Borrowed(detail));
    }
    /// Bound failure text on a UTF-8 boundary, release pending browser state and stop advancement.
    #[track_caller]
    pub(super) fn fail_detail<'a>(&mut self, detail: impl FnOnce() -> std::borrow::Cow<'a, str>) {
        if self.generation != 0 {
            self.failure_line = std::panic::Location::caller().line();
            let detail = detail();
            let mut end = detail
                .len()
                .min(crate::generated::INTEGRATION_FAILURE_MAX_BYTES);
            while !detail.is_char_boundary(end) {
                end -= 1;
            }
            self.failure.clear();
            self.failure.push_str(&detail[..end]);
            reporting::record!("integration.failed", "", &self.failure, [0.0; 4]);
        }
        crate::presentation_surface::end_capacity_acceptance();
        #[cfg(target_arch = "wasm32")]
        {
            restore_canvas_size_js();
            cancel_number_edit_js();
        }
        self.phase = Phase::Failed;
    }
    /// Queue one focus traversal with the requested activation key.
    pub(super) fn activate_with_keyboard(&mut self, control: impl Into<String>, space: bool) {
        self.keyboard = Some(KeyboardActivation {
            control: control.into(),
            space,
            started: false,
        });
    }
    /// Click the measured control and record failure if browser dispatch is rejected.
    #[track_caller]
    pub(super) fn click_located(&mut self, input_bounds: Rectangle) -> Option<train::Message> {
        self.click_with_failure(input_bounds, "Firefox click dispatch failed")
    }

    /// Dispatch a pointer click or fail with the caller's diagnostic.
    #[track_caller]
    fn click_with_failure(
        &mut self,
        input_bounds: Rectangle,
        detail: &str,
    ) -> Option<train::Message> {
        if !click(input_bounds) {
            self.fail(detail);
        }
        None
    }
    /// Enter a phase and schedule a scoped wake without requiring another draw.
    pub(super) fn advance_to(&mut self, phase: Phase) -> Task<RootMessage> {
        reporting::record!(
            "integration.phase_advanced",
            "",
            &format!("{phase:?}"),
            [0.0; 4],
        );
        self.phase = phase;
        // A completed local step has no pending native event to wake its
        // successor. Queue one continuation without requiring another draw.
        let continuation = Task::done(RootMessage::Integration(Message::Scoped {
            generation: self.generation,
            receipt: None,
            message: Box::new(Message::Advance),
        }));
        continuation
    }
    /// Offer the current phase to the diagnostic progress observer.
    pub(super) fn report_phase_progress(&self) {
        self.reporting
            .observe(|reporting| reporting.phase_progress(&self.phase));
    }
}

impl Driver {
    /// Select the initial scenario after settings, window and fixture inputs are ready.
    fn bootstrap(
        &mut self,
        widgets: &mut widget_ops::RevealState,
        model: &ApplicationModel,
    ) -> Task<RootMessage> {
        match self.phase.clone() {
            Phase::AwaitBootstrap
                if model.connection == ConnectionState::Connected
                    && model.settings_snapshot.is_some()
                    && model.window_width > 0
                    && model.window_height > 0
                    && !self.dataset_source.is_empty()
                    && !self.compiled_directory.is_empty()
                    && !self.resolution.is_empty() =>
            {
                reporting::record!(
                    "integration.bootstrap",
                    "",
                    "typed-bootstrap",
                    [
                        model.window_width.into(),
                        model.window_height.into(),
                        0.0,
                        0.0,
                    ],
                );
                if self.viewer_scenario == "scratch" {
                    return self.advance_to(Phase::Workflows(workflows::Step::Scratch(
                        workflows::scratch::Stage::Page,
                    )));
                }
                if self.screen_scenario.is_some() {
                    return self.advance_to(Phase::Workflows(workflows::Step::Screen(
                        workflows::live_screen::Stage::Page,
                    )));
                }
                if self.viewer_scenario == "keypoints" {
                    return self.advance_to(Phase::Workflows(workflows::Step::Keypoints(
                        workflows::keypoints::Stage::SelectPage,
                    )));
                }
                if matches!(self.viewer_scenario.as_str(), "workflows" | "workflows-oom") {
                    return self.advance_to(Phase::Workflows(workflows::Step::Train));
                }
                if !self.viewer_scenario.is_empty() {
                    self.phase = Phase::TrainNavigation;
                    return widgets.arm(self, crate::view::navigation::stable_id(FeatureId::Train));
                }
                self.phase = Phase::SettingsOpen;
                widgets.arm(self, "navigation.settings")
            }
            _ => Task::none(),
        }
    }
}

impl Controller {
    /// Process a running scenario callback and return any resulting Train message.
    pub fn update(&mut self, message: Message) -> Option<train::Message> {
        if !self.driver.running() {
            return None;
        }
        let result = self.update_probe_message(message);
        self.finish_transition();
        result
    }
}

impl Controller {
    /// Validate a server deadline request and fail with current model, transport and rendering
    /// context.
    pub(crate) fn report_failure_context(
        &mut self,
        receipt: &crate::generated::IntegrationControlReceipt,
        model: &ApplicationModel,
        connection: Option<&crate::transport_connection::Connection>,
        surface: Option<crate::presentation_surface::Surface>,
        settings_pending: bool,
        router: &crate::view::router::Router,
    ) -> Result<(), &'static str> {
        if receipt.kind != crate::generated::IntegrationControlKind::FailureContextRequested
            || !integration_receipt_valid(receipt, IntegrationSender::Server)
            || receipt.sequence != self.driver.control_sequence
        {
            return Err("invalid failure context request");
        }
        let detail = format!(
            "acceptance deadline: phase={:?}; explore={:?}; requested={:?}/{:?}; foreground={:?}; mutable={}; settings_pending={}; presentation={:?}; surface={:?}; retained={:?}; detail={}; {}; {}; sampleable={:?}; compile_options={}",
            self.driver.phase,
            model.explore.snapshot.as_ref().map(|value| (
                value.ready,
                value.busy,
                value.renderpending,
                value.mode,
                value.selectedimage,
                crate::presentation_surface::metadata::offered::<
                    crate::generated::ExploreImageMetadata,
                >()
                .map(|image| image.frame.clone()),
            )),
            model.explore.requested_selection,
            model.explore.desired_selection,
            model.foreground_visual(),
            model.explore_mutation_available(),
            settings_pending,
            model.presentation,
            surface,
            crate::presentation_surface::retained_surface(),
            model.explore.snapshot.as_ref().is_some_and(|snapshot| {
                pixel_checks::displayed_detail(surface, snapshot).is_some()
            }),
            self.annotation_scenario.failure_context(model),
            connection.map_or_else(
                || "no connection".into(),
                |value| value.integration_failure_context()
            ),
            self.probes.annotation_observation().frame_ready,
            router.train.compile_options_visible(),
        );
        self.driver.fail(&detail);
        self.finish_transition();
        Ok(())
    }
    /// Apply a server control receipt and clean up failed transitions before returning.
    pub(crate) fn receive_control(
        &mut self,
        receipt: crate::generated::IntegrationControlReceipt,
    ) -> Result<(), &'static str> {
        let result = self.receive_control_transition(receipt);
        self.finish_transition();
        result
    }
}

impl Controller {
    /// Coordinate pending input, fixture state and measurements with the next application step.
    pub fn advance(
        &mut self,
        model: &ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
        applied_scale: f32,
        router: &crate::view::router::Router,
        active: FeatureId,
        surface: Option<crate::presentation_surface::Surface>,
        status_open: bool,
    ) -> Task<RootMessage> {
        if self.status.fixture.is_some() && !model.notices.is_empty() {
            self.driver
                .fail("Unexpected native notification during Status fixture");
        }
        if matches!(self.driver.phase, Phase::Failed | Phase::Disabled) {
            return self.status.cleanup(model);
        }
        if let Some(input) = &mut self.driver.keyboard {
            if std::mem::replace(&mut input.started, true) {
                return Task::none();
            }
            return widget_ops::activate_with_keyboard(
                input.control.clone(),
                input.space,
                self.driver.generation,
            );
        }
        if matches!(self.driver.phase, Phase::StatusExercise(_)) {
            self.driver.report_phase_progress();
            if active != FeatureId::Train {
                self.driver
                    .fail("Status interaction navigated away from Train");
                return self.status.cleanup(model);
            }
            if !self.status.prepare(&mut self.driver, model, settings) {
                return if matches!(self.driver.phase, Phase::Failed) {
                    self.status.cleanup(model)
                } else {
                    Task::none()
                };
            }
            return self.status.exercise(&self.driver);
        }
        if matches!(self.driver.phase, Phase::StatusFixtureBegin) {
            self.begin_status_fixture(model);
        }
        if matches!(self.driver.phase, Phase::StatusFixtureEnd) {
            if self.status.begin_healthy() {
                self.driver.phase = Phase::StatusExercise(32);
                return self.status.exercise(&self.driver);
            }
            self.status.fixture = None;
            self.driver.phase = Phase::TrainCard;
        }
        let fixture = self.status.fixture.take();
        let observed = fixture.as_ref().unwrap_or(model);
        let running = self.driver.running();
        if running {
            reporting::primary_page(active, applied_scale);
        }
        let measurements = if running {
            self.driver
                .reporting
                .primary_measurements(self.driver.generation)
        } else {
            None
        };
        let result = self.advance_transition(
            observed,
            settings,
            applied_scale,
            router,
            active,
            surface,
            status_open,
        );
        self.status.fixture = fixture;
        if running {
            self.finish_transition();
        }
        match measurements {
            Some(measurements) => Task::batch([measurements, result]),
            None => result,
        }
    }
    /// Release widget lookup and retained input state after a failed transition.
    fn finish_transition(&mut self) {
        if matches!(self.driver.phase, Phase::Failed) {
            self.widgets.location_completed();
            self.retained.cancel_input();
        }
    }
}
