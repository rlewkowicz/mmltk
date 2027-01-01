//! Retain one real proposal while both sources exercise the same rendered controls.
use super::{Step, control};
use crate::generated::*;
use crate::integration_control::{Driver, Phase, ProbeOutcome, probe, widget_ops};
use crate::message::Message as RootMessage;
use crate::presentation_surface as surface;
use crate::view::settings::SettingsModel;
use crate::view_model::ApplicationModel;
use iced::{Rectangle, Task};

/// Select a browser pixel comparison for the held proposal, assist preview or review scene.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Pixel {
    /// Retain the held proposal region as the comparison baseline for exclusion.
    Contained,
    /// Require more than eight changed pixels in the same region after excluding the crossing
    /// proposal.
    Excluded,
    /// Locate a caption interior and retain its geometry for a crossing rule.
    CaptionGeometry,
    /// Sample the same area with labels turned off as a baseline.
    NoCaption,
    /// Require the restored caption to match its first draw and differ visibly from the plain
    /// background.
    Caption,
    /// Require the crossing background rule to reduce the changed caption pixel count by more than
    /// half.
    Crossed,
    /// Capture visible detections before editing the selected class threshold.
    Proposals,
    /// Compare the held image after raising the class threshold to one.
    Filtered,
    /// Require fewer than eight changed pixels relative to the original proposals after removing
    /// the override.
    Inherited,
    /// Remember review workspace pixels before adding an assist seed.
    AnnotationBase,
    /// Compare review pixels after undo removes the seed.
    AnnotationRestored,
    /// Require the preview to return after redoing the seed.
    AnnotationAgain,
    /// Retain five clean samples only when the four red points and dark background match the
    /// fixture.
    Clean,
    /// Check the additive mask against the clean image.
    Amplify,
    /// Require all five sampled colors to return within nine channel levels of the clean image when
    /// hiding the layer.
    HiddenLayer,
    /// Confirm the effect returns when the layer becomes visible again.
    ShownLayer,
    /// Require both seeds together to restore the five sampled colors to their clean values within
    /// tolerance.
    Subtract,
    /// Verify the one-seed preview after reversing subtraction.
    Undo,
    /// Compare the two-seed result after reapplying subtraction.
    Redo,
    /// Inspect the selected pattern with subtractive mask polarity.
    Suppress,
    /// Require the inverted suppression to leave selected pixels unchanged within tolerance and
    /// increase blue outside the selection.
    Invert,
    /// Compare the annotation preview with its unmodified review baseline.
    Annotation,
    /// Sample the held detections with neon masks enabled.
    Neon,
    /// Inspect the neon rendering at reduced mask opacity.
    NeonOpacity,
    /// Require over 98 percent grayscale pixels plus dark, bright and white samples from the fitted
    /// edge image.
    BlackWhiteEdges,
}
impl IntegrationWriterGate {
    /// Continue to pressure generation after arming or failure inspection after release.
    pub(in crate::integration_control) fn ready(self) -> Stage {
        match self {
            Self::Arm => Stage::TriggerWriter,
            Self::Release => Stage::FailedWriter,
        }
    }
}
/// Drive one held-frame policy, collection, annotation or streaming interaction.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Stage {
    /// Request the next analyzed frame for inspection.
    Hold,
    /// Select a displayed proposal and preserve its source, class and initial display settings.
    Classes,
    /// Ensure detection boxes are visible for the class exercise.
    Boxes,
    /// Wait for visible boxes before recording the initial proposal pixels.
    BeforeThreshold,
    /// Enable neon mask rendering on the held image.
    Neon,
    /// Sample the neon overlay once the display change settles.
    NeonPixels,
    /// Move mask opacity to forty percent of the track.
    NeonOpacity,
    /// Require opacity within 0.02 of 0.4 before comparing the overlay.
    NeonOpacityPixels,
    /// Return the opacity slider to its captured position.
    NeonRestore,
    /// Toggle neon rendering back after opacity restoration.
    NeonOff,
    /// Require the original neon preference before editing class policy.
    NeonRestored,
    /// Open the controls for the selected proposal's class.
    OpenClass,
    /// Enable a per-class policy independent of global display defaults.
    Override,
    /// Set the detection limit to one for the selected class.
    Maximum,
    /// Require at most one displayed result for that class before clearing the limit.
    MaximumSet,
    /// Move the class forward in mask order after clearing its detection cap.
    MaskFront,
    /// Return the class toward its original position after confirming a positive order.
    MaskBack,
    /// Capture the original threshold at order zero and enter a distinct fractional value.
    MaskRestored,
    /// Require the typed threshold in both policy and decision before restoring it.
    TypedThreshold,
    /// Confirm the original threshold returned without changing the detection limit.
    RestoreThreshold,
    /// Drag the class confidence slider to its exact upper endpoint.
    Threshold,
    /// Require threshold filtering to preserve raw confidence before sampling.
    Reset,
    /// Remove the active class override with its reset control.
    ResetClick,
    /// Require the displayed proposal to inherit global confidence again.
    Restored,
    /// Restore the initial box preference after class policy checks.
    OriginalBoxes,
    /// Open sample controls once the original display choice settles.
    SamplePanel,
    /// Select explicit dimensions for saved examples.
    Custom,
    /// Change the custom sample width to 320 pixels.
    Width,
    /// Set sample height to 256 pixels after the width settles.
    Height,
    /// Begin collection once the native save geometry is 320 by 256.
    Start,
    /// Publish the held image as a manually kept sample.
    Keep,
    /// Require a published keep matching the held source and capture its segment identity.
    Stop,
    /// Request external control of the writer before generating automatic samples.
    ArmWriter,
    /// Wait for the fixture to arm or release the sample writer.
    AwaitWriter(
        /// Identify the writer action whose acknowledgement selects the continuation.
        IntegrationWriterGate,
    ),
    /// Open region policy controls to trigger automatic collection.
    TriggerWriter,
    /// Arm a new background rectangle before drawing across the full crop.
    DrawAll,
    /// Drag between the first and last pixel centers to include boundary proposals.
    WaitPending,
    /// Require pressure and a newer pending automatic sample in the kept segment.
    ShowPending,
    /// Inspect the pending count while capture runs under writer pressure.
    ShowPressure,
    /// Check that pressure is visibly reported before requesting release.
    ReleaseWriter,
    /// Record pending work and release the writer with the held selection intact.
    PressureObserved,
    /// Require a failed sample in the original segment, zero pending work and one saved example.
    FailedWriter,
    /// Record visible writer failure while capture continues on the original hold.
    ShowFailure,
    /// Open region controls to remove the temporary collection rule.
    FailureObserved,
    /// Delete the full-crop background region.
    RemoveAll,
    /// Wait for the policy to clear before returning to samples.
    RemoveRule,
    /// Start collection again after the writer failure.
    RestartCollection,
    /// Stop the restarted collection once it becomes active.
    StopCollection,
    /// Open annotation refinement when collection is idle and the held image is available.
    OpenCandidate,
    /// Advance through review candidates to the held proposal and inspect it.
    FindCandidate,
    /// Recover finite proposal bounds and derive regions for containment checks.
    ReadCandidate,
    /// Return to live region editing with the inspected candidate's geometry.
    ReturnCandidate,
    /// Enable boxes as needed and start an allowed region.
    Allowed,
    /// Assign the held proposal's class to the new region.
    AssignAllowed,
    /// Draw a rectangle that encloses the chosen proposal.
    DrawAllowed,
    /// Require containment to admit and display the proposal before inspecting classes.
    AllowedInside,
    /// Check visible pixels for the admitted detection.
    VisibleInside,
    /// Return to region controls after the inside comparison.
    InsideReturn,
    /// Delete the enclosing region before drawing an exclusion case.
    InsideDelete,
    /// Begin another allowed region once the first rule clears.
    DeleteAllowed,
    /// Assign the same class to the partially overlapping region.
    OutsideAllowed,
    /// Draw the boundary that excludes part of the original detection.
    AssignOutside,
    /// Require exclusion from display while preserving eligibility for training.
    DrawOutside,
    /// Sample the held canvas with the selected proposal excluded.
    AllowedOutside,
    /// Locate a catalog row with no displayed detections.
    InspectEmpty,
    /// Verify the empty class row and begin restoring box visibility.
    EmptyRow,
    /// Return to region controls when the original box setting is active.
    RestoreBoxes,
    /// Allow a detection cut off by its assigned region.
    EnableCutoff,
    /// Require the admitted box to stay within region bounds, then disable cutoff.
    CheckCutoff,
    /// Check that full containment again excludes the crossing detection.
    RestoreContainment,
    /// Delete the partially overlapping policy region.
    RemoveOutside,
    /// Require restored display before exercising class and background rectangle edits.
    DeleteOutside,
    /// Draw the test rectangle and continue to nesting or movement according to its kind.
    Draw,
    /// Assign a class to the rectangle before manipulation.
    AssignManipulationClass,
    /// Save the outer class region and start a nested allowed region.
    NewNested,
    /// Associate the inner rectangle with the same class.
    AssignNested,
    /// Draw the smaller rectangle inside the first one.
    DrawNested,
    /// Select the outer rectangle and remember the inner geometry before dragging.
    SelectOuter,
    /// Drag within the enclosed rectangle while the outer region is selected.
    DragNested,
    /// Verify only the inner rectangle moved without resizing and remove it.
    MovedNested,
    /// Drag the remaining class or background region down and right.
    MoveRegion,
    /// Check translation preserved size and enlarge the region from its lower-right corner.
    ResizeRegion,
    /// Verify growth on both axes and drag only the right edge outward.
    ResizeEdge,
    /// Require width-only growth before disabling the edited region.
    DisableRegion,
    /// Remove a disabled region and continue to background or caption checks.
    DeleteRegion,
    /// Acquire a rendered proposal label after removing temporary regions.
    AcquireLabel,
    /// Capture caption geometry while labels are available.
    LabelsOff,
    /// Turn off labels to measure the underlying image.
    DisableLabel,
    /// Record the label-free interior after the display preference settles.
    CaptionBase,
    /// Reenable labels for a paired caption comparison.
    LabelOn,
    /// Require visible labels and compare the recorded caption area.
    CaptionShown,
    /// Create a background rule to cross the proposal caption.
    CrossNew,
    /// Draw the region through the previously measured label area.
    CrossDraw,
    /// Associate the crossing rule with the proposal class.
    CrossClass,
    /// Wait for the targeted rule before switching to class controls.
    CrossInspect,
    /// Compare caption pixels after the background policy reaches the displayed image.
    CrossView,
    /// Return to region editing after observing the crossed caption.
    CrossReturn,
    /// Remove the temporary caption rule.
    CrossDelete,
    /// Restore the original label choice after deleting the crossing rule.
    RestoreLabel,
    /// Open live assist once temporary region policies are gone.
    Assist,
    /// Disable ordinary detection overlays before adding the test assist layer.
    Layer,
    /// Remember the new layer and type a maximum of twelve islands.
    Pick,
    /// Require the typed island limit before moving its slider to the minimum.
    ShapeInput,
    /// Confirm one island and set a two-pixel minimum segment width.
    ShapeRestored,
    /// Require the minimum width and enter a maximum of three pixels.
    SegmentMinimum,
    /// Confirm the upper width bound and choose inside measurement.
    SegmentWidth,
    /// Switch width measurement to the outside after confirming the inside mode.
    SegmentInside,
    /// Require outside measurement before clearing the maximum width.
    SegmentOutside,
    /// Clear the minimum segment width after the upper limit reaches zero.
    SegmentOff,
    /// Confirm both width limits are disabled before enabling hint fill.
    MinimumOff,
    /// Set the enabled hint fill's growth radius to 24 pixels.
    HintEnabled,
    /// Confirm the growth value before moving color tolerance to one quarter.
    HintGrowth,
    /// Verify the tolerance and disable dominant-component filtering.
    HintTolerance,
    /// Turn off hint fill after allowing multiple components.
    HintComponents,
    /// Begin a layer color pick once hint filling is disabled.
    HintRestored,
    /// Sample the principal fixture point on the current workspace.
    PickPoint,
    /// Require the layer to use the returned swatch before opening advanced color settings.
    UsePick,
    /// Move the lower outer hue control to twelve percent of its track.
    ColorDetails,
    /// Set the upper outer hue range to the corresponding track fraction.
    OuterPlus,
    /// Toggle connected color selection for the active layer.
    Connected,
    /// Select additive seeding for the held sample.
    AddSeed,
    /// Place a positive seed at the same point used for color picking.
    AddPoint,
    /// Require an eligible additive result and capture clean pixels before preview.
    ShowLayer,
    /// Switch from clean display to the assist layer preview.
    EnableLayer,
    /// Wait for the live image to carry the applied preview before comparing amplification.
    Amplified,
    /// Toggle the selected preview layer out of view.
    HideLayer,
    /// Require the hidden layer list and rendered preview to agree before checking pixels.
    LayerHidden,
    /// Return the selected layer to the visible preview.
    ShowLayerAgain,
    /// Check the effect after the hidden layer list becomes empty.
    LayerShown,
    /// Activate subtractive seeding on the same assist layer.
    SubtractSeed,
    /// Place a negative seed over the original sample point.
    SubtractPoint,
    /// Verify the eligible subtraction result before changing history.
    Undo,
    /// Reverse the last seed edit on the active layer.
    UndoClick,
    /// Compare the preview after undo restores a single seed.
    UndoPixels,
    /// Reapply the most recently undone layer edit.
    Redo,
    /// Verify the preview after redo restores both seeds.
    RedoPixels,
    /// Invert the layer for a uniform evidence check.
    Uniform,
    /// Require unchanged confidence with additive polarity before opening classes.
    PositiveClasses,
    /// Verify the selected row is visible with zero evidence and unchanged confidence.
    PositiveRow,
    /// Return from class inspection to edit the assist polarity.
    PositiveReturn,
    /// Select subtraction for the uniform mask.
    NegativePolarity,
    /// Check that uniform negative evidence also leaves the raw score unchanged.
    NegativeClasses,
    /// Observe the class row with subtractive polarity and neutral evidence.
    NegativeRow,
    /// Reopen assist controls after the negative confidence check.
    NegativeReturn,
    /// Return the layer to its ordinary orientation.
    RestoreNormal,
    /// Undo the seed edit before testing mask suppression.
    Restore,
    /// Set the selected layer's mask operation to subtract.
    Suppress,
    /// Capture the suppressive pattern before reversing its spatial effect.
    Invert,
    /// Invert the subtractive mask.
    InvertClick,
    /// Compare pixels under the inverted suppression pattern.
    Amplify,
    /// Restore additive mask polarity after checking inversion.
    AmplifyClick,
    /// Remove inversion to recover the ordinary mask orientation.
    Normal,
    /// Disable score adjustment while retaining the preview recipe.
    PreviewOnly,
    /// Require raw and adjusted scores to agree before restoring addition.
    RestorePixels,
    /// Turn off the preview when additive polarity is confirmed.
    PreviewOff,
    /// Disable the layer after returning to the ordinary live view.
    DisableLayer,
    /// Confirm a disabled layer contributes zero evidence before reenabling it.
    EnableAgain,
    /// Commit the enabled assist policy to live processing.
    ApplyLive,
    /// Enter the fixture's Wayland Live profile name.
    ProfileName,
    /// Request persistence of the current live policy profile.
    ProfileSave,
    /// Require the named profile in native settings before refinement.
    ProfileSaved,
    /// Open annotation refinement for the held image with applied policy layers.
    Refine,
    /// Find the chosen candidate in a newer review epoch and record object count.
    Inspect,
    /// Select the first available category for creating a reviewed object.
    ReviewClass,
    /// Sample the existing annotation image before changing the review recipe.
    ReviewBaseline,
    /// Match the original candidate and raw score before initiating a review color pick.
    ReviewPick,
    /// Pick the fixture color on the rendered annotation workspace.
    ReviewPickPoint,
    /// Store opacity and inversion before entering an alternate fractional opacity.
    ReviewColor,
    /// Ensure only opacity changed, then restore its original value.
    TypedReviewOpacity,
    /// Require restored opacity, inversion and object count before enabling color selection.
    RestoreReviewOpacity,
    /// Expose advanced color controls for the review recipe.
    ReviewDetails,
    /// Adjust the lower hue range for the sampled annotation color.
    ReviewOuterMinus,
    /// Confirm the lower edit before adjusting the upper hue range.
    ReviewOuterPlus,
    /// Require the upper range change before toggling connected selection.
    ReviewConnected,
    /// Activate additive seeding in the annotation review.
    ReviewAdd,
    /// Place a seed at the principal source point on the paired annotation draw.
    ReviewPoint,
    /// Sample the seeded preview before creating an annotation object.
    Create,
    /// Undo the review seed through the assist history control.
    ReviewUndo,
    /// Require empty seeds and available redo before comparing restored pixels.
    ReviewRestored,
    /// Reapply the review seed after verifying restoration.
    ReviewRedo,
    /// Check the preview again with one restored seed.
    ReviewAgain,
    /// Apply the selected category and assist result as a new object.
    ApplyCreate,
    /// Require exactly one new object and an idle editor before saving the review.
    Save,
    /// Return to live only after a newer published review matches source, epoch and revision.
    Return,
    /// Resume following after the original held selection is restored.
    Resume,
    /// Choose Canny edges on a current following image.
    LiveEdges,
    /// Reset the gap radius to zero after confirming a three-pixel radius.
    EdgeGap,
    /// Toggle white edge filling once the gap setting is reset.
    EdgeGapRestored,
    /// Confirm white filling and return the layer to black filling.
    WhiteFill,
    /// Enable the edge overlay after confirming white filling is disabled.
    BlackFill,
    /// Lower the weak edge threshold to 0.05 for the low-contrast camera selection.
    LivePreview,
    /// Set the strong edge threshold to 0.15 after the lower setting settles.
    EdgeLow,
    /// Set a three-pixel edge gap radius once the high threshold is confirmed.
    EdgeHigh,
    /// Switch the applied edge overlay to a monochrome rendering.
    LivePick,
    /// Verify the applied black and white edge preview against the current frame.
    BlackWhiteEdges,
    /// Reenable ordinary edge overlay before sampling a live color.
    RestoreEdgeOverlay,
    /// Arm color picking once the edge overlay reaches the image.
    LivePickReady,
    /// Pick from the drawn streaming frame at the principal fixture point.
    LivePickPoint,
    /// Require a returned swatch while following and disable the preview.
    LivePicked,
    /// Reveal the live workspace for zoom interaction after preview ends.
    LivePreviewOff,
    /// Zoom around a point forty percent across and down the displayed image.
    ZoomLive,
    /// Check twofold magnification after the source advances by at least three sequences with
    /// unchanged capture geometry.
    ZoomPersist,
    /// Send a large reverse zoom gesture to fit the running image.
    ZoomFit,
    /// Apply the policy once at least three sequences have elapsed since fitting and the original
    /// bounds agree within 0.75 backing pixels.
    ZoomFitted,
    /// Open region policy controls for the first live crop.
    LiveCropPanel,
    /// Mark the first crop as background.
    LiveCropBackground,
    /// Enable false-positive saving for that background crop.
    LiveCropSave,
    /// Start false-positive collection through its checkbox.
    LiveCropStart,
    /// Wait for a saved sample before stopping collection.
    LiveCropCollect,
    /// Disable crop saving once the collection is idle.
    LiveCropStop,
    /// Remove the background flag after false-positive saving is disabled.
    LiveCropUnsave,
    /// Create a background region after the crop-specific policy clears.
    LiveCropReset,
    /// Drag a rectangular rule across a current following image.
    LiveRegionDraw,
    /// Require a nontrivial background rectangle while following, then delete it.
    LiveRegionSaved,
    /// Return to assist after the live region disappears.
    LiveRegionRemoved,
    /// Remove the test assist layer from the policy draft.
    LiveRegionReturn,
    /// Apply layer removal before restoring sampling defaults.
    CleanupApply,
    /// Open sample settings when no applied assist layers remain.
    OriginalSamples,
    /// Reinstate the captured custom sample width.
    OriginalWidth,
    /// Wait for width restoration and reinstate the original height.
    OriginalHeight,
    /// Restore the initial size mode once the saved dimensions agree.
    OriginalMode,
    /// Reconcile overlay preferences and resume the originating scenario with cleanup settled.
    Finish,
    /// Start a canvas comparison against the expected drawn product.
    Pixels(
        /// Select the pattern or image area to verify on this draw.
        Pixel,
    ),
    /// Hold the driver until a matching browser sample returns.
    WaitPixels(
        /// Distinguish the outstanding pixel comparison from stale results.
        Pixel,
    ),
    /// Await delivery of a review interaction issued against settled geometry.
    Input,
    /// Locate the workspace again before entering the saved continuation.
    Reveal,
}
/// Begin live review by requesting a held frame.
pub(super) fn start() -> Phase {
    phase(Stage::Hold)
}
/// Wrap a review stage for dispatch through the workflow driver.
fn phase(stage: Stage) -> Phase {
    Phase::Workflows(Step::Review(stage))
}
/// Retain proposal identity, edit baselines and draw ownership through the review sequence.
#[derive(Default)]
pub(in crate::integration_control) struct State {
    /// Camera or screen frame identity used to match samples and annotation review.
    source: Option<LiveFrameId>,
    /// Require the same held selection across writer pressure and navigation.
    hold: u64,
    /// Catalog class reference of the chosen displayed proposal.
    reference: i32,
    /// Preserve the original region, candidate identity and raw confidence.
    candidate: Option<LiveDecision>,
    /// Flatten region-local proposal indices into the annotation review ordering.
    candidate_index: u32,
    /// Restore the full sample configuration after saving custom-sized examples.
    original_samples: Option<LiveSampleSettings>,
    /// Stable class-row identity incorporating catalog revision and row.
    class_id: String,
    /// Identify the region assignment control by catalog and class name.
    class_key: String,
    /// Track the newly added assist layer across edits and deletion.
    layer_id: u32,
    /// Remember initial box visibility before forcing proposal evidence.
    boxes: bool,
    /// Restore the user's caption setting after crossing tests.
    labels: bool,
    /// Preserve mask visibility while isolating assist effects.
    masks: bool,
    /// Return skeleton overlays to their initial display state.
    skeletons: bool,
    /// Compare the restored neon setting with its pre-exercise value.
    neon_masks: bool,
    /// Original normalized mask opacity used after the forty-percent check.
    mask_opacity: f32,
    /// Proposal bounds anchoring the paired caption samples.
    label: Option<AnnotationBox>,
    /// Normalized endpoints for the temporary background rule through the caption.
    cross: Option<[(f32, f32); 2]>,
    /// Expect filtering to change pixels when a displayed class member scores below one.
    filter_change: bool,
    /// Initial scene count used to detect unexpected changes and verify one creation.
    objects: usize,
    /// Require a later annotation training save before returning to live capture.
    save_generation: u64,
    /// Retain the previous region dimensions for translation and resizing checks.
    old_crop: Option<VisualRegion>,
    /// Exercise class rectangle manipulation before repeating it for background policy.
    manipulated_class: bool,
    /// Ensure dragging a nested rectangle leaves the enclosing rule unchanged.
    outer_region: Option<LivePolicyRegion>,
    /// Normalized region enclosing the candidate's untrimmed bounds.
    inside: Option<[(f32, f32); 2]>,
    /// Normalized region crossing the candidate boundary to test cutoff.
    outside: Option<[(f32, f32); 2]>,
    /// Require the second refinement session to advance beyond the first review.
    early_epoch: u64,
    /// Associate pending and failed automatic writes with the manually kept segment.
    writer_segment: u64,
    /// Match the failed collection's segment path to the published sample destination.
    writer_root: String,
    /// Inspect visible text instead of activating the next located control.
    mark_text: bool,
    /// Save the continuation while location, presentation or browser input settles.
    after: Option<Stage>,
    /// Replacement text and byte length of the previously formatted value to select.
    field: Option<(String, usize)>,
    /// Store the pre-edit class threshold or review opacity for restoration.
    original_scalar: f32,
    /// Require typed opacity changes to preserve the original inversion state.
    original_review_inverted: bool,
    /// Normalized slider endpoint for the next drag.
    fraction: Option<f32>,
    /// Normalized start and end points, equal for a single image pick.
    gesture: Option<[(f32, f32); 2]>,
    /// Require the drawn content to match this image before sampling or interacting.
    expected: Option<VisualFrame>,
    /// Bind a following gesture to capture geometry and view while allowing newer frames.
    following_input: Option<(LiveSpatialBinding, LiveViewRequest)>,
    /// Retain located workspace bounds while waiting for a corresponding live draw.
    following_bounds: Option<Rectangle>,
    /// Match an outstanding gesture or pixel callback to its physical draw.
    at: Option<probe::ProbeReceipt>,
    /// Restart the original input stage if the addressed image changed.
    retry: Option<Stage>,
    /// Preserve the original image placement and refresh the frame baseline before testing fit.
    zoom_receipt: Option<probe::ProbeReceipt>,
    /// Require display-only zoom to preserve the original capture geometry.
    zoom_capture: Option<LiveFrameGeometry>,
}
impl State {
    /// Store replacement text and the previous formatted byte count used to select the field
    /// contents.
    fn field(&mut self, value: impl ToString, old: impl ToString) {
        self.field = Some((value.to_string(), old.to_string().len()));
    }
    /// Choose 0.37 or 0.63 so the fractional edit differs from the original value.
    fn fractional_edit(&self) -> f32 {
        if self.original_scalar == 0.37 {
            0.63
        } else {
            0.37
        }
    }
    /// Locate a target and reject geometry changed by reflow after the next presentation.
    fn input(
        &mut self,
        widgets: &mut widget_ops::RevealState,
        driver: &mut Driver,
        id: impl Into<String>,
        after: Stage,
    ) -> Task<RootMessage> {
        self.after = Some(after);
        let id = id.into();
        control(widgets, driver, id.clone())
            .then(widget_ops::after_presentation)
            .then(move |located| {
                // Reflow can clamp a scroll offset when the preceding edit
                // removes controls. Use the layout that was actually drawn.
                let id = id.clone();
                widget_ops::measure_control(id.clone().into()).map(move |bounds| {
                    super::reporting::record!(
                        "integration.live.input_location",
                        &id,
                        &format!("located={located:?}; settled={bounds:?}"),
                        [0, 0, 0, 0],
                    );
                    let mut result = located.clone();
                    if let RootMessage::Integration(crate::integration_control::Message::Scoped {
                        message,
                        ..
                    }) = &mut result
                    {
                        if let crate::integration_control::Message::Located {
                            bounds: previous,
                            ..
                        } = message.as_mut()
                        {
                            if bounds.is_none_or(|bounds| *previous != bounds.target) {
                                *previous = Rectangle::default();
                            }
                        }
                    }
                    result
                })
            })
    }
    /// Request browser evidence that the next located text is visible.
    fn text(
        &mut self,
        widgets: &mut widget_ops::RevealState,
        driver: &mut Driver,
        id: impl Into<String>,
        after: Stage,
    ) -> Task<RootMessage> {
        self.mark_text = true;
        self.input(widgets, driver, id, after)
    }
    /// Reveal the workspace and defer the selected pixel comparison until presentation.
    fn pixels(
        &mut self,
        widgets: &mut widget_ops::RevealState,
        driver: &mut Driver,
        what: Pixel,
    ) -> Task<RootMessage> {
        self.after = Some(Stage::Pixels(what));
        control(widgets, driver, crate::view::workspace::STABLE_ID)
            .then(widget_ops::after_presentation)
    }
    /// Advance held and streaming checks only when the required observations and settings agree.
    pub(super) fn advance(
        &mut self,
        widgets: &mut widget_ops::RevealState,
        driver: &mut Driver,
        stage: Stage,
        model: &ApplicationModel,
        settings: &SettingsModel,
        active: FeatureId,
        router: &crate::view::router::Router,
    ) -> Task<RootMessage> {
        use Stage::*;
        // The located callback owns this stage's continuation. Native updates
        // and redraws may arrive while its browser presentation is settling.
        if widgets.location_pending() {
            return Task::none();
        }
        // A stream can replace its slot during the asynchronous reveal. Once
        // located, wait for a matching draw event without revealing it again.
        if self.following_input.is_some()
            && self.gesture.is_some()
            && let Some(bounds) = self.following_bounds
        {
            self.located(driver, stage, crate::view::workspace::STABLE_ID, bounds);
            return Task::none();
        }
        let s = some_or_wait!(&model.live_snapshot);
        let install = some_or_wait!(&model.settings_snapshot);
        let live = &install.settingsstate.workflows.live;
        let a = model.annotation.snapshot.as_ref();
        let image = surface::drawn_live().and_then(|(_, product, img)| {
            (img.frame == product
                && img.analyzed
                && (s.hold == LiveHoldPhase::Following || s.heldframe.as_ref() == Some(&product))
                && img.view == s.view)
                .then_some(img)
        });
        let decision = image
            .as_ref()
            .zip(self.candidate.as_ref())
            .and_then(|(img, c)| {
                img.decisions.iter().find(|d| {
                    d.region == c.region
                        && d.candidate == c.candidate
                        && d.classreference == c.classreference
                })
            });
        let ready =
            !model.has_pending(ApplicationIntentEndpoint::LiveEditPolicy) && !s.assistpending;
        let layer = format!("live.assist.layer.{}", self.layer_id);
        let review = "annotation.review.assist";
        let annotation = a.filter(|a| {
            a.trainingsource.as_ref().is_some_and(|src| {
                Some(&src.frame) == self.source.as_ref() && src.hold == self.hold
            }) && !a.busy
        });
        let draft = router.live().displayed_policy(live);
        let current_layer = draft.layers.iter().find(|l| l.id.value == self.layer_id);
        let ready = ready && !router.live().edit_pending();
        self.expected = if active == FeatureId::Annotate {
            annotation.and_then(|_| crate::presentation_surface::drawn_annotation(None))
        } else {
            image.as_ref().map(|image| image.frame.clone())
        };

        let point = |dx: i32, dy: i32| {
            let x = (i64::from(s.capture.sourceextent.width / 2) - 96 + i64::from(dx)
                - i64::from(s.capture.committed.x)) as f32;
            let y = (i64::from(s.capture.sourceextent.height / 2) - 80 + i64::from(dy)
                - i64::from(s.capture.committed.y)) as f32;
            (
                x / s.capture.committed.width as f32,
                y / s.capture.committed.height as f32,
            )
        };
        let principal = point(0, 0);
        let workspace = crate::view::workspace::STABLE_ID;
        let overlays = [
            ("live.labels", live.display.labels, self.labels),
            ("live.boxes", live.display.boxes, self.boxes),
            ("live.masks", live.display.masks, self.masks),
            ("live.keypoints", live.display.skeletons, self.skeletons),
        ];
        let (id, after) = match stage {
            Reveal => return control(widgets, driver, workspace),
            Hold => ("live.sample.next".into(), Classes),
            Classes => {
                let img = some_or_wait!(&image);
                if s.hold != LiveHoldPhase::Held
                    || !s.running
                    || s.admittedmodel
                        .as_ref()
                        .is_none_or(|m| m.generation != img.modelgeneration)
                {
                    return Task::none();
                }
                let displayed = || {
                    img.decisions.iter().enumerate().filter(|(_, d)| {
                        d.display
                            && d.raw.is_finite()
                            && d.adjusted.is_finite()
                            && d.classreference >= 0
                    })
                };
                let Some((_, d)) = displayed()
                    .find(|(_, d)| d.adjusted < 1.0)
                    .or_else(|| displayed().next())
                else {
                    return driver.fail_task("Admitted real model produced no displayed proposal for threshold inspection");
                };
                self.filter_change = displayed().any(|(_, other)| {
                    other.classreference == d.classreference && other.adjusted < 1.0
                });
                let row = some_or_wait!(
                    model
                        .live_catalog_rows
                        .iter()
                        .find(|r| r.cursor.row as i32 == d.classreference && r.key.is_some())
                );
                self.candidate_index = img
                    .regioncandidatecounts
                    .iter()
                    .take(d.region as usize)
                    .sum::<u32>()
                    + d.candidate;
                self.candidate = Some(d.clone());
                self.reference = d.classreference;
                self.hold = s.heldselection;
                self.source = Some(img.captureframe.clone());
                self.class_id = format!("live.class.{}.{}", row.cursor.revision, row.cursor.row);
                self.original_samples = Some(live.samples.clone());
                self.boxes = live.display.boxes;
                self.labels = live.display.labels;
                self.masks = live.display.masks;
                self.skeletons = live.display.skeletons;
                self.neon_masks = live.display.neonmasks;
                self.mask_opacity = live.display.maskopacity;
                self.class_key = format!(
                    "live.region.class.{}.{}",
                    row.key.as_ref().unwrap().catalog,
                    row.key.as_ref().unwrap().name.value
                );
                ("live.panel.Classes".into(), Boxes)
            }
            Boxes if !live.display.boxes => ("live.boxes".into(), BeforeThreshold),
            Boxes | BeforeThreshold
                if live.display.boxes && !settings.has_local_edits() && image.is_some() =>
            {
                return self.pixels(widgets, driver, Pixel::Proposals);
            }
            OpenClass => (self.class_id.clone(), Override),
            Override => (format!("{}.override", self.class_id), Maximum),
            Neon => ("live.neon-masks".into(), NeonPixels),
            NeonPixels
                if live.display.neonmasks && !settings.has_local_edits() && image.is_some() =>
            {
                return self.pixels(widgets, driver, Pixel::Neon);
            }
            NeonOpacity => {
                self.fraction = Some(0.4);
                ("live.mask-opacity".into(), NeonOpacityPixels)
            }
            NeonOpacityPixels
                if (live.display.maskopacity - 0.4).abs() < 0.02
                    && !settings.has_local_edits()
                    && image.is_some() =>
            {
                return self.pixels(widgets, driver, Pixel::NeonOpacity);
            }
            NeonRestore => {
                self.fraction = Some(self.mask_opacity);
                ("live.mask-opacity".into(), NeonOff)
            }
            NeonOff
                if (live.display.maskopacity - self.mask_opacity).abs() < 0.02
                    && !settings.has_local_edits() =>
            {
                ("live.neon-masks".into(), NeonRestored)
            }
            NeonRestored
                if live.display.neonmasks == self.neon_masks
                    && !settings.has_local_edits()
                    && image.is_some() =>
            {
                driver.phase = phase(OpenClass);
                return Task::none();
            }
            Maximum if !live.policy.classes.is_empty() && ready => {
                self.field(1, 0);
                (format!("{}.maximum", self.class_id), MaximumSet)
            }
            MaximumSet
                if ready
                    && live
                        .policy
                        .classes
                        .first()
                        .is_some_and(|c| c.maximumdetections == 1)
                    && image.as_ref().is_some_and(|i| {
                        i.decisions
                            .iter()
                            .filter(|d| d.display && d.classreference == self.reference)
                            .count()
                            <= 1
                    }) =>
            {
                self.field(0, 1);
                (format!("{}.maximum", self.class_id), MaskFront)
            }
            MaskFront
                if ready
                    && live
                        .policy
                        .classes
                        .first()
                        .is_some_and(|c| c.maximumdetections == 0) =>
            {
                (format!("{}.front", self.class_id), MaskBack)
            }
            MaskBack if ready && live.policy.classes.first().is_some_and(|c| c.maskorder > 0) => {
                (format!("{}.back", self.class_id), MaskRestored)
            }
            MaskRestored
                if ready
                    && live
                        .policy
                        .classes
                        .first()
                        .is_some_and(|c| c.maskorder == 0) =>
            {
                self.original_scalar = live.policy.classes[0].threshold;
                self.field(self.fractional_edit(), self.original_scalar);
                (format!("{}.maximum", self.class_id), TypedThreshold)
            }
            TypedThreshold
                if ready
                    && decision.is_some_and(|d| d.threshold == self.fractional_edit())
                    && live.policy.classes.first().is_some_and(|c| {
                        c.threshold == self.fractional_edit() && c.maximumdetections == 0
                    }) =>
            {
                self.field(self.original_scalar, self.fractional_edit());
                (format!("{}.maximum", self.class_id), RestoreThreshold)
            }
            RestoreThreshold
                if ready
                    && decision.is_some_and(|d| d.threshold == self.original_scalar)
                    && live.policy.classes.first().is_some_and(|c| {
                        c.threshold == self.original_scalar && c.maximumdetections == 0
                    }) =>
            {
                driver.phase = phase(Threshold);
                return Task::none();
            }
            Threshold
                if live
                    .policy
                    .classes
                    .first()
                    .is_some_and(|c| c.maximumdetections == 0)
                    && ready =>
            {
                self.fraction = Some(1.0);
                (format!("{}.threshold", self.class_id), Reset)
            }
            Reset
                if ready
                    && decision.is_some_and(|d| {
                        d.threshold == 1.0
                            && d.display == (d.adjusted >= d.threshold)
                            && Some(d.raw) == self.candidate.as_ref().map(|c| c.raw)
                    }) =>
            {
                return self.pixels(widgets, driver, Pixel::Filtered);
            }
            ResetClick => (format!("{}.reset", self.class_id), Restored),
            Restored
                if ready
                    && live.policy.classes.is_empty()
                    && decision
                        .is_some_and(|d| d.display && d.threshold == live.display.confidence) =>
            {
                return self.pixels(widgets, driver, Pixel::Inherited);
            }
            OriginalBoxes if !self.boxes => ("live.boxes".into(), SamplePanel),
            OriginalBoxes | SamplePanel
                if live.display.boxes == self.boxes && !settings.has_local_edits() =>
            {
                ("live.panel.Samples".into(), Custom)
            }
            Custom => ("live.samples.size.Custom".into(), Width),
            Width if live.samples.size == LiveSaveSize::Custom && !settings.has_local_edits() => {
                self.field(320, live.samples.custom.width);
                (
                    constraint_workflowslivesamplescustomwidth()
                        .stable_field_id
                        .to_string(),
                    Height,
                )
            }
            Height if live.samples.custom.width == 320 && !settings.has_local_edits() => {
                self.field(256, live.samples.custom.height);
                (
                    constraint_workflowslivesamplescustomheight()
                        .stable_field_id
                        .to_string(),
                    Start,
                )
            }
            Start
                if !settings.has_local_edits()
                    && s.savegeometry.phase == LiveSaveGeometryPhase::Ready
                    && s.savegeometry.extent
                        == (VisualExtent {
                            width: 320,
                            height: 256,
                        }) =>
            {
                ("live.samples.start".into(), Keep)
            }
            Keep if s.collection.phase == LiveCollectionPhase::Collecting && image.is_some() => {
                ("live.sample.keep".into(), Stop)
            }
            Stop if s.collection.last.as_ref().is_some_and(|v| {
                v.origin == LiveSampleOrigin::Kept
                    && v.disposition == LiveSampleDisposition::Published
                    && Some(&v.frame) == self.source.as_ref()
            }) && !s.collection.segmentpath.is_empty() =>
            {
                let kept = s.collection.last.as_ref().unwrap();
                self.writer_segment = kept.segment;
                self.writer_root = kept.path.clone();
                super::reporting::record!(
                    "integration.live.segment",
                    &kept.path,
                    "kept",
                    [320u64, 256, u64::from(kept.ordinal), kept.segment],
                );
                return driver.advance_to(phase(ArmWriter));
            }
            ArmWriter => return driver.advance_to(phase(AwaitWriter(IntegrationWriterGate::Arm))),
            AwaitWriter(_) => return Task::none(),
            TriggerWriter => ("live.panel.Regions".into(), DrawAll),
            DrawAll => ("live.region.new.background".into(), WaitPending),
            WaitPending if image.is_some() => {
                let extent = &image.as_ref().unwrap().frame.extent;
                let (x, y) = (0.5 / extent.width as f32, 0.5 / extent.height as f32);
                // Draw through the first and last pixel centers: edge-touching
                // pre-clip proposals must fit this whole-crop background rule.
                self.gesture = Some([(x, y), (1.0 - x, 1.0 - y)]);
                (workspace.into(), ShowPending)
            }
            ShowPending
                if s.collection.pressure
                    && s.collection.pending > 0
                    && s.collection.outstanding.iter().any(|v| {
                        v.segment == self.writer_segment
                            && v.origin == LiveSampleOrigin::Automatic
                            && v.disposition == LiveSampleDisposition::Pending
                            && self.source.as_ref().is_some_and(|held| {
                                v.frame.session == held.session && v.frame.sequence > held.sequence
                            })
                    }) =>
            {
                ("live.panel.Samples".into(), ShowPressure)
            }
            ShowPressure if s.running && s.collection.pressure => {
                return self.text(widgets, driver, "live.samples.pending", ReleaseWriter);
            }
            ReleaseWriter if s.running && s.collection.pressure => {
                return self.text(widgets, driver, "live.samples.pressure", PressureObserved);
            }
            PressureObserved
                if s.running && s.collection.pressure && s.heldselection == self.hold =>
            {
                super::completed(
                    "live-writer-pressure",
                    [
                        s.collection.pending as f64,
                        s.collection.saved as f64,
                        self.writer_segment as f64,
                        self.hold as f64,
                    ],
                );
                return driver.advance_to(phase(AwaitWriter(IntegrationWriterGate::Release)));
            }
            FailedWriter
                if s.running
                    && s.collection.phase == LiveCollectionPhase::Failed
                    && s.collection.failed > 0
                    && s.collection.pending == 0
                    && s.collection.saved == 1
                    && s.collection.segmentpath == self.writer_root
                    && !s.collection.detail.is_empty()
                    && s.collection.outstanding.iter().any(|v| {
                        v.segment == self.writer_segment
                            && v.disposition == LiveSampleDisposition::Failed
                    }) =>
            {
                return self.text(widgets, driver, "live.samples.failure", ShowFailure);
            }
            ShowFailure if s.running && s.heldselection == self.hold => {
                super::completed(
                    "live-writer-failure",
                    [
                        s.collection.failed as f64,
                        s.collection.saved as f64,
                        self.writer_segment as f64,
                        self.hold as f64,
                    ],
                );
                return driver.advance_to(phase(FailureObserved));
            }
            FailureObserved => ("live.panel.Regions".into(), RemoveAll),
            RemoveAll => ("live.region.delete".into(), RemoveRule),
            RemoveRule if ready && live.policy.regions.is_empty() => {
                ("live.panel.Samples".into(), RestartCollection)
            }
            RestartCollection => ("live.samples.start".into(), StopCollection),
            StopCollection if s.collection.phase == LiveCollectionPhase::Collecting => {
                ("live.samples.stop".into(), OpenCandidate)
            }
            OpenCandidate if s.collection.phase == LiveCollectionPhase::Idle && image.is_some() => {
                ("live.sample.refine".into(), FindCandidate)
            }
            FindCandidate
                if active == FeatureId::Annotate
                    && annotation.is_some_and(|a| a.candidatecount > self.candidate_index) =>
            {
                let current = model
                    .annotation
                    .selected_candidate
                    .as_ref()
                    .map_or(0, |r| r.index);
                if current < self.candidate_index {
                    ("annotation.review.next".into(), FindCandidate)
                } else {
                    ("annotation.review.inspect".into(), ReadCandidate)
                }
            }
            ReadCandidate if active == FeatureId::Annotate && annotation.is_some() => {
                let f = some_or_wait!(model.annotation.candidate.as_ref().filter(|f| {
                    f.request.index == self.candidate_index
                        && self.candidate.as_ref().is_some_and(|d| {
                            d.region == f.candidate.decision.region
                                && d.candidate == f.candidate.decision.candidate
                                && d.raw == f.candidate.decision.raw
                        })
                }));
                let [Some(x), Some(y), Some(right), Some(bottom)] = f.candidate.proposalxyxy else {
                    return driver.fail_task("Selected proposal has no finite pre-clip bounds");
                };
                let [rx, ry, _, _] = f.candidate.regionxywh;
                let crop = &s.capture.committed;
                let (w, h) = (crop.width as f32, crop.height as f32);
                let (x, y, right, bottom) = (
                    x + rx as f32,
                    y + ry as f32,
                    right + rx as f32,
                    bottom + ry as f32,
                );
                if !(x >= 0.
                    && y >= 0.
                    && right <= w
                    && bottom <= h
                    && right > x + 5.
                    && bottom > y + 5.)
                {
                    return driver.fail_task(
                        "Real proposal does not fit the held crop for the containment gesture",
                    );
                }
                let first = ((x - 2.).max(0.5) / w, (y - 2.).max(0.5) / h);
                let last = (
                    (right + 2.).min(w - 0.5) / w,
                    (bottom + 2.).min(h - 0.5) / h,
                );
                self.inside = Some([first, last]);
                // The lower edge cuts the observed proposal. No clipping or threshold is involved.
                self.outside = Some([first, (last.0, (y + (bottom - y) * 0.35) / h)]);
                self.early_epoch = annotation.unwrap().reviewtarget.epoch;
                ("annotation.review.return".into(), ReturnCandidate)
            }
            ReturnCandidate if active == FeatureId::Live && image.is_some() => {
                ("live.panel.Regions".into(), Allowed)
            }
            Allowed if !live.display.boxes => ("live.boxes".into(), Allowed),
            Allowed if live.display.boxes && !settings.has_local_edits() && image.is_some() => {
                ("live.region.new.allowed".into(), AssignAllowed)
            }
            AssignAllowed => (self.class_key.clone(), DrawAllowed),
            DrawAllowed => {
                self.gesture = self.inside;
                (workspace.into(), AllowedInside)
            }
            AllowedInside
                if ready
                    && live
                        .policy
                        .regions
                        .first()
                        .is_some_and(|r| r.kind == LiveRuleKind::Allowed && r.target.is_some())
                    && decision.is_some_and(|d| d.allowed && d.display && d.training) =>
            {
                ("live.panel.Classes".into(), VisibleInside)
            }
            VisibleInside if image.is_some() => {
                return self.pixels(widgets, driver, Pixel::Contained);
            }
            InsideReturn => ("live.panel.Regions".into(), InsideDelete),
            InsideDelete => ("live.region.delete".into(), DeleteAllowed),
            DeleteAllowed if ready && live.policy.regions.is_empty() => {
                ("live.region.new.allowed".into(), OutsideAllowed)
            }
            OutsideAllowed => (self.class_key.clone(), AssignOutside),
            AssignOutside => {
                self.gesture = self.outside;
                (workspace.into(), DrawOutside)
            }
            DrawOutside
                if ready && decision.is_some_and(|d| !d.allowed && !d.display && d.training) =>
            {
                ("live.panel.Classes".into(), AllowedOutside)
            }
            AllowedOutside if ready && image.is_some() => {
                return self.pixels(widgets, driver, Pixel::Excluded);
            }
            InspectEmpty if ready && image.is_some() => {
                let img = image.as_ref().unwrap();
                let row = some_or_wait!(model.live_catalog_rows.iter().find(|r| {
                    r.key.is_some()
                        && !img
                            .decisions
                            .iter()
                            .any(|d| d.classreference == r.cursor.row as i32 && d.display)
                }));
                return self.text(
                    widgets,
                    driver,
                    format!("live.class.{}.{}", row.cursor.revision, row.cursor.row),
                    EmptyRow,
                );
            }
            EmptyRow if !self.boxes && live.display.boxes => ("live.boxes".into(), RestoreBoxes),
            EmptyRow | RestoreBoxes
                if live.display.boxes == self.boxes && !settings.has_local_edits() =>
            {
                ("live.panel.Regions".into(), EnableCutoff)
            }
            EnableCutoff if ready => ("live.region.allow-cutoff".into(), CheckCutoff),
            CheckCutoff
                if ready
                    && live.policy.regions.first().is_some_and(|r| r.allowcutoff)
                    && decision
                        .is_some_and(|d| d.allowed && d.display && d.displaybox.is_some()) =>
            {
                let area = &live.policy.regions[0].area;
                let crop = &s.capture.committed;
                let [x, y, right, bottom] = decision.unwrap().displaybox.unwrap();
                if x < (area.x - crop.x) as f32
                    || y < (area.y - crop.y) as f32
                    || right > (area.x - crop.x + area.width) as f32
                    || bottom > (area.y - crop.y + area.height) as f32
                {
                    return driver.fail_task("Cutoff detection extends beyond its allowed region");
                }
                ("live.region.allow-cutoff".into(), RestoreContainment)
            }
            RestoreContainment
                if ready
                    && live.policy.regions.first().is_some_and(|r| !r.allowcutoff)
                    && decision.is_some_and(|d| !d.allowed && !d.display) =>
            {
                driver.phase = phase(RemoveOutside);
                return Task::none();
            }
            RemoveOutside => ("live.region.delete".into(), DeleteOutside),
            DeleteOutside
                if ready
                    && live.policy.regions.is_empty()
                    && decision.is_some_and(|d| d.allowed && d.display) =>
            {
                if self.manipulated_class {
                    ("live.region.new.background".into(), Draw)
                } else {
                    ("live.region.new.allowed".into(), AssignManipulationClass)
                }
            }
            AssignManipulationClass => (self.class_key.clone(), Draw),
            Draw if image.is_some() => {
                self.gesture = Some([(0.08, 0.12), (0.23, 0.29)]);
                (
                    workspace.into(),
                    if self.manipulated_class {
                        MoveRegion
                    } else {
                        NewNested
                    },
                )
            }
            NewNested if ready && live.policy.regions.len() == 1 => {
                self.outer_region = Some(live.policy.regions[0].clone());
                ("live.region.new.allowed".into(), AssignNested)
            }
            AssignNested => (self.class_key.clone(), DrawNested),
            DrawNested => {
                self.gesture = Some([(0.12, 0.16), (0.19, 0.24)]);
                (workspace.into(), SelectOuter)
            }
            SelectOuter if ready && live.policy.regions.len() == 2 => {
                let outer = self.outer_region.as_ref().unwrap();
                self.old_crop = Some(live.policy.regions[1].area.clone());
                (format!("live.region.{}", outer.id.value), DragNested)
            }
            DragNested => {
                self.gesture = Some([(0.15, 0.20), (0.17, 0.22)]);
                (workspace.into(), MovedNested)
            }
            MovedNested
                if ready
                    && live.policy.regions.len() == 2
                    && self.old_crop.as_ref().is_some_and(|old| {
                        &live.policy.regions[1].area != old
                            || live.policy.regions.first() != self.outer_region.as_ref()
                    }) =>
            {
                let inner = &live.policy.regions[1].area;
                let old = self.old_crop.as_ref().unwrap();
                if live.policy.regions.first() != self.outer_region.as_ref()
                    || inner.x <= old.x
                    || inner.y <= old.y
                    || inner.width != old.width
                    || inner.height != old.height
                {
                    return driver.fail_task(
                        "Dragging the enclosed class rectangle must move only that rectangle",
                    );
                }
                ("live.region.delete".into(), MoveRegion)
            }
            MoveRegion if ready && live.policy.regions.len() == 1 => {
                let r = &live.policy.regions[0];
                if !self.manipulated_class
                    && (r.kind != LiveRuleKind::Allowed || r.target.is_none())
                {
                    return driver.fail_task(
                        "Class-region manipulation requires an assigned class rectangle",
                    );
                }
                self.old_crop = Some(r.area.clone());
                self.gesture = Some([(0.16, 0.20), (0.20, 0.24)]);
                (workspace.into(), ResizeRegion)
            }
            ResizeRegion
                if ready
                    && live.policy.regions.first().is_some_and(|r| {
                        self.old_crop.as_ref().is_some_and(|old| {
                            old.x < r.area.x
                                && old.y < r.area.y
                                && old.width == r.area.width
                                && old.height == r.area.height
                        })
                    }) =>
            {
                let r = &live.policy.regions[0].area;
                let b = &s.capture.committed;
                self.old_crop = Some(r.clone());
                let xy = (
                    ((r.x - b.x + r.width) as f32) / b.width as f32,
                    ((r.y - b.y + r.height) as f32) / b.height as f32,
                );
                self.gesture = Some([xy, (xy.0 + 0.04, xy.1 + 0.05)]);
                (workspace.into(), ResizeEdge)
            }
            ResizeEdge
                if ready
                    && live
                        .policy
                        .regions
                        .first()
                        .zip(self.old_crop.as_ref())
                        .is_some_and(|(r, old)| {
                            r.area.width > old.width && r.area.height > old.height
                        }) =>
            {
                let r = &live.policy.regions[0].area;
                let b = &s.capture.committed;
                let edge = (
                    ((r.x - b.x + r.width) as f32) / b.width as f32,
                    ((r.y - b.y) as f32 + 0.5 * r.height as f32) / b.height as f32,
                );
                self.old_crop = Some(r.clone());
                self.gesture = Some([edge, (edge.0 + 0.035, edge.1)]);
                (workspace.into(), DisableRegion)
            }
            DisableRegion
                if ready
                    && live
                        .policy
                        .regions
                        .first()
                        .zip(self.old_crop.as_ref())
                        .is_some_and(|(r, old)| {
                            r.area.x == old.x
                                && r.area.y == old.y
                                && r.area.height == old.height
                                && r.area.width > old.width
                        }) =>
            {
                ("live.region.enabled".into(), DeleteRegion)
            }
            DeleteRegion if ready && live.policy.regions.first().is_some_and(|r| !r.enabled) => {
                let next = if self.manipulated_class {
                    AcquireLabel
                } else {
                    self.manipulated_class = true;
                    DeleteOutside
                };
                ("live.region.delete".into(), next)
            }
            AcquireLabel if ready && live.policy.regions.is_empty() && !live.display.labels => {
                ("live.labels".into(), LabelsOff)
            }
            AcquireLabel | LabelsOff
                if ready
                    && live.policy.regions.is_empty()
                    && live.display.labels
                    && !settings.has_local_edits()
                    && image.as_ref().is_some_and(|i| !i.labels.is_empty()) =>
            {
                let img = image.as_ref().unwrap();
                let candidate = self.candidate.as_ref().unwrap();
                let ordinal =
                    some_or_wait!(img.decisions.iter().filter(|d| d.display).position(|d| {
                        d.region == candidate.region && d.candidate == candidate.candidate
                    }));
                let Some(label) = img
                    .labels
                    .get(ordinal)
                    .filter(|label| label.classreference == self.reference)
                else {
                    return driver.fail_task("Displayed proposal has no aligned caption");
                };
                self.label = Some(label.box_.clone());
                return self.pixels(widgets, driver, Pixel::CaptionGeometry);
            }
            DisableLabel => ("live.labels".into(), CaptionBase),
            CaptionBase
                if ready
                    && !live.display.labels
                    && !settings.has_local_edits()
                    && image.as_ref().is_some_and(|i| i.labels.is_empty()) =>
            {
                return self.pixels(widgets, driver, Pixel::NoCaption);
            }
            LabelOn => ("live.labels".into(), CaptionShown),
            CaptionShown
                if live.display.labels
                    && !settings.has_local_edits()
                    && image.as_ref().is_some_and(|i| !i.labels.is_empty()) =>
            {
                return self.pixels(widgets, driver, Pixel::Caption);
            }
            CrossNew => ("live.region.new.background".into(), CrossDraw),
            CrossDraw if image.is_some() => {
                self.gesture = self.cross;
                (workspace.into(), CrossClass)
            }
            CrossClass if ready && live.policy.regions.len() == 1 => {
                (self.class_key.clone(), CrossInspect)
            }
            CrossInspect
                if ready
                    && live
                        .policy
                        .regions
                        .first()
                        .is_some_and(|r| r.target.is_some()) =>
            {
                ("live.panel.Classes".into(), CrossView)
            }
            CrossView
                if ready
                    && image.as_ref().is_some_and(|i| {
                        !i.background.is_empty()
                            && decision.is_some_and(|d| {
                                d.overlap && !d.background && d.display && d.training
                            })
                    }) =>
            {
                return self.pixels(widgets, driver, Pixel::Crossed);
            }
            CrossReturn => ("live.panel.Regions".into(), CrossDelete),
            CrossDelete => ("live.region.delete".into(), RestoreLabel),
            RestoreLabel if ready && live.policy.regions.is_empty() && !self.labels => {
                ("live.labels".into(), Assist)
            }
            RestoreLabel if ready && live.policy.regions.is_empty() => {
                ("live.panel.Assist".into(), Layer)
            }
            Assist if ready && live.policy.regions.is_empty() => {
                ("live.panel.Assist".into(), Layer)
            }
            // Isolate assist preview pixels from ordinary detection overlays.
            Layer if !settings.has_local_edits() => {
                if let Some((id, _, _)) = overlays.iter().find(|(_, enabled, _)| *enabled) {
                    ((*id).into(), Layer)
                } else {
                    ("live.assist.add".into(), Pick)
                }
            }
            Pick if ready && image.is_some() => {
                let layer = some_or_wait!(draft.layers.last());
                self.layer_id = layer.id.value;
                self.field(12, u32::from(layer.recipe.maximumislands));
                (
                    format!("live.assist.layer.{}.maximum-islands.value", self.layer_id),
                    ShapeInput,
                )
            }
            ShapeInput if ready && current_layer.is_some_and(|l| l.recipe.maximumislands == 12) => {
                self.fraction = Some(0.0);
                (format!("{layer}.maximum-islands"), ShapeRestored)
            }
            ShapeRestored
                if ready && current_layer.is_some_and(|l| l.recipe.maximumislands == 1) =>
            {
                self.field(2, current_layer.unwrap().recipe.minimumsegmentwidth);
                (format!("{layer}.min-width.value"), SegmentMinimum)
            }
            SegmentMinimum
                if ready && current_layer.is_some_and(|l| l.recipe.minimumsegmentwidth == 2) =>
            {
                self.field(3, current_layer.unwrap().recipe.maximumsegmentwidth);
                (format!("{layer}.max-width.value"), SegmentWidth)
            }
            SegmentWidth
                if ready && current_layer.is_some_and(|l| l.recipe.maximumsegmentwidth == 3) =>
            {
                (format!("{layer}.width.inside"), SegmentInside)
            }
            SegmentInside
                if ready
                    && current_layer.is_some_and(|l| {
                        l.recipe.widthfrominside
                            && l.recipe.maximumsegmentwidth == 3
                            && l.recipe.minimumsegmentwidth == 2
                    }) =>
            {
                (format!("{layer}.width.outside"), SegmentOutside)
            }
            SegmentOutside if ready && current_layer.is_some_and(|l| !l.recipe.widthfrominside) => {
                self.fraction = Some(0.0);
                (format!("{layer}.max-width"), SegmentOff)
            }
            SegmentOff
                if ready && current_layer.is_some_and(|l| l.recipe.maximumsegmentwidth == 0) =>
            {
                self.fraction = Some(0.0);
                (format!("{layer}.min-width"), MinimumOff)
            }
            MinimumOff
                if ready && current_layer.is_some_and(|l| l.recipe.minimumsegmentwidth == 0) =>
            {
                (format!("{layer}.hint-fill"), HintEnabled)
            }
            HintEnabled if ready && current_layer.is_some_and(|l| l.recipe.hint.enabled) => {
                self.field(24, u32::from(current_layer.unwrap().recipe.hint.growth));
                (format!("{layer}.hint-growth.value"), HintGrowth)
            }
            HintGrowth if ready && current_layer.is_some_and(|l| l.recipe.hint.growth == 24) => {
                self.fraction = Some(0.25);
                (format!("{layer}.hint-tolerance"), HintTolerance)
            }
            HintTolerance
                if ready
                    && current_layer
                        .is_some_and(|l| (l.recipe.hint.colortolerance - 0.25).abs() < 0.02) =>
            {
                (format!("{layer}.hint-dominant"), HintComponents)
            }
            HintComponents
                if ready && current_layer.is_some_and(|l| !l.recipe.hint.dominantcomponent) =>
            {
                (format!("{layer}.hint-fill"), HintRestored)
            }
            HintRestored if ready && current_layer.is_some_and(|l| !l.recipe.hint.enabled) => {
                (format!("{layer}.pick"), PickPoint)
            }
            PickPoint if image.is_some() => {
                self.gesture = Some([principal; 2]);
                (workspace.into(), UsePick)
            }
            UsePick
                if ready
                    && s.assistresult.as_ref().is_some_and(|r| {
                        r.request.layer.value == self.layer_id
                            && r.swatch.as_ref().is_some_and(|swatch| {
                                current_layer.is_some_and(|l| {
                                    l.recipe.color.enabled && l.recipe.color.swatch == *swatch
                                })
                            })
                    }) =>
            {
                (format!("{layer}.advanced-color"), ColorDetails)
            }
            ColorDetails if ready && image.is_some() => {
                self.fraction = Some(0.12);
                (format!("{layer}.outer.minus.Hue"), OuterPlus)
            }
            OuterPlus if ready && image.is_some() => {
                self.fraction = Some(0.12);
                (format!("{layer}.outer.plus.Hue"), Connected)
            }
            Connected if ready && image.is_some() => (format!("{layer}.connected"), AddSeed),
            AddSeed if ready && image.is_some() => (format!("{layer}.seed.Add"), AddPoint),
            AddPoint if image.is_some() => {
                self.gesture = Some([principal; 2]);
                (workspace.into(), ShowLayer)
            }
            ShowLayer
                if ready
                    && s.assistresult.as_ref().is_some_and(|r| {
                        r.eligible && r.request.seed == Some(AssistSeedOperation::Add)
                    }) =>
            {
                return self.pixels(widgets, driver, Pixel::Clean);
            }
            EnableLayer if ready && image.is_some() => ("live.assist.view.Layer".into(), Amplified),
            Amplified
                if ready
                    && s.view.preview.view == LiveAssistView::Layer
                    && image.as_ref().is_some_and(|img| img.previewapplied) =>
            {
                return self.pixels(widgets, driver, Pixel::Amplify);
            }
            HideLayer if ready => (
                format!("live.assist.{}.visible", self.layer_id),
                LayerHidden,
            ),
            LayerHidden
                if ready
                    && s.view
                        .preview
                        .hidden
                        .iter()
                        .any(|id| id.value == self.layer_id)
                    && image
                        .as_ref()
                        .is_some_and(|img| img.previewapplied && img.view == s.view) =>
            {
                return self.pixels(widgets, driver, Pixel::HiddenLayer);
            }
            ShowLayerAgain if ready => {
                (format!("live.assist.{}.visible", self.layer_id), LayerShown)
            }
            LayerShown
                if ready
                    && s.view.preview.hidden.is_empty()
                    && image
                        .as_ref()
                        .is_some_and(|img| img.previewapplied && img.view == s.view) =>
            {
                return self.pixels(widgets, driver, Pixel::ShownLayer);
            }
            Pixels(p) => return self.sample(driver, p, s, model),
            WaitPixels(_) | Input => return Task::none(),
            SubtractSeed if ready && image.is_some() => {
                (format!("{layer}.seed.Subtract"), SubtractPoint)
            }
            SubtractPoint if image.is_some() => {
                self.gesture = Some([principal; 2]);
                (workspace.into(), Undo)
            }
            Undo if ready
                && s.assistresult.as_ref().is_some_and(|r| {
                    r.eligible && r.request.seed == Some(AssistSeedOperation::Subtract)
                }) =>
            {
                return self.pixels(widgets, driver, Pixel::Subtract);
            }
            UndoClick if ready && image.is_some() => (format!("{layer}.undo"), UndoPixels),
            UndoPixels
                if ready
                    && current_layer.is_some_and(|l| l.recipe.seeds.len() == 1)
                    && image.is_some() =>
            {
                return self.pixels(widgets, driver, Pixel::Undo);
            }
            RedoPixels
                if ready
                    && current_layer.is_some_and(|l| l.recipe.seeds.len() == 2)
                    && image.is_some() =>
            {
                return self.pixels(widgets, driver, Pixel::Redo);
            }
            Redo if ready && image.is_some() => (format!("{layer}.redo"), RedoPixels),
            Uniform if ready && image.is_some() => (format!("{layer}.inverted"), PositiveClasses),
            PositiveClasses if ready && decision.is_some_and(|d| self.original_confidence(d)) => {
                ("live.panel.Classes".into(), PositiveRow)
            }
            PositiveRow if decision.is_some_and(|d| self.original_confidence(d)) => {
                return self.text(widgets, driver, self.class_id.clone(), PositiveReturn);
            }
            PositiveReturn => ("live.panel.Assist".into(), NegativePolarity),
            NegativePolarity => (
                format!("live.assist.{}.mask.Subtract", self.layer_id),
                NegativeClasses,
            ),
            NegativeClasses if ready && decision.is_some_and(|d| self.original_confidence(d)) => {
                ("live.panel.Classes".into(), NegativeRow)
            }
            NegativeRow if decision.is_some_and(|d| self.original_confidence(d)) => {
                return self.text(widgets, driver, self.class_id.clone(), NegativeReturn);
            }
            NegativeReturn => ("live.panel.Assist".into(), RestoreNormal),
            RestoreNormal => (format!("{layer}.inverted"), Restore),
            Restore if ready && image.is_some() => (format!("{layer}.undo"), Suppress),
            Suppress if ready && image.is_some() => (
                format!("live.assist.{}.mask.Subtract", self.layer_id),
                Invert,
            ),
            Invert if ready && image.is_some() => {
                return self.pixels(widgets, driver, Pixel::Suppress);
            }
            InvertClick if ready => (format!("{layer}.inverted"), Amplify),
            AmplifyClick if ready => (format!("live.assist.{}.mask.Add", self.layer_id), Normal),
            Amplify if ready && image.is_some() => {
                return self.pixels(widgets, driver, Pixel::Invert);
            }
            Normal if ready && image.is_some() => (format!("{layer}.inverted"), PreviewOnly),
            PreviewOnly if ready && image.is_some() => (
                format!("live.assist.{}.mask.None", self.layer_id),
                RestorePixels,
            ),
            RestorePixels
                if ready
                    && current_layer
                        .is_some_and(|l| l.maskoperation == AssistMaskOperation::None)
                    && decision.is_some_and(|d| d.evidenceavailable && d.raw == d.adjusted) =>
            {
                (
                    format!("live.assist.{}.mask.Add", self.layer_id),
                    PreviewOff,
                )
            }
            PreviewOff
                if ready
                    && current_layer
                        .is_some_and(|l| l.maskoperation == AssistMaskOperation::Add) =>
            {
                ("live.assist.view.Off".into(), DisableLayer)
            }
            DisableLayer
                if ready && s.view.preview.view == LiveAssistView::Off && image.is_some() =>
            {
                (format!("{layer}.enabled"), EnableAgain)
            }
            EnableAgain
                if ready
                    && current_layer.is_some_and(|l| !l.enabled)
                    && decision.is_some_and(|d| {
                        d.evidenceavailable && d.evidence == 0.0 && d.adjusted == d.raw
                    }) =>
            {
                (format!("{layer}.enabled"), ApplyLive)
            }
            ApplyLive if ready && current_layer.is_some_and(|l| l.enabled) && image.is_some() => {
                ("live.assist.apply".into(), ProfileName)
            }
            ProfileName if ready && !settings.has_local_edits() => {
                self.field = Some(("Wayland Live".into(), 0));
                ("live.profile.name".into(), ProfileSave)
            }
            ProfileSave if ready => ("live.profile.save".into(), ProfileSaved),
            ProfileSaved
                if ready
                    && model.settings_snapshot.as_ref().is_some_and(|state| {
                        state
                            .liveprofiles
                            .iter()
                            .any(|profile| profile.name == "Wayland Live")
                    }) =>
            {
                driver.phase = phase(Refine);
                return Task::none();
            }
            Refine if ready && !live.policy.layers.is_empty() && image.is_some() => {
                ("live.sample.refine".into(), Inspect)
            }
            Inspect
                if active == FeatureId::Annotate
                    && annotation.is_some_and(|a| {
                        a.reviewtarget.epoch > self.early_epoch
                            && a.candidatecount > self.candidate_index
                    }) =>
            {
                let a = annotation.unwrap();
                let current = model
                    .annotation
                    .selected_candidate
                    .as_ref()
                    .map_or(0, |c| c.index);
                if current < self.candidate_index {
                    ("annotation.review.next".into(), Inspect)
                } else {
                    self.objects = a.ui.scene.objects.len();
                    ("annotation.review.inspect".into(), ReviewClass)
                }
            }
            ReviewClass if annotation.is_some_and(|a| !a.ui.scene.categories.is_empty()) => {
                ("annotation.class.0".into(), ReviewBaseline)
            }
            ReviewBaseline
                if annotation.is_some_and(|a| {
                    a.reviewtarget.category.is_some() && surface::drawn_annotation(None).is_some()
                }) =>
            {
                return self.pixels(widgets, driver, Pixel::AnnotationBase);
            }
            ReviewPick
                if annotation.is_some()
                    && model.annotation.candidate.as_ref().is_some_and(|c| {
                        c.request.index == self.candidate_index
                            && self.candidate.as_ref().is_some_and(|p| {
                                c.candidate.decision.candidate == p.candidate
                                    && c.candidate.decision.region == p.region
                                    && c.candidate.decision.raw == p.raw
                            })
                    }) =>
            {
                (format!("{review}.pick"), ReviewPickPoint)
            }
            ReviewPickPoint
                if annotation.is_some() && surface::drawn_annotation(None).is_some() =>
            {
                self.gesture = Some([principal; 2]);
                (workspace.into(), ReviewColor)
            }
            ReviewColor if annotation.is_some_and(|s| s.assist.swatch.is_some()) => {
                let assist = &annotation.unwrap().assist;
                self.original_scalar = assist.opacity;
                self.original_review_inverted = assist.inverted;
                self.field(self.fractional_edit(), self.original_scalar);
                (format!("{review}.inverted"), TypedReviewOpacity)
            }
            TypedReviewOpacity
                if annotation.is_some_and(|a| {
                    a.assist.opacity == self.fractional_edit()
                        && a.assist.inverted == self.original_review_inverted
                        && a.ui.scene.objects.len() == self.objects
                }) =>
            {
                self.field(self.original_scalar, self.fractional_edit());
                (format!("{review}.inverted"), RestoreReviewOpacity)
            }
            RestoreReviewOpacity
                if annotation.is_some_and(|a| {
                    a.assist.opacity == self.original_scalar
                        && a.assist.inverted == self.original_review_inverted
                        && a.ui.scene.objects.len() == self.objects
                }) =>
            {
                (format!("{review}.color"), ReviewDetails)
            }
            ReviewDetails if annotation.is_some_and(|s| s.assist.recipe.color.enabled) => {
                (format!("{review}.advanced-color"), ReviewOuterMinus)
            }
            ReviewOuterMinus if annotation.is_some_and(|s| s.assist.recipe.color.enabled) => {
                self.fraction = Some(0.12);
                (format!("{review}.outer.minus.Hue"), ReviewOuterPlus)
            }
            ReviewOuterPlus
                if annotation.is_some_and(|a| a.assist.recipe.color.outerminus.hue > 2.) =>
            {
                self.fraction = Some(0.12);
                (format!("{review}.outer.plus.Hue"), ReviewConnected)
            }
            ReviewConnected
                if annotation.is_some_and(|a| a.assist.recipe.color.outerplus.hue > 2.) =>
            {
                (format!("{review}.connected"), ReviewAdd)
            }
            ReviewAdd
                if annotation.is_some_and(|a| {
                    a.assist.recipe.connected && surface::drawn_annotation(None).is_some()
                }) =>
            {
                (format!("{review}.seed.Add"), ReviewPoint)
            }
            ReviewPoint if annotation.is_some() && surface::drawn_annotation(None).is_some() => {
                self.gesture = Some([principal; 2]);
                (workspace.into(), Create)
            }
            Create
                if annotation.is_some_and(|a| {
                    a.assist.preview
                        && a.assist.recipe.seeds.len() == 1
                        && surface::drawn_annotation(Some(a.reviewtarget.reciperevision)).is_some()
                }) =>
            {
                return self.pixels(widgets, driver, Pixel::Annotation);
            }
            ReviewUndo if annotation.is_some() => (format!("{review}.undo"), ReviewRestored),
            ReviewRestored
                if annotation
                    .is_some_and(|a| a.assist.recipe.seeds.is_empty() && a.assist.canredo) =>
            {
                return self.pixels(widgets, driver, Pixel::AnnotationRestored);
            }
            ReviewRedo if annotation.is_some() => (format!("{review}.redo"), ReviewAgain),
            ReviewAgain if annotation.is_some_and(|a| a.assist.recipe.seeds.len() == 1) => {
                return self.pixels(widgets, driver, Pixel::AnnotationAgain);
            }
            ApplyCreate if annotation.is_some_and(|a| a.reviewtarget.category.is_some()) => {
                ("annotation.review.apply.Create".into(), Save)
            }
            Save if annotation.is_some_and(|a| {
                a.ui.scene.objects.len() == self.objects + 1
                    && a.reviewtarget.object != 0
                    && !a.assist.preview
                    && !a.busy
            }) =>
            {
                self.save_generation = annotation.unwrap().trainingsave.generation;
                ("annotation.review.save".into(), Return)
            }
            Return
                if annotation.is_some_and(|a| {
                    a.trainingsave.generation > self.save_generation
                        && a.trainingsave.epoch == a.reviewtarget.epoch
                        && a.trainingsave.revision == a.reviewtarget.revision
                        && Some(&a.trainingsave.sample.frame) == self.source.as_ref()
                        && a.trainingsave.sample.origin == LiveSampleOrigin::Reviewed
                        && a.trainingsave.sample.disposition == LiveSampleDisposition::Published
                }) =>
            {
                let save = &annotation.unwrap().trainingsave;
                super::reporting::record!(
                    "integration.live.segment",
                    &save.sample.path,
                    "reviewed",
                    [
                        320u64,
                        256,
                        u64::from(save.sample.ordinal),
                        save.sample.segment,
                    ],
                );
                ("annotation.review.return".into(), Resume)
            }
            Resume
                if active == FeatureId::Live && s.heldselection == self.hold && image.is_some() =>
            {
                ("live.sample.resume".into(), LiveEdges)
            }
            LiveEdges if ready && s.hold == LiveHoldPhase::Following && image.is_some() => {
                (format!("{layer}.edge.Canny"), LivePreview)
            }
            LivePreview
                if ready
                    && current_layer
                        .is_some_and(|l| l.recipe.edge.algorithm == AssistEdgeAlgorithm::Canny) =>
            {
                // The camera's red selection on a dark background has less
                // luminance contrast than the default strong-edge threshold.
                self.field(0.05, current_layer.unwrap().recipe.edge.low);
                (format!("{layer}.low.value"), EdgeLow)
            }
            EdgeLow if ready && current_layer.is_some_and(|l| l.recipe.edge.low == 0.05) => {
                self.field(0.15, current_layer.unwrap().recipe.edge.high);
                (format!("{layer}.high.value"), EdgeHigh)
            }
            EdgeHigh if ready && current_layer.is_some_and(|l| l.recipe.edge.high == 0.15) => {
                self.field(3, u32::from(current_layer.unwrap().recipe.edge.gapradius));
                (format!("{layer}.edge-gap.value"), EdgeGap)
            }
            EdgeGap if ready && current_layer.is_some_and(|l| l.recipe.edge.gapradius == 3) => {
                self.fraction = Some(0.0);
                (format!("{layer}.edge-gap"), EdgeGapRestored)
            }
            EdgeGapRestored
                if ready && current_layer.is_some_and(|l| l.recipe.edge.gapradius == 0) =>
            {
                (format!("{layer}.fill-white"), WhiteFill)
            }
            WhiteFill if ready && current_layer.is_some_and(|l| l.recipe.edge.fillwhite) => {
                (format!("{layer}.fill-white"), BlackFill)
            }
            BlackFill if ready && current_layer.is_some_and(|l| !l.recipe.edge.fillwhite) => {
                ("live.assist.view.Edges".into(), LivePick)
            }
            LivePick
                if ready
                    && image.as_ref().is_some_and(|i| {
                        i.previewapplied && i.view.preview.view == LiveAssistView::Edges
                    }) =>
            {
                ("live.assist.view.EdgesBlackWhite".into(), BlackWhiteEdges)
            }
            BlackWhiteEdges
                if ready
                    && image.as_ref().is_some_and(|i| {
                        i.previewapplied && i.view.preview.view == LiveAssistView::EdgesBlackWhite
                    }) =>
            {
                return self.pixels(widgets, driver, Pixel::BlackWhiteEdges);
            }
            RestoreEdgeOverlay => ("live.assist.view.Edges".into(), LivePickReady),
            LivePickReady
                if ready
                    && image.as_ref().is_some_and(|i| {
                        i.previewapplied && i.view.preview.view == LiveAssistView::Edges
                    }) =>
            {
                (format!("{layer}.pick"), LivePickPoint)
            }
            LivePickPoint => {
                self.gesture = Some([principal; 2]);
                (workspace.into(), LivePicked)
            }
            LivePicked
                if ready
                    && s.assistresult.as_ref().is_some_and(|r| {
                        r.swatch.is_some() && s.hold == LiveHoldPhase::Following
                    }) =>
            {
                ("live.assist.view.Off".into(), LivePreviewOff)
            }
            LivePreviewOff
                if ready && s.view.preview.view == LiveAssistView::Off && image.is_some() =>
            {
                self.after = Some(ZoomLive);
                driver.phase = phase(Reveal);
                return control(widgets, driver, workspace);
            }
            ZoomLive if image.is_some() => {
                let receipt = some_or_wait!(probe::current_receipt(workspace));
                if !receipt
                    .surface
                    .frame
                    .is_some_and(|f| f.matches_content(&image.as_ref().unwrap().frame))
                {
                    return Task::none();
                }
                let point = iced::Point::new(
                    receipt.image.x + receipt.image.width * 0.4,
                    receipt.image.y + receipt.image.height * 0.4,
                );
                if !receipt.clip.contains(point) {
                    return Task::none();
                }
                self.zoom_capture = Some(image.as_ref().unwrap().capture.clone());
                self.zoom_receipt = Some(receipt);
                #[cfg(target_arch = "wasm32")]
                if crate::integration_control::wheel_js(
                    point.x.into(),
                    point.y.into(),
                    -500.0,
                    true,
                    true,
                ) != 1
                {
                    return driver.fail_task("Cannot zoom the running Live workspace");
                }
                driver.phase = phase(ZoomPersist);
                return Task::none();
            }
            ZoomPersist | ZoomFitted if image.is_some() => {
                let receipt = some_or_wait!(probe::current_receipt(workspace));
                let before = self.zoom_receipt.as_ref().unwrap();
                let image = image.as_ref().unwrap();
                let frame = some_or_wait!(
                    receipt
                        .surface
                        .frame
                        .filter(|f| f.matches_content(&image.frame))
                );
                if self.zoom_capture.as_ref() != Some(&image.capture) {
                    return driver.fail_task("Visual zoom changed Live capture geometry");
                }
                if frame.content_sequence < before.surface.frame.unwrap().content_sequence + 3 {
                    return Task::none();
                }
                let ratio = if stage == ZoomPersist { 2.0 } else { 1.0 };
                let expected = Rectangle {
                    x: before.image.x - before.image.width * 0.4 * (ratio - 1.0),
                    y: before.image.y - before.image.height * 0.4 * (ratio - 1.0),
                    width: before.image.width * ratio,
                    height: before.image.height * ratio,
                };
                if [
                    receipt.image.x - expected.x,
                    receipt.image.y - expected.y,
                    receipt.image.width - expected.width,
                    receipt.image.height - expected.height,
                ]
                .into_iter()
                .any(|v| v.abs() > 0.75)
                {
                    return Task::none();
                }
                super::reporting::record!(
                    "integration.live.zoom",
                    workspace,
                    if stage == ZoomPersist {
                        "retained"
                    } else {
                        "fitted"
                    },
                    [
                        frame.content_sequence,
                        before.surface.frame.unwrap().content_sequence,
                        0,
                        0,
                    ],
                );
                if stage == ZoomPersist {
                    driver.phase = phase(ZoomFit);
                    return Task::none();
                }
                ("live.assist.apply".into(), LiveCropPanel)
            }
            LiveCropPanel if ready => ("live.panel.Regions".into(), LiveCropBackground),
            LiveCropBackground if ready => ("live.crop.0.background".into(), LiveCropSave),
            LiveCropSave if ready && live.policy.crops.first().is_some_and(|r| r.background) => {
                ("live.crop.0.save".into(), LiveCropStart)
            }
            LiveCropStart
                if ready
                    && live
                        .policy
                        .crops
                        .first()
                        .is_some_and(|r| r.savefalsepositives) =>
            {
                ("live.samples.save_fps".into(), LiveCropCollect)
            }
            LiveCropCollect
                if ready
                    && s.collection.phase == LiveCollectionPhase::Collecting
                    && s.collection.saved > 0 =>
            {
                ("live.samples.save_fps".into(), LiveCropStop)
            }
            LiveCropStop if ready && s.collection.phase == LiveCollectionPhase::Idle => {
                ("live.crop.0.save".into(), LiveCropUnsave)
            }
            LiveCropUnsave
                if ready
                    && live
                        .policy
                        .crops
                        .first()
                        .is_some_and(|r| !r.savefalsepositives) =>
            {
                ("live.crop.0.background".into(), LiveCropReset)
            }
            LiveCropReset if ready && live.policy.crops.is_empty() => {
                ("live.region.new.background".into(), LiveRegionDraw)
            }
            LiveRegionDraw if ready && s.hold == LiveHoldPhase::Following && image.is_some() => {
                self.gesture = Some([(0.35, 0.35), (0.50, 0.50)]);
                (workspace.into(), LiveRegionSaved)
            }
            LiveRegionSaved
                if ready
                    && s.hold == LiveHoldPhase::Following
                    && live.policy.regions.first().is_some_and(|r| {
                        r.kind == LiveRuleKind::Background && r.area.width > 1 && r.area.height > 1
                    }) =>
            {
                ("live.region.delete".into(), LiveRegionRemoved)
            }
            LiveRegionRemoved if ready && live.policy.regions.is_empty() => {
                ("live.panel.Assist".into(), LiveRegionReturn)
            }
            LiveRegionReturn if ready => (
                format!("live.assist.{}.delete", self.layer_id),
                CleanupApply,
            ),
            ZoomFit => {
                let receipt = some_or_wait!(probe::current_receipt(workspace));
                self.zoom_receipt.as_mut().unwrap().surface.frame = receipt.surface.frame;
                #[cfg(target_arch = "wasm32")]
                if crate::integration_control::wheel_js(
                    receipt.bounds.center_x().into(),
                    receipt.bounds.center_y().into(),
                    10000.0,
                    true,
                    true,
                ) != 1
                {
                    return driver.fail_task("Cannot fit the running Live workspace");
                }
                driver.phase = phase(ZoomFitted);
                return Task::none();
            }
            CleanupApply if ready => ("live.assist.apply".into(), OriginalSamples),
            OriginalSamples if live.policy.layers.is_empty() && ready => {
                ("live.panel.Samples".into(), OriginalWidth)
            }
            OriginalWidth => {
                self.field(
                    self.original_samples.as_ref().unwrap().custom.width,
                    live.samples.custom.width,
                );
                (
                    constraint_workflowslivesamplescustomwidth()
                        .stable_field_id
                        .to_string(),
                    OriginalHeight,
                )
            }
            OriginalHeight
                if !settings.has_local_edits()
                    && self
                        .original_samples
                        .as_ref()
                        .is_some_and(|p| p.custom.width == live.samples.custom.width) =>
            {
                self.field(
                    self.original_samples.as_ref().unwrap().custom.height,
                    live.samples.custom.height,
                );
                (
                    constraint_workflowslivesamplescustomheight()
                        .stable_field_id
                        .to_string(),
                    OriginalMode,
                )
            }
            OriginalMode
                if !settings.has_local_edits()
                    && self
                        .original_samples
                        .as_ref()
                        .is_some_and(|p| p.custom == live.samples.custom) =>
            {
                (
                    format!(
                        "live.samples.size.{:?}",
                        self.original_samples.as_ref().unwrap().size
                    ),
                    Finish,
                )
            }
            Finish
                if !settings.has_local_edits()
                    && overlays
                        .iter()
                        .any(|(_, current, original)| current != original) =>
            {
                let (id, _, _) = overlays
                    .iter()
                    .find(|(_, current, original)| current != original)
                    .unwrap();
                ((*id).into(), Finish)
            }
            Finish
                if self.original_samples.as_ref() == Some(&live.samples)
                    && !settings.has_local_edits()
                    && live.policy.layers.is_empty()
                    && s.hold == LiveHoldPhase::Following
                    && ready =>
            {
                super::completed(
                    "live-reviewed-directory",
                    [
                        self.candidate_index as f64,
                        self.reference as f64,
                        320.,
                        256.,
                    ],
                );
                let next = match (driver.screen_scenario, driver.viewer_scenario.as_str()) {
                    (None, "keypoints") => Step::Keypoints(super::keypoints::Stage::StopLive(1)),
                    _ => Step::Screen(super::live_screen::Stage::Stop),
                };
                return driver.advance_to(Phase::Workflows(next));
            }
            _ => {
                super::reporting::emit(|sink| {
                    sink.record(
                        "integration.live.review_wait",
                        crate::view::workspace::STABLE_ID,
                        &format!(
                            "stage={stage:?}; ready={ready}; labels={}; edits={}; frame={}; held={:?}; view={}; drawn={:?}; image={:?}; class={:?}; decision={:?}",
                            live.display.labels,
                            settings.has_local_edits(),
                            image.as_ref().map_or(0, |source| source.frame.revision),
                            s.heldframe.as_ref().map(|f| f.revision),
                            s.view.revision,
                            surface::drawn_live().map(|(_, p, i)| (p.revision, i.view.revision, i.labels.len(), i.analyzed)),
                            image.as_ref().map(|i| (i.frame.revision, i.view.revision, i.labels.len())),
                            live.policy.classes.first().map(|c| (c.threshold, c.maximumdetections)),
                            decision.map(|d| d.threshold),
                        ),
                        [0, 0, 0, 0],
                    );
                    if stage == Return {
                        if let Some(a) = annotation {
                            sink.record(
                                "integration.live.review_save_wait",
                                "annotation.review.save",
                                &format!(
                                    "busy={}; target={:?}; save={:?}; destination={:?}",
                                    a.busy,
                                    a.reviewtarget,
                                    a.trainingsave,
                                    a.trainingsource
                                        .as_ref()
                                        .map(|s| (&s.destination, &s.saveerror))
                                ),
                                [self.save_generation, 0, 0, 0],
                            );
                        }
                    }
                });
                return Task::none();
            }
        };

        self.following_input = None;
        self.following_bounds = None;
        if self.gesture.is_some() && active == FeatureId::Live {
            // Revealing controls may scroll the image offscreen. Live input
            // selects an exact draw after revealing the workspace again; held
            // input must still select the originally committed held product.
            if s.hold == LiveHoldPhase::Following {
                let Some(draw) = model.live_controls() else {
                    super::reporting::record!(
                        "integration.live.input_unavailable",
                        workspace,
                        "retained controls",
                        [0, 0, 0, 0],
                    );
                    return Task::none();
                };
                let Some(image) = draw.native() else {
                    super::reporting::record!(
                        "integration.live.input_unavailable",
                        workspace,
                        "native input",
                        [0, 0, 0, 0],
                    );
                    return Task::none();
                };
                self.following_input = Some((image.capture.spatial_binding(), s.view.clone()));
                super::reporting::record!(
                    "integration.live.input_reveal",
                    workspace,
                    "following",
                    [image.frame.revision, s.view.revision, 0, 0],
                );
            } else {
                self.expected = s
                    .heldframe
                    .as_ref()
                    .filter(|frame| {
                        surface::drawn_live().is_some_and(|(_, product, source)| {
                            product == **frame && source.frame == product
                        })
                    })
                    .cloned();
                if self.expected.is_none() {
                    return Task::none();
                }
            }
        }
        self.input(widgets, driver, id, after)
    }

    /// Check that available evidence is zero and the original proposal confidence is unchanged.
    fn original_confidence(&self, d: &LiveDecision) -> bool {
        let raw = self.candidate.as_ref().unwrap().raw;
        d.raw == raw && d.evidenceavailable && d.evidence == 0.0 && d.adjusted == raw
    }
    /// Bind settled widget geometry to the next text check, numeric edit, gesture or click.
    pub(super) fn located(
        &mut self,
        driver: &mut Driver,
        stage: Stage,
        id: &str,
        bounds: Rectangle,
    ) {
        if self.following_input.is_some() && bounds.width > 0.0 && bounds.height > 0.0 {
            self.following_bounds = Some(bounds);
        }
        if self.following_input.is_some() {
            super::reporting::record!(
                "integration.live.input_draw",
                id,
                &format!(
                    "stage={stage:?}; bounds={bounds:?}; receipt={:?}; drawn={:?}; metadata={:?}; expected={:?}",
                    probe::current_receipt(id).map(|r| (r.bounds, r.surface.frame)),
                    surface::drawn_detail()
                        .map(|(s, _)| (s.frame, s.frame.map(surface::has_live_read))),
                    surface::drawn_live().map(|(_, p, i)| (
                        p.revision,
                        i.analyzed,
                        i.view.clone(),
                        i.capture.clone()
                    )),
                    self.following_input
                ),
                [0, 0, 0, 0],
            );
        }
        if bounds.width <= 0.0 || bounds.height <= 0.0 {
            return;
        }
        if id == crate::view::workspace::STABLE_ID
            && (self.gesture.is_some() || matches!(self.after, Some(Stage::Pixels(_))))
        {
            let Some(receipt) = probe::current_receipt(id) else {
                return;
            };
            // Revealing a control can move the workspace before its next draw.
            // Its previous receipt still names the same pixels but addresses
            // their old screen position. Wait for the newly located layout.
            if receipt.bounds != surface::physical_bounds(bounds, receipt.scale) {
                self.following_bounds = None;
                super::reporting::record!(
                    "integration.live.layout_wait",
                    id,
                    &format!(
                        "stage={stage:?}; located={bounds:?}; drawn={:?}; scale={}; image={:?}; clip={:?}",
                        receipt.bounds, receipt.scale, receipt.image, receipt.clip
                    ),
                    [0, 0, 0, 0],
                );
                return;
            }
        }
        if stage == Stage::Reveal {
            if let Some(after) = self.after.take() {
                driver.phase = phase(after);
            }
            return;
        }
        if let Some(Stage::Pixels(p)) = self.after {
            self.after = None;
            driver.phase = phase(Stage::Pixels(p));
            return;
        }
        let input = surface::physical_bounds(bounds, driver.input_scale);
        let receipt = probe::current_receipt(id);
        let points = if let Some(ends) = self.gesture {
            let Some(r) = &receipt else { return };
            if let Some((binding, view)) = &self.following_input {
                let Some((_, product, image)) = surface::drawn_live() else {
                    return;
                };
                if !image.analyzed
                    || image.frame != product
                    || image.capture.spatial_binding() != *binding
                    || image.view != *view
                {
                    return;
                }
                self.expected = Some(product);
            }
            if !self
                .expected
                .as_ref()
                .is_some_and(|f| r.surface.frame.is_some_and(|draw| draw.matches_content(f)))
            {
                super::reporting::record!(
                    "integration.live.gesture_wait",
                    id,
                    &format!("expected={:?}; drawn={:?}", self.expected, r.surface.frame),
                    [r.generation, 0, 0, 0],
                );
                return;
            }
            let mut points = [0.0; 4];
            for (n, (x, y)) in ends.into_iter().enumerate() {
                let mut point = iced::Point::new(
                    r.image.x + r.image.width * x,
                    r.image.y + r.image.height * y,
                );
                if !r.clip.contains(point) {
                    // The integer GPU scissor can trim part of an edge pixel.
                    // Select its visible footprint without changing the source
                    // pixel addressed by the gesture or accepting a hidden pixel.
                    let extent = &self.expected.as_ref().unwrap().extent;
                    let (w, h) = (extent.width as f32, extent.height as f32);
                    let pixel = Rectangle {
                        x: r.image.x + (x * w).floor() * r.image.width / w,
                        y: r.image.y + (y * h).floor() * r.image.height / h,
                        width: r.image.width / w,
                        height: r.image.height / h,
                    };
                    let Some(visible) = pixel
                        .intersection(&r.clip)
                        .filter(|visible| visible.width > 0.0 && visible.height > 0.0)
                    else {
                        driver.fail("Review input outside drawn image clip");
                        return;
                    };
                    point = visible.center();
                }
                points[2 * n] = point.x;
                points[2 * n + 1] = point.y;
            }
            points
        } else if let Some(fraction) = self.fraction {
            // Press inside the track and drag to its exact endpoint. A click
            // inset by one pixel rounds to 0.99 on a narrow confidence slider.
            [
                input.center_x(),
                input.center_y(),
                input.x + fraction * input.width,
                input.center_y(),
            ]
        } else {
            // Start and Stop can land within the double-click interval. Target
            // the checkbox marker so a second press cannot select its label.
            let x = if matches!(
                self.after,
                Some(Stage::LiveCropCollect | Stage::LiveCropStop)
            ) {
                input.x + input.height.min(input.width) * 0.5
            } else {
                input.center_x()
            };
            [x, input.center_y(), x, input.center_y()]
        };
        #[cfg(target_arch = "wasm32")]
        {
            use crate::integration_control::{
                Message, capture_probe_js, replace_number_js, review_input_js,
            };
            let Some(mut output) = probe::scenario_output() else {
                driver.fail("Missing review input owner");
                return;
            };
            output.probe = None;
            output.receipt = if self.gesture.is_some() {
                receipt.clone()
            } else {
                None
            };
            let callback = wasm_bindgen::closure::Closure::once_into_js(move |ok: bool| {
                output.send(Message::ReviewDelivered(stage, ok))
            });
            let submitted = if let Some((value, length)) = &self.field {
                replace_number_js(
                    points[0].into(),
                    points[1].into(),
                    value,
                    *length as u32,
                    &callback,
                    match self.after {
                        Some(Stage::TypedThreshold | Stage::RestoreThreshold) => -1,
                        Some(Stage::TypedReviewOpacity | Stage::RestoreReviewOpacity) => 1,
                        _ => 0,
                    },
                )
            } else {
                let physical = capture_probe_js(id);
                let key = if self.gesture.is_some() {
                    receipt.as_ref().unwrap().draw_key()
                } else {
                    String::new()
                };
                if self.mark_text {
                    let rect = [input.x, input.y, input.width, input.height];
                    review_input_js(&physical, "visible-text", &rect, &callback)
                } else {
                    review_input_js(&physical, &key, &points, &callback)
                }
            };
            if submitted != 1 {
                driver.fail("Could not deliver rendered review input");
                return;
            }
        }
        #[cfg(not(target_arch = "wasm32"))]
        let _ = points;
        self.mark_text = false;
        self.at = if self.gesture.is_some() {
            receipt
        } else {
            None
        };
        self.gesture = None;
        self.fraction = None;
        self.field = None;
        self.retry = Some(stage);
        driver.phase = phase(Stage::Input);
    }

    /// Resume after matching delivery, retry a changed draw and fail other input errors.
    #[cfg(any(target_arch = "wasm32", test))]
    pub(in crate::integration_control) fn delivered(
        &mut self,
        driver: &mut Driver,
        stage: Stage,
        delivered: bool,
        receipt: Option<probe::ProbeReceipt>,
    ) {
        if driver.phase != phase(Stage::Input) || self.retry != Some(stage) || self.at != receipt {
            return;
        }
        self.at = None;
        self.retry = None;
        if !delivered
            && receipt
                .as_ref()
                .is_some_and(|r| probe::current_receipt(r.control).as_ref() != Some(r))
        {
            self.after = Some(stage);
            driver.phase = phase(Stage::Reveal);
            return;
        }
        if !delivered {
            driver.fail("Rendered review input lost its draw or keyboard delivery");
            return;
        }
        driver.phase = phase(Stage::Reveal);
    }

    /// Project expected points or caption bounds onto the paired image for browser verification.
    fn sample(
        &mut self,
        driver: &mut Driver,
        which: Pixel,
        live: &LiveSnapshot,
        model: &ApplicationModel,
    ) -> Task<RootMessage> {
        let id = crate::view::workspace::STABLE_ID;
        let receipt = some_or_wait!(probe::current_receipt(id));
        let expected = some_or_wait!(&self.expected);
        if !receipt
            .surface
            .frame
            .is_some_and(|f| f.matches_content(expected))
        {
            return Task::none();
        }
        if matches!(
            which,
            Pixel::Annotation | Pixel::AnnotationRestored | Pixel::AnnotationAgain
        ) {
            let review = some_or_wait!(&model.annotation.snapshot);
            if !surface::annotation_draw_matches(expected, Some(review.reviewtarget.reciperevision))
            {
                return Task::none();
            }
        } else if matches!(
            which,
            Pixel::Amplify
                | Pixel::HiddenLayer
                | Pixel::ShownLayer
                | Pixel::Undo
                | Pixel::Redo
                | Pixel::Subtract
                | Pixel::Suppress
                | Pixel::Invert
        ) && (live.view.preview.view != LiveAssistView::Layer
            || !surface::drawn_live()
                .is_some_and(|(_, _, i)| i.view == live.view && i.previewapplied))
        {
            return Task::none();
        }
        let crop = &live.capture.committed;
        let dx = i64::from(live.capture.sourceextent.width / 2) - 96 - i64::from(crop.x);
        let dy = i64::from(live.capture.sourceextent.height / 2) - 80 - i64::from(crop.y);
        let mut points = Vec::new();
        if matches!(
            which,
            Pixel::CaptionGeometry | Pixel::NoCaption | Pixel::Caption | Pixel::Crossed
        ) {
            let Some(label) = &self.label else {
                return driver.fail_task("No paired label for the admitted proposal");
            };
            let u = label.first.x / crop.width as f32;
            let v = label.first.y / crop.height as f32;
            let px = receipt.scale / receipt.image.width;
            let py = receipt.scale / receipt.image.height;
            let left = u.max(0.0) + px;
            let top = v.max(0.0) + py;
            let right = (left + 26.0 * px).min(0.99);
            let bottom = (top + 17.0 * py).min(0.99);
            if which == Pixel::CaptionGeometry {
                self.cross = Some([(left, top), (right, bottom)]);
            }
            let x = receipt.image.x + left * receipt.image.width + 3.0 * receipt.scale;
            let y = receipt.image.y + top * receipt.image.height + 3.0 * receipt.scale;
            let area = Rectangle {
                x,
                y,
                width: 16.0 * receipt.scale,
                height: 8.0 * receipt.scale,
            };
            if !receipt.clip.contains(area.center()) {
                return driver.fail_task(&format!(
                    "Paired proposal caption lies beyond the drawn workspace: stage={which:?} label={label:?} crop={crop:?} image={:?} clip={:?} region={:?} scale={} area={area:?}",
                    receipt.image, receipt.clip, receipt.surface.content_region(), receipt.scale
                ));
            }
            points.extend([area.x, area.y, area.width, area.height]);
        } else if matches!(
            which,
            Pixel::Proposals
                | Pixel::Filtered
                | Pixel::Inherited
                | Pixel::Contained
                | Pixel::Excluded
                | Pixel::Neon
                | Pixel::NeonOpacity
                | Pixel::BlackWhiteEdges
        ) {
            let area = some_or_wait!(receipt.image.intersection(&receipt.clip));
            points.extend([
                area.x,
                area.y,
                area.width,
                area.height,
                if self.filter_change { 1.0 } else { 0.0 },
            ]);
        } else {
            for (ox, oy) in [(0, 0), (-20, 0), (0, 20), (52, 0), (20, 20)] {
                let x = receipt.image.x
                    + receipt.image.width * ((dx + ox) as f32 + 0.5) / crop.width as f32;
                let y = receipt.image.y
                    + receipt.image.height * ((dy + oy) as f32 + 0.5) / crop.height as f32;
                if !receipt.clip.contains(iced::Point::new(x, y)) {
                    return driver.fail_task("Review pattern is clipped on the drawn canvas");
                }
                points.extend([x, y]);
            }
        }
        #[cfg(target_arch = "wasm32")]
        {
            let Some(mut output) = probe::scenario_output() else {
                return driver.fail_task("Missing review pixel owner");
            };
            output.probe = None;
            output.receipt = Some(receipt.clone());
            let callback =
                crate::integration_control::pixel_checks::pixel_result_callback(move |outcome| {
                    output.send(crate::integration_control::Message::ReviewPixels(
                        which, outcome,
                    ))
                });
            crate::integration_control::review_pixels_js(
                &crate::integration_control::capture_probe_js(id),
                &receipt.draw_key(),
                &format!("{which:?}"),
                &points,
                &callback,
            );
        }
        self.at = Some(receipt);
        driver.phase = phase(Stage::WaitPixels(which));
        Task::none()
    }

    /// Require every sampled point to match and request a new reveal on draw invalidation.
    pub(in crate::integration_control) fn observed(
        &mut self,
        driver: &mut Driver,
        which: Pixel,
        outcome: ProbeOutcome,
        receipt: Option<probe::ProbeReceipt>,
    ) {
        if driver.phase != phase(Stage::WaitPixels(which))
            || self.at.is_none()
            || self.at != receipt
        {
            return;
        }
        self.at = None;
        if outcome == ProbeOutcome::Invalidated {
            self.after = Some(Stage::Pixels(which));
            driver.phase = phase(Stage::Reveal);
            return;
        }
        if !matches!(outcome,ProbeOutcome::Observed(n,m) if n>0 && n==m) {
            driver.fail(&format!(
                "Held image {which:?} pixel comparison failed: {outcome:?}"
            ));
            return;
        }
        driver.phase = phase(match which {
            Pixel::Contained => Stage::InsideReturn,
            Pixel::Excluded => Stage::InspectEmpty,
            Pixel::CaptionGeometry => Stage::DisableLabel,
            Pixel::NoCaption => Stage::LabelOn,
            Pixel::Caption => Stage::CrossNew,
            Pixel::Crossed => Stage::CrossReturn,
            Pixel::Proposals => {
                if driver.screen_scenario == Some(IntegrationScreenScenario::Masks) {
                    Stage::Neon
                } else {
                    Stage::OpenClass
                }
            }
            Pixel::Neon => Stage::NeonOpacity,
            Pixel::NeonOpacity => Stage::NeonRestore,
            Pixel::BlackWhiteEdges => Stage::RestoreEdgeOverlay,
            Pixel::Filtered => Stage::ResetClick,
            Pixel::Inherited => Stage::OriginalBoxes,
            Pixel::AnnotationBase => Stage::ReviewPick,
            Pixel::Clean => Stage::EnableLayer,
            Pixel::Amplify => Stage::HideLayer,
            Pixel::HiddenLayer => Stage::ShowLayerAgain,
            Pixel::ShownLayer => Stage::SubtractSeed,
            Pixel::Subtract => Stage::UndoClick,
            Pixel::Undo => Stage::Redo,
            Pixel::Redo => Stage::Uniform,
            Pixel::Suppress => Stage::InvertClick,
            Pixel::Invert => Stage::AmplifyClick,
            Pixel::Annotation => Stage::ReviewUndo,
            Pixel::AnnotationRestored => Stage::ReviewRedo,
            Pixel::AnnotationAgain => Stage::ApplyCreate,
        });
    }
}
