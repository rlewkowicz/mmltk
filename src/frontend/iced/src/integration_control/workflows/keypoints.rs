//! Keypoint products are driven by real pointer/key input and checked against
//! the immutable native metadata paired with completed canvas presentations.
#[cfg(target_arch = "wasm32")]
use super::Picture;
use super::{Step, completed, control};
use crate::generated::*;
use crate::integration_control::pixel_checks::ProbeOutcome;
use crate::integration_control::{Driver, Phase, probe, widget_ops};
use crate::message::Message as RootMessage;
use crate::presentation_surface::{self as surface, Surface};
use crate::view::settings::SettingsModel;
use crate::view_model::ApplicationModel;
use iced::{Rectangle, Task};

/// Sequence pose dataset, annotation, compute, live capture and catalog acceptance checks.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Stage {
    /// Navigate to training to configure compilation of the pose fixture.
    SelectPage,
    /// Expose dataset compilation controls before checking overwrite policy.
    CompileOptions,
    /// Require overwrite to start disabled and enable it through the dataset toggle.
    Overwrite,
    /// Require the overwrite edit to reach a newer settled snapshot.
    OverwriteReady,
    /// Require resolution 64 before compiling the initial pose dataset.
    Compile,
    /// Await a new completed dataset generation and reject terminal failures.
    Compiling,
    /// Open Explore to inspect the newly compiled pose data.
    ExplorePage,
    /// Request the compiled dataset when Explore accepts an open action.
    Open,
    /// Export the filtered gallery with the expected mask visibility.
    ExportSelection(
        /// Require masks for the empty export case and disable them for the populated case.
        bool,
    ),
    /// Verify export status, processed counts and destination before measuring the result.
    ExportResult(
        /// Expect an empty result with masks and a written dataset without them.
        bool,
    ),
    /// Disable masks before repeating the gallery export.
    ExportMasks,
    /// Locate the ready tile for compiled image one.
    Gallery,
    /// Require the pose schema and visible person joints before importing the image.
    Detail,
    /// Open the current viewer product as an annotation document.
    Import(
        /// Choose Explore at zero, prediction at one or a retained live case thereafter.
        u8,
    ),
    /// Require a newer document and validate its imported skeleton or expected empty scene.
    Imported(
        /// Distinguish ordinary edits, cleared upscale, filtered and zero-detection imports.
        u8,
    ),
    /// Focus the first object in the imported annotation scene.
    SelectObject(
        /// Identify the source document whose first object is being selected.
        u8,
    ),
    /// Wait for object zero to become the editor selection.
    SelectedObject(
        /// Carry the import case into joint selection.
        u8,
    ),
    /// Activate the first joint of the selected skeleton.
    SelectJoint(
        /// Identify the imported scene under joint editing.
        u8,
    ),
    /// Require the editor's selected joint to become zero.
    SelectedJoint(
        /// Remember the current source for the impending visibility edit.
        u8,
    ),
    /// Mark the selected keypoint occluded through its editor command.
    Occlude(
        /// Choose the imported skeleton whose visibility history is exercised.
        u8,
    ),
    /// Wait for the first joint's occluded visibility to reach the scene.
    Occluded(
        /// Retain the import case for the undo check.
        u8,
    ),
    /// Reverse the visibility change using the annotation history control.
    Undo(
        /// Associate undo with the original imported scene.
        u8,
    ),
    /// Compare the restored scene with the import baseline, allowing a different document revision.
    Undone(
        /// Preserve the source case through the history round trip.
        u8,
    ),
    /// Repeat the undone visibility change from history.
    Redo(
        /// Track the import whose occlusion should reappear.
        u8,
    ),
    /// Require redo to restore the first joint's occluded state.
    Redone(
        /// Continue editing the same imported skeleton after redo.
        u8,
    ),
    /// Toggle the connection between joints zero and one after recording whether it exists.
    Connect(
        /// Identify the source whose skeleton connectivity is being edited.
        u8,
    ),
    /// Require edge membership to change, counting either direction between the first two joints.
    Connected(
        /// Carry this import case into the joint movement check.
        u8,
    ),
    /// Reveal the workspace before starting a source-relative joint drag.
    Move(
        /// Identify the active imported object during pointer preparation.
        u8,
    ),
    /// Capture the original joint position once the current annotation image fits within the clip.
    MoveReady(
        /// Keep the document case fixed while waiting for a current draw.
        u8,
    ),
    /// Require changed coordinates while preserving schema, visibility and connections.
    Moved(
        /// Associate movement verification with the scene that will be saved.
        u8,
    ),
    /// Remember the previous save generation and activate annotation saving.
    Save(
        /// Identify which imported document is being persisted.
        u8,
    ),
    /// Wait for a newer successful save and an idle annotation writer.
    Saved(
        /// Keep the source case for comparing the next document epoch with this save.
        u8,
    ),
    /// Reopen saved annotation through the editor's load control.
    Reload(
        /// Identify the saved scene to compare with the next document.
        u8,
    ),
    /// Require a new epoch and UI revision with the edited scene intact.
    Reloaded(
        /// Choose the next workflow according to the restored document's origin.
        u8,
    ),
    /// Return from the Explore import to prepare keypoint training.
    TrainPage,
    /// Request preparation through the training model card.
    PrepareTrain,
    /// Wait until the selected training model is ready for use.
    TrainPrepared,
    /// Activate local training with the prepared keypoint model.
    StartTrain,
    /// Require successful training with optimizer progress and keypoint evaluation evidence.
    Training,
    /// Navigate to validation to exercise deployment and pose metrics.
    ValidatePage,
    /// Prepare validation weights after configuring the deployment graph.
    PrepareValidate,
    /// Wait for a usable validation model before launching evaluation.
    ValidatePrepared,
    /// Start explicit keypoint evaluation from the validation page.
    StartValidate,
    /// Require successful evaluation with available OKS and the selected float32 graph.
    Validating,
    /// Measure the displayed OKS average precision result.
    ValidateOks,
    /// Hide captions that could cover validation joints in small atlas cells.
    ValidateLabels(
        /// Target ground truth labels when set and detection labels otherwise.
        bool,
    ),
    /// Change prediction visibility to isolate ground truth joints or restore the display.
    ValidatePredictions(
        /// Expected visibility of predictions after the layer toggle.
        bool,
    ),
    /// Wait for native and drawable validation overlay choices to agree.
    ValidatePredictionsReady(
        /// Proceed to caption restoration when shown or joint sampling when hidden.
        bool,
    ),
    /// Probe visible ground truth joints after the first six while captions and predictions are
    /// hidden.
    ValidatePixels,
    /// Reenable both caption layers before leaving validation.
    RestoreValidateLabels(
        /// Select the ground truth captions first and prediction captions second.
        bool,
    ),
    /// Open export to verify model preparation and calibration controls.
    ExportPage,
    /// Prepare the export model through its action button.
    PrepareExport,
    /// Require prepared weights before selecting mixed deployment precision.
    ExportPrepared,
    /// Enter deployment setup, enabling it explicitly where required.
    DeploymentEnable(
        /// Distinguish prediction's enable switch from live deployment setup.
        FeatureId,
    ),
    /// Choose mixed integer and half precision to expose calibration.
    DeploymentMixed(
        /// Identify the workflow whose mixed deployment precision must expose calibration.
        FeatureId,
    ),
    /// Choose the calibration input after mixed precision is confirmed.
    DeploymentSource(
        /// Use a compiled dataset for export and normalized arrays for the other workflows.
        FeatureId,
    ),
    /// Check the compiled calibration binding and select host-to-device transfer.
    CalibrationDataset,
    /// Restore automatic transfer from host copying and verify the grid before returning to
    /// normalized arrays.
    CalibrationTransfer(
        /// Expect automatic transfer when restored and host copying before restoration.
        bool,
    ),
    /// Leave calibration mode after confirming normalized array input.
    DeploymentRestore(
        /// Determine whether to restore float32, supplied artifacts or disabled deployment.
        FeatureId,
    ),
    /// Wait for the final deployment configuration before running the workflow.
    DeploymentReady(
        /// Select validation, export, prediction or live continuation.
        FeatureId,
    ),
    /// Launch the prepared keypoint export.
    StartExport,
    /// Require successful export before switching to prediction.
    Exporting,
    /// Open prediction and exercise deployment selection.
    PredictPage,
    /// Prepare the configured prediction model after deployment changes settle.
    PreparePredict,
    /// Wait for prediction model readiness.
    PredictPrepared,
    /// Launch inference from the prediction primary action.
    StartPredict,
    /// Verify deployed precision and sample the successfully predicted skeleton.
    Predicting,
    /// Activate basic prediction upscaling with the keyboard.
    UpscalePredict,
    /// Require retained skeleton geometry and pixels on the derived prediction image.
    UpscaledPredict,
    /// Resize the browser to keep the requested live surface within fixture capacity.
    LiveResize,
    /// Require the model and canvas to settle at 1200 by 1000 CSS pixels.
    LiveResizeReady,
    /// Navigate to live capture for the next camera scenario.
    LivePage(
        /// Choose initial capture or a subsequent filtered, replaced or failed model run.
        u8,
    ),
    /// Select camera capture once and reuse the choice on later starts.
    VideoDevice(
        /// Use zero for discovery and four for the missing-model path.
        u8,
    ),
    /// Record the inventory revision before explicitly refreshing cameras.
    RefreshVideoDevices,
    /// Choose the available fixture camera from a newer completed discovery.
    SelectCamera,
    /// Require the chosen camera path in settled native settings.
    CameraSelected,
    /// Record live baselines and launch video-device capture.
    StartLive(
        /// Identify the expected camera processing and retained frame case.
        u8,
    ),
    /// Verify a centered 640-pixel square preview before inference and apply it.
    CameraCrop(
        /// Remember the run whose initial crop is being applied.
        u8,
    ),
    /// Reenter the camera crop editor during processing.
    EditCameraCrop,
    /// Replace the camera crop width with 321 pixels.
    CameraCropWidth,
    /// Wait for browser confirmation of the width edit.
    CameraCropWidthPending,
    /// Center the edited region within the original camera extent.
    CenterCameraCrop,
    /// Commit the centered rectangular camera region.
    ApplyCameraCrop,
    /// Return to the previous square region through crop history.
    UndoCameraCrop,
    /// Open the region selection menu before cancelling a draft.
    OpenCameraCropMenu,
    /// Discard the pending edit and return to processing.
    CancelCameraCrop,
    /// Require newer lifecycle evidence with no pending crop and active processing.
    CameraCropApplied(
        /// Select the camera case whose post-apply frames must advance.
        u8,
    ),
    /// Verify fresh paired camera pixels, geometry, analysis policy and timing counters.
    LiveFrame(
        /// Determine expected detections, crop edits and review handoff for the current run.
        u8,
    ),
    /// Expand timing information after live capture stops.
    InspectTiming(
        /// Retain the completed camera case while opening diagnostics.
        u8,
    ),
    /// Locate the detailed timing display in its expanded state.
    ReadTiming(
        /// Associate timing details with the recently stopped run.
        u8,
    ),
    /// Return timing information to its compact presentation.
    RestoreTiming(
        /// Identify the stopped run whose last frame should be shown.
        u8,
    ),
    /// Select the last captured product after stopping.
    ShowLastFrame(
        /// Remember the run's expected retained content.
        u8,
    ),
    /// Reveal the shared workspace before measuring retained live pixels.
    RevealLive(
        /// Carry the capture case into the workspace lookup.
        u8,
    ),
    /// Check last-frame content against the expected detection and analysis state.
    RetainedLive(
        /// Identify capture only, analysis, filtering, model replacement, failure or zero
        /// detections by indices zero through five.
        u8,
    ),
    /// Stop capture through the live primary button.
    StopLive(
        /// Identify the active camera run being terminated.
        u8,
    ),
    /// Require capture and cancellation to finish before examining retained output.
    StoppedLive(
        /// Preserve the scenario index for post-stop timing inspection.
        u8,
    ),
    /// Enable camera analysis after verifying capture-only output.
    EnableAnalysis,
    /// Wait for the live model switch to settle before restarting capture.
    AnalysisEnabled,
    /// Return to live settings to change the detection display threshold.
    ThresholdPage(
        /// Filter out detections when set or restore the zero threshold otherwise.
        bool,
    ),
    /// Replace live display confidence using browser keyboard input.
    ThresholdEdit(
        /// Type one for the filtered case and zero for restoration.
        bool,
    ),
    /// Require the requested confidence in the settled live draft.
    ThresholdReady(
        /// Run the filtered case when set and begin artifact changes after restoration.
        bool,
    ),
    /// Request the next fixture change to the selected model artifact.
    Mutate(
        /// Zero-based artifact mutation case before conversion to a fixture ordinal.
        u32,
    ),
    /// Hold the workflow until the external artifact change completes.
    AwaitMutation(
        /// Identify the pending artifact mutation for the fixture handoff.
        u32,
    ),
    /// Resume a live model scenario or request the next artifact change.
    MutationReady(
        /// Choose the continuation associated with the acknowledged mutation.
        u32,
    ),
    /// Start the camera with a deliberately unavailable model artifact.
    FailedStart,
    /// Verify and apply the initial crop while model preparation may fail independently.
    FailedCrop,
    /// Require continued raw frame delivery after the model enters its failed state.
    Failed,
    /// Return to prediction to exercise the non-keypoint preset catalog.
    ModelPage,
    /// Open the selected workflow's model preset chooser.
    OpenPresets(
        /// Choose prediction, training or live preset controls.
        FeatureId,
    ),
    /// Select the next catalog prediction preset, starting with the zero-decoder model.
    SelectPe,
    /// Confirm the chosen canonical prediction preset before configuring input.
    PeSelected,
    /// Switch prediction to a single image unless it is already selected.
    PeSource,
    /// Require single-image input in the settled prediction draft.
    PeSourceReady,
    /// Prepare the selected catalog weights for prediction.
    PreparePe,
    /// Compare the admitted model architecture against the catalog row.
    PePrepared,
    /// Remember the previous generation and image before predicting with this preset.
    StartPe,
    /// Require a newly completed prediction using the same admitted model.
    PeRunning,
    /// Sample the new catalog prediction after revealing its workspace.
    PePixels,
    /// Advance through remaining prediction presets before switching to pose training.
    NextCatalog,
    /// Navigate to training for the catalog's keypoint model.
    PosePage,
    /// Choose the canonical keypoint preset from the training model card.
    SelectPose,
    /// Confirm pose selection before compiling at its requested resolution.
    PoseSelected,
    /// Recompile the fixture for the catalog pose model.
    CompilePose,
    /// Await successful completion of the new pose dataset generation.
    PoseCompiled,
    /// Request preparation of the catalog keypoint weights.
    PreparePose,
    /// Verify the admitted training architecture before editing run limits.
    PosePrepared,
    /// Configure a one-epoch, single-item batch with frozen encoder.
    PoseSettings(
        /// Select epochs at zero, batch size at one and encoder freezing at two.
        u8,
    ),
    /// Require each pose setting to settle before configuring the next.
    PoseSettingsReady(
        /// Identify the training field whose edited value must now hold.
        u8,
    ),
    /// Record the previous training generation and start the bounded pose run.
    StartPose,
    /// Require optimizer progress, all pose losses, OKS and a checkpoint from the selected model.
    PoseTraining,
    /// Return to live view to inspect the retained analyzed capture.
    LiveDerivedPage,
    /// Display the retained frame before requesting a derived image.
    ShowForUpscale,
    /// Start basic upscaling only against the exact retained live source.
    UpscaleLive,
    /// Verify the derived scene preserves frame identity, resource and skeleton meaning.
    UpscaledLive,
    /// Clear imported live overlays to expose the underlying image.
    ClearImported,
    /// Wait for the editor scene to contain no objects.
    ClearedImported,
    /// Reveal the workspace before checking the cleared import.
    CleanImportReveal,
    /// Verify clean pixels at former joint and box locations.
    CleanImportReady,
    /// Undo scene clearing to recover the imported objects.
    RestoreImported,
    /// Require the original imported scene before beginning ordinary joint edits.
    RestoredImported,
    /// Navigate to live capture for the pretrained pose selection check.
    LivePresetPage,
    /// Choose the canonical keypoint preset for camera use.
    SelectLivePreset,
    /// Confirm the chosen pretrained weights leave camera start available.
    LivePresetSelected,
    /// Locate the control associated with the captured pixel evidence.
    Pixels(
        /// Number of invalidated attempts already retried for the current image.
        u8,
    ),
    /// Wait for the browser to compare the sampled canvas with joint expectations.
    AwaitPixels(
        /// Retain the retry count while the browser reads the current canvas.
        u8,
    ),
    /// Complete the keypoint workflow after all catalog and camera checks.
    Done,
}
/// Preserve pose, model and frame evidence across asynchronous keypoint interactions.
#[derive(Default)]
pub(in crate::integration_control) struct State {
    /// Resume this stage once the active canvas comparison succeeds.
    next_pixel: Option<Stage>,
    /// Bind pointer or pixel coordinates to the specific draw that produced them.
    receipt: Option<probe::ProbeReceipt>,
    /// Packed backing-pixel positions, expected RGB, tolerance and search radius.
    patches: Vec<f64>,
    /// Label the current content check in browser and workflow evidence.
    pixel_name: String,
    /// Rebuild expectations from this stage when the displayed image changes.
    pixel_stage: Option<Stage>,
    /// Allow at most eight fresh attempts after invalidated keypoint samples.
    pixel_attempts: u8,
    /// Require no objects in the paired prediction product when this flag is set.
    empty: bool,
    /// Distinguish analyzed predictions from capture-only pixels during browser sampling.
    pixel_analyzed: bool,
    /// Pin the exact live input verified at the retained image draw.
    retained_frame: Option<VisualFrame>,
    /// Preserve the captured resource identity across upscaling and annotation import.
    retained_document: Option<VisualDocumentFacts>,
    /// Reference scene for undo, movement and persistence comparisons.
    annotation: Option<AnnotationSceneContent>,
    /// Capture the viewer's source, crop and target at annotation handoff.
    annotation_open: Option<AnnotationOpen>,
    /// Require the input document epoch to advance on import or reload.
    annotation_epoch: u64,
    /// Editor revision recorded before reloading the saved pose.
    annotation_revision: u64,
    /// Reject a previous save result when awaiting the current operation.
    save_generation: u64,
    /// Remember whether the tested skeleton edge existed before toggling it.
    connection_before: bool,
    /// Original joint position used to initiate and confirm the drag.
    joint_before: Option<AnnotationPoint>,
    /// UI-scaled OKS result rectangle passed directly to the browser's validation raster check.
    oks_bounds: Option<Rectangle>,
    /// Require a newer live snapshot for fresh camera evidence.
    live_revision: u64,
    /// Compare completed frame counts across starts and crop changes.
    live_completed_frames: u64,
    /// Wait for crop processing to advance beyond this lifecycle revision.
    crop_lifecycle_revision: u64,
    /// Track the initial crop, width edit, undo and cancelled selection sequence.
    camera_crop_checks: u8,
    /// Require region edits to preserve the camera capture session.
    camera_crop_identity: Option<LiveGeometryIdentity>,
    /// Reject discovery snapshots predating the explicit camera refresh.
    video_devices_revision: u64,
    /// Compare the chosen fixture camera path with persisted live settings.
    video_device_path: String,
    /// Index of the catalog row currently being selected or verified.
    model_row: usize,
    /// Position in the ordered non-keypoint prediction cases.
    catalog_prediction_index: usize,
    /// Click the ready rectangle for compiled image one in the gallery.
    gallery_tile: Option<Rectangle>,
    /// Compare the replacement model's first joint with the previously analyzed output.
    analyzed_joint: Option<(f32, f32)>,
    /// Preserve the validated model selection throughout prediction or training.
    catalog_selection: Option<ModelSelection>,
    /// Generation identifying the admitted catalog configuration.
    model_generation: u64,
    /// Require the next completed computation to advance beyond the previous generation.
    operation_generation: u64,
    /// Baseline for checking that compilation produced a newer dataset.
    dataset_generation: u64,
    /// Settings revision preceding the dataset overwrite edit.
    overwrite_revision: u64,
    /// Distinguish the new catalog prediction from the last offered image.
    catalog_frame: Option<VisualFrame>,
}
/// Require an inactive compute operation with a successful terminal outcome.
fn success(value: &ComputeUiState) -> bool {
    !value.active && value.terminal.outcome == ComputeOperationOutcome::Succeeded
}
/// Match the offered frame, document epoch and scene revision to current editor state.
fn annotation_current(metadata: &AnnotationImageMetadata, snapshot: &AnnotationSnapshot) -> bool {
    crate::presentation_surface::metadata::offered::<AnnotationImageMetadata>()
        .is_some_and(|offered| offered.frame == metadata.frame)
        && metadata.diagnostics.as_ref().is_some_and(|rendered| {
            rendered.documentepoch == snapshot.inputdocumentepoch
                && rendered.scenerevision == snapshot.ui.scenerevision
        })
}
/// Advance the workflow driver to the requested keypoint interaction.
fn phase(driver: &mut Driver, stage: Stage) -> Task<RootMessage> {
    driver.advance_to(Phase::Workflows(Step::Keypoints(stage)))
}
/// Compare complete annotation scenes while ignoring document revision alone.
fn same_scene(left: &AnnotationSceneContent, right: &AnnotationSceneContent) -> bool {
    let mut expected = right.clone();
    expected.document.revision = left.document.revision;
    *left == expected
}
/// Require a schema with seventeen named joints.
fn has_pose_catalog(scene: &AnnotationSceneContent) -> bool {
    scene
        .keypointschemas
        .iter()
        .any(|schema| schema.names.len() == 17)
}
/// Require a seventeen-name schema and an object with seventeen skeleton nodes and more than eight
/// edges.
fn schema_scene(scene: &AnnotationSceneContent) -> bool {
    has_pose_catalog(scene)
        && scene
            .objects
            .iter()
            .any(|object| object.skeletonnodes.len() == 17 && object.skeletonedges.len() > 8)
}
/// Exercise the zero-decoder PE model first and every remaining non-keypoint preset once.
fn catalog_prediction_rows() -> impl Iterator<Item = usize> {
    // Preserve the existing zero-decoder PE pixel case first, then exercise
    // every other detector/segmenter. The keypoint row owns real training below.
    let first = RFDETR_PRESET_CATALOG
        .iter()
        .position(|row| row.backbone.kind == BackboneKind::PeCoreTiny && row.decoderlayercount == 0)
        .unwrap();
    std::iter::once(first).chain(RFDETR_PRESET_CATALOG.iter().enumerate().filter_map(
        move |(index, row)| (index != first && row.task != ModelTask::Keypoints).then_some(index),
    ))
}
impl State {
    /// Drive pose operations when their prerequisite settings, publications and controls agree.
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
        let settled = !settings.has_local_edits();
        let installed = model
            .settings_snapshot
            .as_ref()
            .map(|snapshot| &snapshot.settingsstate);
        let primary = |page| {
            crate::view::workflow::Composition::new(page, 0.0)
                .stable_id(crate::view::workflow::Region::PrimaryAction)
        };
        let can_prepare = |page| {
            settled
                && settings
                    .draft
                    .as_ref()
                    .is_some_and(|draft| model.model_selection_available(draft, page))
        };
        let prepared = |page| {
            settings
                .draft
                .as_ref()
                .is_some_and(|draft| model.model_selection_matches(draft, page))
        };
        let annotation = model
            .annotation
            .snapshot
            .as_ref()
            .filter(|snapshot| snapshot.ready && !snapshot.busy);
        let live = model.live_snapshot.as_ref();
        if matches!(
            stage,
            Stage::CameraCrop(_)
                | Stage::ApplyCameraCrop
                | Stage::UndoCameraCrop
                | Stage::OpenCameraCropMenu
                | Stage::CancelCameraCrop
        ) {
            self.crop_lifecycle_revision = live.map_or(0, |value| value.lifecyclerevision);
        }
        let overwrite = settled
            && settings
                .draft
                .as_ref()
                .is_some_and(|value| value.workflows.train.overwritecompileddataset)
            && model
                .settings_snapshot
                .as_ref()
                .is_some_and(|value| value.settingsstate.workflows.train.overwritecompileddataset);
        match stage {
            Stage::SelectPage | Stage::TrainPage => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Train),
            ),
            Stage::CompileOptions if active == FeatureId::Train => {
                control(widgets, driver, crate::view::train::dataset::OPTIONS_ID)
            }
            Stage::Overwrite if active == FeatureId::Train && settled => {
                let snapshot = some_or_wait!(model.settings_snapshot.as_ref());
                if snapshot
                    .settingsstate
                    .workflows
                    .train
                    .overwritecompileddataset
                {
                    return driver.fail_task("Keypoint fixture overwrite must start disabled");
                }
                self.overwrite_revision = snapshot.revision;
                control(widgets, driver, "train.dataset.overwrite.toggle")
            }
            Stage::OverwriteReady
                if overwrite
                    && crate::integration_control::settled_settings_snapshot(
                        model,
                        settings,
                        self.overwrite_revision,
                    )
                    .is_some() =>
            {
                phase(driver, Stage::Compile)
            }
            Stage::Compile | Stage::CompilePose if active == FeatureId::Train && overwrite => {
                let train = &settings.draft.as_ref().unwrap().workflows.train;
                let resolution = if stage == Stage::Compile {
                    64
                } else {
                    RFDETR_PRESET_CATALOG[self.model_row].resolution as i32
                };
                if train.request.resolution != resolution
                    || (stage == Stage::CompilePose
                        && (train.modelsource != ModelSelectionSource::Canonical
                            || train.request.presetname
                                != RFDETR_PRESET_CATALOG[self.model_row].presetname.as_ref()))
                {
                    return driver.fail_task("Keypoint Compile settings differ from the required fixture or selected catalog model");
                }
                let dataset = some_or_wait!(
                    model
                        .workflow
                        .dataset
                        .as_ref()
                        .filter(|value| !value.active)
                );
                self.dataset_generation = dataset.generation;
                control(widgets, driver, crate::view::train::COMPILE_DATASET_ID)
            }
            Stage::Compiling | Stage::PoseCompiled => {
                let dataset = some_or_wait!(model.workflow.dataset.as_ref().filter(|value| {
                    value.generation > self.dataset_generation && !value.active
                }));
                match dataset.terminal.outcome {
                    ArtifactTerminalOutcome::Succeeded if stage == Stage::Compiling => {
                        completed(
                            "keypoint-compile",
                            [
                                self.dataset_generation as f64,
                                dataset.generation as f64,
                                64.0,
                                0.0,
                            ],
                        );
                        phase(driver, Stage::ExplorePage)
                    }
                    ArtifactTerminalOutcome::Succeeded => phase(driver, Stage::PreparePose),
                    ArtifactTerminalOutcome::Failed
                    | ArtifactTerminalOutcome::Cancelled
                    | ArtifactTerminalOutcome::Refused => {
                        driver.fail(&format!(
                            "Keypoint Compile {:?}: {}",
                            dataset.terminal.outcome, dataset.terminal.detail
                        ));
                        Task::none()
                    }
                    ArtifactTerminalOutcome::Idle
                    | ArtifactTerminalOutcome::CancellationRequested => Task::none(),
                }
            }
            Stage::ExplorePage => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Explore),
            ),
            Stage::Open
                if active == FeatureId::Explore && settled && model.explore_open_available() =>
            {
                control(widgets, driver, crate::view::explore::OPEN_ID)
            }
            Stage::ExportSelection(masked) | Stage::ExportResult(masked) => {
                use crate::view::explore::{EXPORT_ID, EXPORT_STATUS_ID};
                let snapshot = some_or_wait!(model.explore.snapshot.as_ref());
                let id = if matches!(stage, Stage::ExportSelection(_)) {
                    if !model.explore_export_available() || snapshot.overlay.showmasks != masked {
                        return Task::none();
                    }
                    EXPORT_ID
                } else {
                    let result = &snapshot.datasetexport;
                    if result.status == ExploreExportStatus::Failed {
                        return driver.fail_task(&format!(
                            "Explore dataset export failed: {}",
                            result.failure
                        ));
                    }
                    let wanted = if masked {
                        ExploreExportStatus::Empty
                    } else {
                        ExploreExportStatus::Succeeded
                    };
                    if result.status != wanted {
                        return Task::none();
                    }
                    if result.total != snapshot.dataset.imagecount
                        || result.processed != result.total
                        || (masked && (result.written != 0 || !result.datasetpath.is_empty()))
                        || (!masked
                            && (result.written + 1 != result.total
                                || !result.datasetpath.ends_with("/dataset")))
                    {
                        return driver.fail_task(
                            "Explore dataset export did not settle all filtered images",
                        );
                    }
                    EXPORT_STATUS_ID
                };
                widgets.arm_revealed(driver, id)
            }
            Stage::ExportMasks => control(widgets, driver, crate::view::explore::GALLERY_MASKS_ID),
            Stage::Gallery => {
                let (_, draw) = some_or_wait!(probe::current_gallery_draw());
                let (_, tile) = some_or_wait!(draw.ready_tiles().find(|(index, _)| *index == 1));
                self.gallery_tile = Some(tile);
                control(widgets, driver, crate::view::explore::GALLERY_WORKSPACE_ID)
            }
            Stage::Detail => {
                let Some(surface::ExploreDisplay::Detail(display, detail)) =
                    surface::explore_display(requested)
                else {
                    return Task::none();
                };
                if !schema_scene(detail.scene()) {
                    return driver.fail_task("Explore lost complete class skeleton schema");
                }
                self.scene_pixels(
                    driver,
                    display,
                    detail.scene(),
                    crate::view::explore::DETAIL_WORKSPACE_ID,
                    "keypoint-explore",
                    Stage::Import(0),
                )
            }
            Stage::Import(index) => {
                if surface::viewer_annotation_request().is_none_or(|open| {
                    index >= 4 && self.retained_frame.as_ref() != Some(&open.source)
                }) {
                    return Task::none();
                }
                self.annotation_epoch = annotation.map_or(0, |value| value.inputdocumentepoch);
                control(
                    widgets,
                    driver,
                    match index {
                        0 => crate::view::explore::DETAIL_ANNOTATE_ID,
                        1 => "predict.annotate",
                        _ => "live.annotate",
                    },
                )
            }
            Stage::Imported(index)
                if active == FeatureId::Annotate
                    && settled
                    && !model.has_pending(ApplicationIntentEndpoint::AnnotationOpen) =>
            {
                let snapshot = some_or_wait!(
                    annotation.filter(|value| value.inputdocumentepoch > self.annotation_epoch)
                );
                if index >= 4 {
                    let empty = index == 5;
                    let different_source = self
                        .annotation_open
                        .as_ref()
                        .zip(self.retained_document.as_ref())
                        .is_none_or(|(open, source)| {
                            // Import binds the retained source identity to its
                            // exact sampled geometry.
                            let expected = format!(
                                "{}/crop-{}-{}-{}-{}-{}-{}-{}-{}",
                                String::from_utf8_lossy(
                                    &source.resource.storage.0[..source.resource.size as usize]
                                ),
                                open.source.extent.width,
                                open.source.extent.height,
                                open.crop.x,
                                open.crop.y,
                                open.crop.width,
                                open.crop.height,
                                open.target.width,
                                open.target.height,
                            );
                            snapshot
                                .ui
                                .scene
                                .document
                                .storage
                                .0
                                .get(..snapshot.ui.scene.document.size as usize)
                                != Some(expected.as_bytes())
                                || u32::from(snapshot.ui.scene.framewidth) != open.target.width
                                || u32::from(snapshot.ui.scene.frameheight) != open.target.height
                        });
                    if different_source
                        || !snapshot.ui.scene.objects.is_empty()
                        || (!empty && !has_pose_catalog(&snapshot.ui.scene))
                    {
                        return driver.fail_task(
                            "Live import lost the source or catalog, or included a hidden detection",
                        );
                    }
                    self.annotation_epoch = snapshot.inputdocumentepoch;
                    #[cfg(target_arch = "wasm32")]
                    crate::integration_control::completed_ids_js(
                        "integration.workflow.completed",
                        "",
                        if empty {
                            "live-empty-document"
                        } else {
                            "live-filtered-document"
                        },
                        self.retained_frame.as_ref().unwrap().revision,
                        snapshot.ui.scene.objects.len() as u64,
                        snapshot.inputdocumentepoch,
                        0,
                    );
                    return phase(
                        driver,
                        if empty {
                            Stage::ModelPage
                        } else {
                            Stage::ThresholdPage(false)
                        },
                    );
                }
                if !schema_scene(&snapshot.ui.scene) {
                    return driver
                        .fail_task("Annotation import truncated skeleton or lost catalog schema");
                }
                self.annotation_epoch = snapshot.inputdocumentepoch;
                self.annotation = Some(snapshot.ui.scene.clone());
                phase(
                    driver,
                    if index == 3 {
                        Stage::ClearImported
                    } else {
                        Stage::SelectObject(index)
                    },
                )
            }
            Stage::SelectObject(_) => control(widgets, driver, "annotation.object.0"),
            Stage::SelectedObject(index)
                if annotation.is_some_and(|value| value.ui.editor.selectedobject == Some(0)) =>
            {
                phase(driver, Stage::SelectJoint(index))
            }
            Stage::SelectJoint(_) => control(widgets, driver, "annotation.joint.0"),
            Stage::SelectedJoint(index)
                if annotation
                    .is_some_and(|value| value.ui.editor.selectedskeletonjoint == Some(0)) =>
            {
                phase(driver, Stage::Occlude(index))
            }
            Stage::Occlude(_) => control(widgets, driver, "annotation.command.SkeletonOccluded"),
            Stage::Occluded(index)
                if annotation.is_some_and(|value| {
                    value.ui.scene.objects[0].skeletonnodes[0].visibility
                        == KeypointVisibility::Occluded
                }) =>
            {
                phase(driver, Stage::Undo(index))
            }
            Stage::Undo(_) => control(widgets, driver, "annotation.undo"),
            Stage::Undone(index)
                if annotation.is_some_and(|value| {
                    self.annotation
                        .as_ref()
                        .is_some_and(|before| same_scene(&value.ui.scene, before))
                }) =>
            {
                phase(driver, Stage::Redo(index))
            }
            Stage::Redo(_) => control(widgets, driver, "annotation.redo"),
            Stage::Redone(index)
                if annotation.is_some_and(|value| {
                    value.ui.scene.objects[0].skeletonnodes[0].visibility
                        == KeypointVisibility::Occluded
                }) =>
            {
                phase(driver, Stage::Connect(index))
            }
            Stage::Connect(_) => {
                let snapshot = some_or_wait!(annotation);
                self.connection_before =
                    snapshot.ui.scene.objects[0]
                        .skeletonedges
                        .iter()
                        .any(|edge| {
                            (edge.source == 0 && edge.target == 1)
                                || (edge.source == 1 && edge.target == 0)
                        });
                control(widgets, driver, "annotation.connection.0.1")
            }
            Stage::Connected(index)
                if annotation.is_some_and(|snapshot| {
                    snapshot.ui.scene.objects[0]
                        .skeletonedges
                        .iter()
                        .any(|edge| {
                            (edge.source == 0 && edge.target == 1)
                                || (edge.source == 1 && edge.target == 0)
                        })
                        != self.connection_before
                }) =>
            {
                phase(driver, Stage::Move(index))
            }
            Stage::Move(_) => control(widgets, driver, crate::view::workspace::STABLE_ID),
            Stage::MoveReady(_) => {
                let snapshot = some_or_wait!(annotation);
                let (display, content) =
                    some_or_wait!(requested.and_then(surface::drawable_annotation));
                if !annotation_current(&content.metadata, snapshot) {
                    return Task::none();
                }
                let receipt = some_or_wait!(probe::current_receipt(crate::view::workspace::STABLE_ID)
                    .filter(|receipt| {
                        receipt.surface.frame == display.frame
                            // GPU scissor bounds round fractional image edges.
                            && widget_ops::contains_rectangle(receipt.clip.expand(0.5), receipt.image)
                    }));
                self.receipt = Some(receipt);
                self.joint_before =
                    Some(snapshot.ui.scene.objects[0].skeletonnodes[0].point.clone());
                self.annotation = Some(snapshot.ui.scene.clone());
                control(widgets, driver, crate::view::workspace::STABLE_ID)
            }
            Stage::Moved(index)
                if annotation.is_some_and(|snapshot| {
                    snapshot.ui.scene.objects[0].skeletonnodes[0].point
                        != *self.joint_before.as_ref().unwrap()
                }) =>
            {
                let current = &annotation.unwrap().ui.scene;
                let before = self.annotation.as_ref().unwrap();
                if current.keypointschemas != before.keypointschemas
                    || current.objects[0].skeletonedges != before.objects[0].skeletonedges
                    || current.objects[0]
                        .skeletonnodes
                        .iter()
                        .zip(&before.objects[0].skeletonnodes)
                        .any(|(a, b)| a.key != b.key || a.visibility != b.visibility)
                {
                    return driver
                        .fail_task("Joint move changed schema, visibility or connections");
                }
                phase(driver, Stage::Save(index))
            }
            Stage::Save(_) if settled && model.annotation_save_available() => {
                self.save_generation = annotation.map_or(0, |value| value.ui.savegeneration);
                control(widgets, driver, primary(FeatureId::Annotate))
            }
            Stage::Saved(index)
                if annotation.is_some_and(|value| {
                    value.ui.savestatus == AnnotationSaveStatus::Saved
                        && value.ui.savegeneration > self.save_generation
                }) && !model.annotation.save_active() =>
            {
                self.annotation = annotation.map(|value| value.ui.scene.clone());
                self.annotation_revision = annotation.unwrap().uirevision;
                phase(driver, Stage::Reload(index))
            }
            Stage::Reload(_) if settled && model.annotation_save_available() => {
                control(widgets, driver, "annotation.load")
            }
            Stage::Reloaded(index)
                if annotation.is_some_and(|value| {
                    value.inputdocumentepoch > self.annotation_epoch
                        && value.uirevision > self.annotation_revision
                }) =>
            {
                if !annotation
                    .zip(self.annotation.as_ref())
                    .is_some_and(|(value, before)| same_scene(&value.ui.scene, before))
                {
                    return driver.fail_task("Saved skeleton reload changed schema, node identity, connections or visibility");
                }
                completed(
                    match index {
                        0 => "keypoint-explore-edit-save",
                        1 => "keypoint-predict-edit-save",
                        2 => "keypoint-live-edit-save",
                        _ => "keypoint-live-upscale-edit-save",
                    },
                    [
                        self.annotation_epoch as f64,
                        annotation.unwrap().inputdocumentepoch as f64,
                        17.0,
                        0.0,
                    ],
                );
                phase(
                    driver,
                    match index {
                        0 => Stage::TrainPage,
                        1 => Stage::LiveResize,
                        2 => Stage::LiveDerivedPage,
                        _ => Stage::ThresholdPage(true),
                    },
                )
            }
            Stage::PrepareTrain if active == FeatureId::Train && can_prepare(FeatureId::Train) => {
                control(widgets, driver, "train.model.action")
            }
            Stage::TrainPrepared if prepared(FeatureId::Train) => phase(driver, Stage::StartTrain),
            Stage::StartTrain => control(widgets, driver, primary(FeatureId::Train)),
            Stage::Training
                if model
                    .workflow
                    .training
                    .as_ref()
                    .is_some_and(|value| success(&value.local)) =>
            {
                let Some(record) = model
                    .workflow
                    .training
                    .as_ref()
                    .and_then(|value| value.metrics.as_ref())
                else {
                    return driver.fail_task("Keypoint training has no metrics");
                };
                let progress = &record.progress;
                if progress.globaloptimizerstep == 0
                    || !progress
                        .val
                        .as_ref()
                        .and_then(|value| value.keypoint.as_ref())
                        .is_some_and(|value| value.available)
                    || [
                        progress.scalars.keypointl1,
                        progress.scalars.keypointfindable,
                        progress.scalars.keypointvisible,
                        progress.scalars.keypointnll,
                    ]
                    .iter()
                    .any(Option::is_none)
                {
                    return driver.fail_task("Bounded Keypoint training lost task losses or OKS");
                }
                completed(
                    "keypoint-train-oks",
                    [
                        record.sequence as f64,
                        progress.globaloptimizerstep as f64,
                        progress.val.as_ref().unwrap().keypoint.as_ref().unwrap().ap,
                        1.0,
                    ],
                );
                phase(driver, Stage::ValidatePage)
            }
            Stage::ValidatePage => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Validate),
            ),
            Stage::PrepareValidate
                if active == FeatureId::Validate && can_prepare(FeatureId::Validate) =>
            {
                control(widgets, driver, "validate.model.action")
            }
            Stage::ValidatePrepared if prepared(FeatureId::Validate) => {
                phase(driver, Stage::StartValidate)
            }
            Stage::StartValidate => control(widgets, driver, primary(FeatureId::Validate)),
            Stage::Validating
                if model
                    .workflow
                    .validation
                    .as_ref()
                    .is_some_and(|value| success(&value.operation)) =>
            {
                let metrics = some_or_wait!(
                    model
                        .workflow
                        .validation
                        .as_ref()
                        .and_then(|value| value.metrics.as_ref())
                );
                if !metrics
                    .keypoint
                    .as_ref()
                    .is_some_and(|value| value.available)
                {
                    return driver.fail_task("Validation lost OKS");
                }
                if model
                    .workflow
                    .validation
                    .as_ref()
                    .and_then(|v| v.deployment.as_ref())
                    .is_none_or(|d| d.precision != DeploymentPrecision::Float32)
                {
                    return driver
                        .fail_task("Explicit validation did not install the selected FP32 graph");
                }
                completed(
                    "keypoint-validate-oks",
                    [metrics.keypoint.as_ref().unwrap().ap, 0.0, 0.0, 0.0],
                );
                phase(driver, Stage::ValidateOks)
            }
            Stage::ValidateOks => control(widgets, driver, "validate.results.oks.ap"),
            Stage::ValidateLabels(ground_truth) | Stage::RestoreValidateLabels(ground_truth) => {
                control(
                    widgets,
                    driver,
                    if ground_truth {
                        "validate.gt.labels"
                    } else {
                        "validate.pred.labels"
                    },
                )
            }
            Stage::ValidatePredictions(_) if model.validation_navigation_available() => {
                control(widgets, driver, "validate.pred.layer")
            }
            Stage::ValidatePredictionsReady(shown)
                if model.workflow.validation.as_ref().is_some_and(|snapshot| {
                    snapshot.overlays.predictionlayer == shown
                        && snapshot.overlayselection.value == snapshot.overlays
                        && requested
                            .and_then(surface::drawable_validation)
                            .is_some_and(|(_, content)| {
                                content.metadata.overlays == snapshot.overlays
                            })
                }) =>
            {
                phase(
                    driver,
                    if shown {
                        Stage::RestoreValidateLabels(true)
                    } else {
                        Stage::ValidatePixels
                    },
                )
            }
            Stage::ValidatePixels => self.validation_pixels(driver, requested),
            Stage::ExportPage => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Export),
            ),
            Stage::PrepareExport
                if active == FeatureId::Export && can_prepare(FeatureId::Export) =>
            {
                control(widgets, driver, "export.model.action")
            }
            Stage::ExportPrepared if prepared(FeatureId::Export) => {
                phase(driver, Stage::DeploymentMixed(FeatureId::Export))
            }
            Stage::DeploymentEnable(feature) if active == feature && settled => {
                if feature == FeatureId::Live {
                    phase(driver, Stage::DeploymentMixed(feature))
                } else {
                    control(widgets, driver, "deployment.enabled")
                }
            }
            Stage::DeploymentMixed(feature) if active == feature && settled => {
                let state = some_or_wait!(installed);
                if feature != FeatureId::Live
                    && deployment_enabled_binding(feature, state)
                        .is_some_and(|binding| !binding.deployment.value)
                {
                    return Task::none();
                }
                control(widgets, driver, "deployment.precision.MixedInt8Float16")
            }
            Stage::DeploymentSource(feature) if settled => {
                let state = some_or_wait!(installed);
                let build = deployment_build_binding(feature, state).unwrap();
                if build.precision.value != DeploymentPrecision::MixedInt8Float16
                    || !build.calibration.value
                {
                    return Task::none();
                }
                if build.maximumbatchsize.value != 0 {
                    return driver.fail_task("Mixed deployment did not set the fixed profile");
                }
                if feature == FeatureId::Export {
                    control(widgets, driver, "deployment.source.CompiledDataset")
                } else {
                    control(widgets, driver, "deployment.source.NormalizedArray")
                }
            }
            Stage::CalibrationDataset if settled => {
                let state = some_or_wait!(installed);
                let calibration = calibration_binding(FeatureId::Export, state).unwrap();
                if calibration.source.value != CalibrationSource::CompiledDataset {
                    return Task::none();
                }
                super::transfer_control(
                    widgets,
                    driver,
                    &calibration.sourcetransfer,
                    true,
                    Some(SourceTransfer::H2d),
                )
            }
            Stage::CalibrationTransfer(restored) if settled => {
                let state = some_or_wait!(installed);
                let choice = calibration_binding(FeatureId::Export, state)
                    .unwrap()
                    .sourcetransfer;
                let expected = if restored {
                    SourceTransfer::Auto
                } else {
                    SourceTransfer::H2d
                };
                if choice.value != expected {
                    return Task::none();
                }
                super::transfer_control(
                    widgets,
                    driver,
                    &choice,
                    true,
                    (!restored).then_some(SourceTransfer::Auto),
                )
            }
            Stage::DeploymentRestore(feature) if settled => {
                let state = some_or_wait!(installed);
                if calibration_binding(feature, state).unwrap().source.value
                    != CalibrationSource::NormalizedArray
                {
                    return Task::none();
                }
                let id = if feature == FeatureId::Live {
                    "deployment.supplied"
                } else if matches!(feature, FeatureId::Validate | FeatureId::Export) {
                    "deployment.precision.Float32"
                } else {
                    "deployment.enabled"
                };
                control(widgets, driver, id)
            }
            Stage::DeploymentReady(feature) if settled => {
                let state = some_or_wait!(installed);
                if matches!(feature, FeatureId::Validate | FeatureId::Export) {
                    let build = deployment_build_binding(feature, state).unwrap();
                    if build.precision.value != DeploymentPrecision::Float32
                        || build.calibration.value
                    {
                        return Task::none();
                    }
                } else if deployment_enabled_binding(feature, state)
                    .unwrap()
                    .deployment
                    .value
                {
                    return Task::none();
                }
                phase(
                    driver,
                    match feature {
                        FeatureId::Validate => Stage::PrepareValidate,
                        FeatureId::Export => Stage::StartExport,
                        FeatureId::Predict => Stage::PreparePredict,
                        FeatureId::Live => Stage::VideoDevice(0),
                        _ => unreachable!(),
                    },
                )
            }
            Stage::StartExport => control(widgets, driver, primary(FeatureId::Export)),
            Stage::Exporting if model.workflow.export.as_ref().is_some_and(success) => {
                completed("keypoint-export", [1.0, 0.0, 0.0, 0.0]);
                phase(driver, Stage::PredictPage)
            }
            Stage::PredictPage => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Predict),
            ),
            Stage::PreparePredict
                if active == FeatureId::Predict && can_prepare(FeatureId::Predict) =>
            {
                control(widgets, driver, "predict.model.action")
            }
            Stage::PredictPrepared if prepared(FeatureId::Predict) => {
                phase(driver, Stage::StartPredict)
            }
            Stage::StartPredict => control(widgets, driver, primary(FeatureId::Predict)),
            Stage::Predicting
                if model
                    .predict_snapshot
                    .as_ref()
                    .is_some_and(|value| success(&value.operation)) =>
            {
                if model
                    .predict_snapshot
                    .as_ref()
                    .and_then(|v| v.deployment.as_ref())
                    .is_none_or(|d| d.precision != DeploymentPrecision::Float32)
                {
                    return driver
                        .fail_task("Prediction did not retain the exported ONNX precision");
                }
                self.object_pixels(
                    driver,
                    requested,
                    "keypoint-predict",
                    false,
                    Stage::UpscalePredict,
                )
            }
            Stage::UpscalePredict => control(
                widgets,
                driver,
                crate::view::image_viewer::PREDICT_UPSCALE.basic,
            ),
            Stage::UpscaledPredict
                if model
                    .upscale_snapshot
                    .as_ref()
                    .is_some_and(|value| value.ready && !value.busy) =>
            {
                let (_, content) = some_or_wait!(requested.and_then(surface::drawable_prediction));
                if content.frame().source.kind != PresentationSourceKind::Upscale {
                    return Task::none();
                }
                let derived =
                    some_or_wait!(requested.and_then(|surface| surface.frame).and_then(
                        surface::metadata::paired::<crate::generated::UpscaleImageMetadata>
                    ));
                if !schema_scene(&derived.scene) || derived.input != *content.input_frame() {
                    return driver.fail_task("Upscale lost paired skeleton source geometry");
                }
                self.object_pixels(
                    driver,
                    requested,
                    "keypoint-predict-upscale",
                    false,
                    Stage::Import(1),
                )
            }
            Stage::LiveResize => {
                driver.phase = Phase::Workflows(Step::Keypoints(Stage::LiveResizeReady));
                // Live currently requests the canvas extent. Keep this fixture
                // within its native capture envelope before starting a run.
                #[cfg(target_arch = "wasm32")]
                if !crate::integration_control::canvas_size_js(1200.0, 1000.0) {
                    driver.fail("Cannot resize the Live acceptance canvas");
                }
                Task::none()
            }
            Stage::LiveResizeReady => {
                if model.window_width != 1200 || model.window_height != 1000 {
                    return Task::none();
                }
                #[cfg(target_arch = "wasm32")]
                if !crate::integration_control::canvas_size_settled_js(1200.0, 1000.0) {
                    return Task::none();
                }
                phase(driver, Stage::LivePage(0))
            }
            Stage::LivePage(_) => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Live),
            ),
            Stage::VideoDevice(0) if active == FeatureId::Live => {
                control(widgets, driver, crate::view::live::VIDEO_DEVICE_ID)
            }
            Stage::VideoDevice(index) if active == FeatureId::Live && settled => {
                // The chosen source survives navigation and Stop. Re-selecting it
                // would start another discovery while Start is being located.
                phase(
                    driver,
                    if index == 4 {
                        Stage::FailedStart
                    } else {
                        Stage::StartLive(index)
                    },
                )
            }
            Stage::RefreshVideoDevices
                if !model.has_pending(
                    crate::generated::ApplicationIntentEndpoint::LiveRefreshVideoDevices,
                ) && model
                    .live_video_devices
                    .as_ref()
                    .is_some_and(|state| !state.refreshing) =>
            {
                self.video_devices_revision = model
                    .live_video_devices
                    .as_ref()
                    .map_or(0, |state| state.revision);
                control(widgets, driver, "live.video.refresh")
            }
            Stage::SelectCamera
                if !model.has_pending(
                    crate::generated::ApplicationIntentEndpoint::LiveRefreshVideoDevices,
                ) =>
            {
                let device = some_or_wait!(
                    model
                        .live_video_devices
                        .as_ref()
                        .filter(|state| {
                            !state.refreshing && state.revision > self.video_devices_revision
                        })
                        .and_then(|state| {
                            state.inventory.devices.iter().find(|device| {
                                device.name == "Live fixture camera"
                                    && device.availability
                                        == crate::generated::VideoDeviceAvailability::Available
                            })
                        })
                );
                self.video_device_path = device.path.clone();
                control(
                    widgets,
                    driver,
                    crate::view::live::video_devices::device_id(&device.path),
                )
            }
            Stage::CameraSelected
                if settled
                    && model.settings_snapshot.as_ref().is_some_and(|snapshot| {
                        snapshot.settingsstate.workflows.live.videodevicepath
                            == self.video_device_path
                    }) =>
            {
                phase(driver, Stage::StartLive(0))
            }
            Stage::StartLive(_)
                if active == FeatureId::Live
                    && model.live_start_available(crate::generated::LiveSource::VideoDevice) =>
            {
                self.live_revision = live.map_or(0, |value| value.revision);
                self.live_completed_frames = live.map_or(0, |value| value.completedframes);
                self.camera_crop_checks = 0;
                control(widgets, driver, primary(FeatureId::Live))
            }
            Stage::CameraCrop(_) | Stage::FailedCrop if model.live_preview_matches() => {
                let snapshot = live.unwrap();
                let capture = &snapshot.capture;
                if capture.source != LiveSource::VideoDevice
                    || capture.sourceextent
                        != (VisualExtent {
                            width: 1920,
                            height: 1080,
                        })
                    || capture.committed
                        != (VisualRegion {
                            x: 640,
                            y: 220,
                            width: 640,
                            height: 640,
                        })
                    || snapshot.performance.inferencesamples != 0
                {
                    return driver.fail_task(&format!(
                        "Camera Start did not open the centered 640×640 preview before inference: source={:?}, extent={:?}, committed={:?}, regions={:?}, inference_samples={}",
                        capture.source, capture.sourceextent, capture.committed,
                        capture.regions, snapshot.performance.inferencesamples
                    ));
                }
                self.camera_crop_identity = Some(capture.identity.clone());
                control(widgets, driver, "live.crop.apply")
            }
            Stage::EditCameraCrop if model.live_crop_available(LiveCaptureMode::Processing) => {
                control(widgets, driver, "live.crop.begin")
            }
            Stage::CameraCropWidth if model.live_preview_matches() => {
                control(widgets, driver, "live.crop.width")
            }
            Stage::CenterCameraCrop => control(widgets, driver, "live.crop.center"),
            Stage::ApplyCameraCrop => control(widgets, driver, "live.crop.apply"),
            Stage::UndoCameraCrop if model.live_undo_available() => {
                control(widgets, driver, "live.crop.undo")
            }
            Stage::OpenCameraCropMenu if model.live_preview_matches() => {
                control(widgets, driver, "live.crop.select")
            }
            Stage::CancelCameraCrop if model.live_preview_matches() => {
                control(widgets, driver, "live.crop.cancel")
            }
            Stage::CameraCropApplied(index) => {
                let snapshot = some_or_wait!(live.filter(|value| {
                    value.lifecyclerevision > self.crop_lifecycle_revision
                        && !value.croppending
                        && value.capture.mode == LiveCaptureMode::Processing
                }));
                self.live_revision = snapshot.revision;
                self.live_completed_frames = snapshot.completedframes;
                phase(driver, Stage::LiveFrame(index))
            }
            Stage::LiveFrame(index) => {
                let snapshot = some_or_wait!(live.filter(|value| {
                    value.running
                        && value.revision > self.live_revision
                        && value.completedframes > self.live_completed_frames
                }));
                let (_, content) = some_or_wait!(requested.and_then(surface::drawable_prediction));
                let offered = some_or_wait!(surface::metadata::offered::<
                    crate::generated::LiveImageMetadata,
                >());
                if content.frame() != &offered.frame {
                    return Task::none();
                }
                if model.live_picker_workspace() {
                    return Task::none();
                }
                let expected = if index == 0 && self.camera_crop_checks == 1 {
                    VisualRegion {
                        x: 799,
                        y: 220,
                        width: 321,
                        height: 640,
                    }
                } else {
                    VisualRegion {
                        x: 640,
                        y: 220,
                        width: 640,
                        height: 640,
                    }
                };
                if Some(&snapshot.capture.identity) != self.camera_crop_identity.as_ref()
                    || snapshot.capture.committed != expected
                {
                    return driver.fail_task(
                        "Camera crop edit changed the session or published the wrong region",
                    );
                }
                if offered.capture.identity != snapshot.capture.identity
                    || offered.capture.sampled != snapshot.capture.committed
                {
                    return Task::none();
                }
                if offered.frame.extent.width != expected.width
                    || offered.frame.extent.height != expected.height
                {
                    return driver
                        .fail_task("Camera crop image extent differs from its paired region");
                }
                if index != 0 && content.analyzed() == Some(false) {
                    return Task::none();
                }
                if index == 1
                    && snapshot
                        .admittedmodel
                        .as_ref()
                        .and_then(|ready| ready.deployment.as_ref())
                        .is_none_or(|artifact| artifact.precision != DeploymentPrecision::Float32)
                {
                    return driver.fail_task(
                        "Live did not retain the exported ONNX precision on its active provider",
                    );
                }
                if content.analyzed() != Some(index != 0)
                    || (matches!(index, 2 | 5) && !content.objects().is_empty())
                    || (index == 1
                        && !content
                            .objects()
                            .iter()
                            .any(|object| object.skeleton.joints.len() == 17))
                {
                    return driver
                        .fail_task("Production Live metadata disagrees with admitted analysis");
                }
                let joint = content
                    .objects()
                    .iter()
                    .find_map(|object| object.skeleton.joints.first())
                    .map(|joint| (joint.point.x, joint.point.y));
                if index == 1 {
                    self.analyzed_joint = joint;
                }
                if index == 3 && (joint.is_none() || joint == self.analyzed_joint) {
                    return driver.fail_task("New Live run reused prior model outputs");
                }
                let timing = &snapshot.performance;
                if snapshot.capture.pixelformat != "BGR3" {
                    return driver
                        .fail_task("Live camera must report its negotiated BGR capture format");
                }
                if timing.capturesamples < 2
                    || (index != 0 && (timing.inferencesamples < 2 || timing.producersamples < 2))
                {
                    return Task::none();
                }
                if timing.windowsize != 15
                    || timing.capturesamples > timing.windowsize
                    || timing.inferencesamples > timing.windowsize
                    || timing.producersamples > timing.windowsize
                    || (index == 0 && (timing.producersamples != 0 || timing.producerfps != 0.0))
                    || timing.capturems <= 0.0
                    || timing.capturefps <= 0.0
                    || timing.uploadsamples == 0
                    || timing.uploadms <= 0.0
                    || (index != 0
                        && (timing.totalsamples == 0
                            || timing.totalms < timing.inferencems
                            || timing.detectionfps <= 0.0
                            || !timing.producerfps.is_finite()
                            || timing.producerfps <= 0.0
                            || !timing.producerms.is_finite()
                            || timing.producerms <= 0.0))
                {
                    return driver.fail_task(
                        "Live TTD does not describe completed capture and model frames",
                    );
                }
                if index == 0 {
                    let next = match self.camera_crop_checks {
                        0 => Some(Stage::EditCameraCrop),
                        1 => Some(Stage::UndoCameraCrop),
                        2 => Some(Stage::EditCameraCrop),
                        _ => None,
                    };
                    if let Some(next) = next {
                        self.camera_crop_checks += 1;
                        return phase(driver, next);
                    }
                }
                completed(
                    "live-ttd",
                    [
                        timing.capturems,
                        timing.inferencems,
                        timing.totalms,
                        (timing.capturedropped + timing.ingressdropped + timing.modeldropped)
                            as f64,
                    ],
                );
                if index == 1 {
                    return driver.advance_to(super::live_review::start());
                }
                phase(driver, Stage::StopLive(index))
            }
            Stage::InspectTiming(_) | Stage::RestoreTiming(_) => {
                control(widgets, driver, "live.ttd.compact")
            }
            Stage::ReadTiming(_) => control(widgets, driver, "live.ttd.details"),
            Stage::ShowLastFrame(_) | Stage::ShowForUpscale
                if active == FeatureId::Live && model.live_controls().is_some() =>
            {
                control(widgets, driver, "live.last-frame.show")
            }
            Stage::RevealLive(_) => control(widgets, driver, crate::view::workspace::STABLE_ID),
            Stage::StopLive(_) => control(widgets, driver, primary(FeatureId::Live)),
            Stage::StoppedLive(index)
                if live.is_some_and(|value| !value.running && !value.cancellationrequested) =>
            {
                phase(driver, Stage::InspectTiming(index))
            }
            Stage::RetainedLive(index) => self.object_pixels(
                driver,
                requested,
                match index {
                    0 => "live-capture-only",
                    1 => "live-production-analysis",
                    2 => "live-filtered-detections",
                    5 => "live-zero-detections",
                    4 => "live-failure-raw",
                    _ => "live-new-model-restart",
                },
                index != 1 && index != 3,
                match index {
                    0 => Stage::EnableAnalysis,
                    1 => Stage::Import(2),
                    2 => Stage::Import(4),
                    3 => Stage::Mutate(3),
                    5 => Stage::Import(5),
                    4 => Stage::Mutate(1),
                    _ => Stage::ModelPage,
                },
            ),
            Stage::EnableAnalysis => control(widgets, driver, "live.analysis.enabled"),
            Stage::AnalysisEnabled
                if settled
                    && settings
                        .draft
                        .as_ref()
                        .is_some_and(|value| value.workflows.live.enablemodel) =>
            {
                phase(driver, Stage::StartLive(1))
            }
            Stage::ThresholdPage(_) => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Live),
            ),
            Stage::ThresholdEdit(_) if active == FeatureId::Live => control(
                widgets,
                driver,
                constraint_workflowslivedisplayconfidence()
                    .stable_field_id
                    .to_string(),
            ),
            Stage::ThresholdReady(zero)
                if settled
                    && settings.draft.as_ref().is_some_and(|value| {
                        value.workflows.live.display.confidence == if zero { 1.0 } else { 0.0 }
                    }) =>
            {
                phase(
                    driver,
                    if zero {
                        Stage::LivePage(2)
                    } else {
                        Stage::Mutate(0)
                    },
                )
            }
            Stage::Mutate(index) => phase(driver, Stage::AwaitMutation(index)),
            Stage::MutationReady(0) => phase(driver, Stage::LivePage(4)),
            Stage::MutationReady(1) => phase(driver, Stage::Mutate(2)),
            Stage::MutationReady(2) => phase(driver, Stage::LivePage(3)),
            Stage::MutationReady(3) => phase(driver, Stage::Mutate(4)),
            Stage::MutationReady(4) => phase(driver, Stage::LivePage(5)),
            Stage::FailedStart
                if active == FeatureId::Live
                    && settled
                    && model.live_start_available(crate::generated::LiveSource::VideoDevice) =>
            {
                self.live_revision = live.map_or(0, |value| value.revision);
                self.live_completed_frames = live.map_or(0, |value| value.completedframes);
                control(widgets, driver, primary(FeatureId::Live))
            }
            Stage::Failed
                if live.is_some_and(|value| {
                    value.running
                        && value.modelphase == LiveModelPhase::Failed
                        && value.completedframes > self.live_completed_frames
                }) && requested
                    .and_then(surface::drawable_prediction)
                    .is_some_and(|(_, content)| {
                        content.analyzed() == Some(false)
                            && surface::metadata::offered::<crate::generated::LiveImageMetadata>()
                                .is_some_and(|image| content.frame() == &image.frame)
                    }) =>
            {
                completed(
                    "live-model-failed",
                    [
                        self.live_revision as f64,
                        live.unwrap().revision as f64,
                        0.0,
                        0.0,
                    ],
                );
                phase(driver, Stage::StopLive(4))
            }
            Stage::LiveDerivedPage => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Live),
            ),
            Stage::UpscaleLive
                if active == FeatureId::Live
                    && model.upscale_start_available()
                    && model.viewer_base_source().as_ref().map(|(frame, _)| frame)
                        == self.retained_frame.as_ref() =>
            {
                control(
                    widgets,
                    driver,
                    crate::view::image_viewer::LIVE_UPSCALE.basic,
                )
            }
            Stage::UpscaledLive
                if model
                    .upscale_snapshot
                    .as_ref()
                    .is_some_and(|value| value.ready && !value.busy) =>
            {
                let (_, content) = some_or_wait!(requested.and_then(surface::drawable_prediction));
                let derived =
                    some_or_wait!(requested.and_then(|surface| surface.frame).and_then(
                        surface::metadata::paired::<crate::generated::UpscaleImageMetadata>
                    ));
                if content.frame().source.kind != PresentationSourceKind::Upscale {
                    return Task::none();
                }
                if self.retained_frame.as_ref() != Some(&derived.input)
                    || derived.input != *content.input_frame()
                    || !schema_scene(&derived.scene)
                    || self.retained_document.as_ref().is_none_or(|source| {
                        derived.scene.document.storage != source.resource.storage
                            || derived.scene.document.size != source.resource.size
                    })
                {
                    return driver.fail_task(
                        "Live Upscale lost exact retained frame, source resource or joint meaning",
                    );
                }
                self.object_pixels(driver, requested, "live-upscale", false, Stage::Import(3))
            }
            Stage::ClearImported => control(widgets, driver, "annotation.scene.clear"),
            Stage::ClearedImported
                if annotation.is_some_and(|value| value.ui.scene.objects.is_empty()) =>
            {
                phase(driver, Stage::CleanImportReveal)
            }
            Stage::CleanImportReveal => control(widgets, driver, crate::view::workspace::STABLE_ID),
            Stage::CleanImportReady
                if annotation.is_some_and(|value| value.ui.scene.objects.is_empty()) =>
            {
                self.clean_import_pixels(driver, requested, annotation.unwrap())
            }
            Stage::RestoreImported => control(widgets, driver, "annotation.undo"),
            Stage::RestoredImported
                if annotation
                    .zip(self.annotation.as_ref())
                    .is_some_and(|(current, before)| same_scene(&current.ui.scene, before)) =>
            {
                phase(driver, Stage::SelectObject(3))
            }
            Stage::ModelPage => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Predict),
            ),
            Stage::PosePage => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Train),
            ),
            Stage::OpenPresets(feature) if active == feature && settled => control(
                widgets,
                driver,
                crate::view::workflow::model_card::chooser_id(feature),
            ),
            Stage::SelectPe | Stage::SelectPose
                if active
                    == if stage == Stage::SelectPe {
                        FeatureId::Predict
                    } else {
                        FeatureId::Train
                    }
                    && settled
                    && model.settings_edit_available() =>
            {
                if RFDETR_PRESET_CATALOG.len() != 16 {
                    return driver.fail_task("Model selector omitted a canonical model");
                }
                self.model_row = if stage == Stage::SelectPe {
                    catalog_prediction_rows()
                        .nth(self.catalog_prediction_index)
                        .unwrap()
                } else {
                    RFDETR_PRESET_CATALOG
                        .iter()
                        .position(|preset| preset.task == ModelTask::Keypoints)
                        .unwrap()
                };
                control(
                    widgets,
                    driver,
                    crate::view::workflow::model_card::preset_id(
                        active,
                        &RFDETR_PRESET_CATALOG[self.model_row],
                    ),
                )
            }
            Stage::PeSelected | Stage::PoseSelected
                if settled
                    && settings.draft.as_ref().is_some_and(|value| {
                        let (name, source) = if stage == Stage::PeSelected {
                            (
                                &value.workflows.predict.request.presetname,
                                value.workflows.predict.modelsource,
                            )
                        } else {
                            (
                                &value.workflows.train.request.presetname,
                                value.workflows.train.modelsource,
                            )
                        };
                        name == RFDETR_PRESET_CATALOG[self.model_row].presetname.as_ref()
                            && source == ModelSelectionSource::Canonical
                    }) =>
            {
                if stage == Stage::PoseSelected {
                    let request = &settings.draft.as_ref().unwrap().workflows.train.request;
                    let defaults = &RFDETR_PRESET_CATALOG[self.model_row].trainingdefaults;
                    if request.recipe.optimizer != defaults.recipe.optimizer
                        || request.recipe.lr != defaults.recipe.lr
                        || request.recipe.lrencoder != defaults.recipe.lrencoder
                        || request.recipe.weightdecay != defaults.recipe.weightdecay
                        || request.epochs != defaults.epochs
                        || request.batchsize != defaults.batchsize
                        || request.gradaccumsteps != defaults.gradaccumsteps
                        || request.valbatchsize != defaults.valbatchsize
                        || request.useema != defaults.useema
                    {
                        return driver.fail_task("Rendered catalog selection did not install the model training defaults");
                    }
                }
                completed(
                    if stage != Stage::PeSelected {
                        "model-keypoint-selection"
                    } else if self.catalog_prediction_index == 0 {
                        "model-pe-selection"
                    } else {
                        "model-catalog-selection"
                    },
                    [
                        self.model_row as f64,
                        RFDETR_PRESET_CATALOG.len() as f64,
                        0.0,
                        0.0,
                    ],
                );
                phase(
                    driver,
                    if stage == Stage::PeSelected {
                        Stage::PeSource
                    } else {
                        Stage::CompilePose
                    },
                )
            }
            Stage::PeSource => {
                if settled
                    && settings.draft.as_ref().is_some_and(|value| {
                        value.workflows.predict.source.kind == SourceKind::SingleImage
                    })
                {
                    phase(driver, Stage::PreparePe)
                } else {
                    control(widgets, driver, "predict.source.image")
                }
            }
            Stage::PeSourceReady
                if settled
                    && settings.draft.as_ref().is_some_and(|value| {
                        value.workflows.predict.source.kind == SourceKind::SingleImage
                    }) =>
            {
                phase(driver, Stage::PreparePe)
            }
            Stage::PreparePe if can_prepare(FeatureId::Predict) => {
                control(widgets, driver, "predict.model.action")
            }
            Stage::PePrepared if prepared(FeatureId::Predict) => {
                if !self.capture_catalog_selection(driver, model, FeatureId::Predict) {
                    return Task::none();
                }
                phase(driver, Stage::StartPe)
            }
            Stage::StartPe => {
                self.operation_generation = model
                    .predict_snapshot
                    .as_ref()
                    .map_or(0, |value| value.operation.generationfrontier);
                self.catalog_frame =
                    surface::metadata::offered::<crate::generated::PredictImageMetadata>()
                        .map(|image| image.frame.clone());
                control(widgets, driver, primary(FeatureId::Predict))
            }
            Stage::PeRunning
                if model.predict_snapshot.as_ref().is_some_and(|value| {
                    success(&value.operation)
                        && value.operation.generationfrontier > self.operation_generation
                }) =>
            {
                let value = model.predict_snapshot.as_ref().unwrap();
                let offered = some_or_wait!(surface::metadata::offered::<
                    crate::generated::PredictImageMetadata,
                >());
                if !self.catalog_selection_current(model)
                    || value.execution.operationgeneration != value.operation.generationfrontier
                    || value.execution.admittedcapacity == 0
                    || offered.frame.extent.width == 0
                {
                    return driver.fail_task(&format!(
                        "Catalog completion does not match its admission: selection_current={}, operation={}, execution={}, capacity={}, frame={:?}",
                        self.catalog_selection_current(model),
                        value.operation.generationfrontier,
                        value.execution.operationgeneration,
                        value.execution.admittedcapacity,
                        offered.frame,
                    ));
                }
                // Operation completion and the FD image channel progress
                // independently. Retain the previous product until the new
                // image arrives; the existing phase deadline bounds this wait.
                if self.catalog_frame.as_ref() == Some(&offered.frame) {
                    return Task::none();
                }
                control(widgets, driver, crate::view::workspace::STABLE_ID)
            }
            Stage::PePixels => {
                let (display, content) =
                    some_or_wait!(requested.and_then(surface::drawable_prediction));
                if surface::metadata::offered::<crate::generated::PredictImageMetadata>()
                    .is_none_or(|image| image.frame != *content.frame())
                {
                    return Task::none();
                }
                if probe::current_receipt("workflow.visual.workspace")
                    .is_none_or(|value| value.surface.frame != display.frame)
                {
                    return Task::none();
                }
                let value = model.predict_snapshot.as_ref().unwrap();
                if self.pixel_attempts == 0 {
                    self.report_catalog("completed", value.operation.generationfrontier);
                    completed(
                        if self.catalog_prediction_index == 0 {
                            "catalog-pe-predict"
                        } else {
                            "catalog-predict"
                        },
                        [
                            self.model_generation as f64,
                            value.operation.generationfrontier as f64,
                            value.execution.admittedcapacity as f64,
                            self.model_row as f64,
                        ],
                    );
                }
                if self.catalog_prediction_index != 0 {
                    return phase(driver, Stage::NextCatalog);
                }
                self.patches.clear();
                self.begin_pixels(
                    driver,
                    display,
                    "workflow.visual.workspace",
                    "catalog-pe-image",
                    false,
                    Stage::NextCatalog,
                )
            }
            Stage::NextCatalog => {
                self.catalog_prediction_index += 1;
                phase(
                    driver,
                    if catalog_prediction_rows()
                        .nth(self.catalog_prediction_index)
                        .is_some()
                    {
                        Stage::OpenPresets(FeatureId::Predict)
                    } else {
                        Stage::PosePage
                    },
                )
            }
            Stage::PreparePose if can_prepare(FeatureId::Train) => {
                control(widgets, driver, "train.model.action")
            }
            Stage::PosePrepared if prepared(FeatureId::Train) => {
                if !self.capture_catalog_selection(driver, model, FeatureId::Train) {
                    return Task::none();
                }
                phase(driver, Stage::PoseSettings(0))
            }
            Stage::PoseSettings(index) | Stage::PoseSettingsReady(index) => {
                if !settled {
                    return Task::none();
                }
                let request = &settings.draft.as_ref().unwrap().workflows.train.request;
                let (ready, field) = match index {
                    0 => (
                        request.epochs == 1,
                        constraint_workflowstrainrequestepochs().stable_field_id,
                    ),
                    1 => (
                        request.batchsize == 1,
                        constraint_workflowstrainrequestbatchsize().stable_field_id,
                    ),
                    2 => (
                        request.freezeencoder,
                        constraint_workflowstrainrequestfreezeencoder().stable_field_id,
                    ),
                    _ => {
                        return driver.fail_task("Unknown catalog training fixture setting");
                    }
                };
                if ready {
                    phase(
                        driver,
                        if index == 2 {
                            Stage::StartPose
                        } else {
                            Stage::PoseSettings(index + 1)
                        },
                    )
                } else if matches!(stage, Stage::PoseSettings(_)) {
                    control(widgets, driver, field.to_string())
                } else {
                    Task::none()
                }
            }
            Stage::StartPose => {
                self.operation_generation = model
                    .workflow
                    .training
                    .as_ref()
                    .map_or(0, |value| value.local.generationfrontier);
                control(widgets, driver, primary(FeatureId::Train))
            }
            Stage::PoseTraining
                if model.workflow.training.as_ref().is_some_and(|value| {
                    success(&value.local)
                        && value.local.generationfrontier > self.operation_generation
                }) =>
            {
                let value = model.workflow.training.as_ref().unwrap();
                let Some(record) = value.metrics.as_ref() else {
                    return driver.fail_task("Catalog Keypoint run has no native metrics");
                };
                let progress = &record.progress;
                let oks = progress
                    .val
                    .as_ref()
                    .and_then(|value| value.keypoint.as_ref())
                    .filter(|value| value.available);
                if !self.catalog_selection_current(model)
                    || progress.globaloptimizerstep == 0
                    || progress.totalepochs != 1
                    || oks.is_none()
                    || [
                        progress.scalars.keypointl1,
                        progress.scalars.keypointfindable,
                        progress.scalars.keypointvisible,
                        progress.scalars.keypointnll,
                    ]
                    .iter()
                    .any(Option::is_none)
                    || progress.checkpointpath.is_empty()
                    || value.local.output.directory.is_empty()
                {
                    return driver.fail_task("Actual catalog Keypoint training lost admitted model, bounded work, task losses, OKS or checkpoint");
                }
                self.report_catalog("completed", value.local.generationfrontier);
                crate::integration_control::reporting::emit(|sink| {
                    for (event, path) in [
                        (
                            "integration.keypoint.training-artifact",
                            &progress.checkpointpath,
                        ),
                        (
                            "integration.keypoint.training-output",
                            &value.local.output.directory,
                        ),
                    ] {
                        sink.record(
                            event,
                            path,
                            &record.runid,
                            [
                                self.model_generation as f64,
                                value.local.generationfrontier as f64,
                                progress.globaloptimizerstep as f64,
                                oks.unwrap().ap,
                            ],
                        );
                    }
                });
                completed(
                    "catalog-keypoint-train-oks",
                    [
                        self.model_generation as f64,
                        value.local.generationfrontier as f64,
                        progress.globaloptimizerstep as f64,
                        oks.unwrap().ap,
                    ],
                );
                phase(driver, Stage::LivePresetPage)
            }
            Stage::LivePresetPage => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Live),
            ),
            Stage::SelectLivePreset
                if active == FeatureId::Live && settled && model.settings_edit_available() =>
            {
                self.model_row = RFDETR_PRESET_CATALOG
                    .iter()
                    .position(|preset| preset.task == ModelTask::Keypoints)
                    .unwrap();
                control(
                    widgets,
                    driver,
                    crate::view::workflow::model_card::preset_id(
                        active,
                        &RFDETR_PRESET_CATALOG[self.model_row],
                    ),
                )
            }
            Stage::LivePresetSelected
                if settled
                    && settings.draft.as_ref().is_some_and(|value| {
                        value.workflows.live.modelsource == ModelSelectionSource::Canonical
                            && value.workflows.live.request.presetname
                                == RFDETR_PRESET_CATALOG[self.model_row].presetname.as_ref()
                    }) =>
            {
                if !model.live_start_available(crate::generated::LiveSource::VideoDevice) {
                    return driver
                        .fail_task("Selecting pretrained Live weights blocked camera capture");
                }
                completed(
                    "live-preset-selected",
                    [self.model_row as f64, 0.0, 0.0, 0.0],
                );
                phase(driver, Stage::Done)
            }
            Stage::Pixels(_) => {
                let receipt = some_or_wait!(&self.receipt);
                control(widgets, driver, receipt.control)
            }
            Stage::Done => driver.advance_to(Phase::Complete),
            _ => Task::none(),
        }
    }
    /// Check accepted canonical weights against the selected architecture and retain their
    /// generation.
    fn capture_catalog_selection(
        &mut self,
        driver: &mut Driver,
        model: &ApplicationModel,
        workflow: FeatureId,
    ) -> bool {
        let Some(admitted) = model.model_snapshot.as_ref().filter(|value| {
            !value.active && value.terminal.outcome == ModelSelectionOutcome::Accepted
        }) else {
            return false;
        };
        let selection = &admitted.selection;
        let row = &RFDETR_PRESET_CATALOG[self.model_row];
        let Some(config) = selection.trainingconfig.as_ref() else {
            driver.fail("Prepared catalog model has no admitted native configuration");
            return false;
        };
        if selection.key.workflow != workflow
            || selection.key.source != ModelSelectionSource::Canonical
            || selection.key.input != ModelArtifactInputKind::Weights
            || selection.key.preset != row.presetname.as_ref()
            || config.presetname != row.presetname.as_ref()
            || selection.key.resolution != row.resolution
            || config.resolution != row.resolution as i32
            || selection.task != row.task
            || config.task != row.task
            || config.backbone != row.backbone
            || config.projector != row.projector
            || config.keypointhead != row.keypointhead
            || config.declayers != row.decoderlayercount as i32
            || config.hiddendim != row.hiddendimension as i32
            || config.groupdetr != row.groupcount as i32
        {
            driver.fail("Prepared model configuration differs from selected catalog architecture");
            return false;
        }
        self.catalog_selection = Some(selection.clone());
        self.model_generation = admitted.generation;
        self.report_catalog("prepared", 0);
        true
    }
    /// Require both admitted selection and generation to remain unchanged.
    fn catalog_selection_current(&self, model: &ApplicationModel) -> bool {
        model.model_snapshot.as_ref().is_some_and(|value| {
            value.generation == self.model_generation
                && self.catalog_selection.as_ref() == Some(&value.selection)
        })
    }
    /// Record preset identity, resolution, catalog index and model and operation generations.
    fn report_catalog(&self, stage: &str, operation: u64) {
        let row = &RFDETR_PRESET_CATALOG[self.model_row];
        crate::integration_control::reporting::record!(
            "integration.keypoint.catalog",
            row.presetname.as_ref(),
            stage,
            [
                self.model_generation as f64,
                operation as f64,
                row.resolution as f64,
                self.model_row as f64,
            ],
        );
    }
    /// Check the cleared import's background at formerly annotated joints and a box edge.
    fn clean_import_pixels(
        &mut self,
        driver: &mut Driver,
        requested: Option<Surface>,
        snapshot: &AnnotationSnapshot,
    ) -> Task<RootMessage> {
        let (display, content) = some_or_wait!(requested.and_then(surface::drawable_annotation));
        if !annotation_current(&content.metadata, snapshot) {
            return Task::none();
        }
        let receipt = some_or_wait!(
            probe::current_receipt(crate::view::workspace::STABLE_ID)
                .filter(|value| value.surface.frame == display.frame)
        );
        let scene = self.annotation.as_ref().unwrap().clone();
        self.patches.clear();
        for object in &scene.objects {
            for joint in object
                .skeletonnodes
                .iter()
                .filter(|joint| joint.visibility != KeypointVisibility::Unannotated)
            {
                self.patch_rgb(
                    &receipt,
                    joint.point.x,
                    joint.point.y,
                    scene.framewidth as f32,
                    scene.frameheight as f32,
                    [16.0, 24.0, 72.0],
                );
            }
            // Include the former analysis box edge, not just its skeleton.
            self.patch_rgb(
                &receipt,
                object.box_.first.x,
                (object.box_.first.y + object.box_.second.y) / 2.0,
                scene.framewidth as f32,
                scene.frameheight as f32,
                [16.0, 24.0, 72.0],
            );
        }
        if self.patches.is_empty() {
            return driver.fail_task("Live imported scene has no former overlay locations");
        }
        self.begin_pixels(
            driver,
            display,
            crate::view::workspace::STABLE_ID,
            "live-import-clean",
            false,
            Stage::RestoreImported,
        )
    }
    /// Bind the pixel check and its continuation to a matching displayed frame.
    fn begin_pixels(
        &mut self,
        driver: &mut Driver,
        display: Surface,
        control: &'static str,
        name: &str,
        empty: bool,
        next: Stage,
    ) -> Task<RootMessage> {
        let receipt = some_or_wait!(
            probe::current_receipt(control).filter(|value| value.surface.frame == display.frame)
        );
        self.receipt = Some(receipt);
        self.pixel_name = name.into();
        self.empty = empty;
        self.next_pixel = Some(next);
        if let Phase::Workflows(Step::Keypoints(stage)) = driver.phase {
            self.pixel_stage = Some(stage);
        }
        phase(driver, Stage::Pixels(self.pixel_attempts))
    }
    /// Sample enabled person skeletons beyond the first six potentially occluded joints.
    fn scene_pixels(
        &mut self,
        driver: &mut Driver,
        display: Surface,
        scene: &AnnotationSceneContent,
        control: &'static str,
        name: &str,
        next: Stage,
    ) -> Task<RootMessage> {
        let receipt = some_or_wait!(
            probe::current_receipt(control).filter(|value| value.surface.frame == display.frame)
        );
        let frame = some_or_wait!(display.frame);
        self.patches.clear();
        for object in &scene.objects {
            // The fixture deliberately overlays its two-joint class on the
            // first person joints. Probe the remaining visible person joints;
            // complete schema identity is checked separately above.
            if !object.enabled || object.skeletonnodes.len() != 17 {
                continue;
            }
            let Some(color) = scene.palette.get(object.category as usize) else {
                continue;
            };
            for joint in object
                .skeletonnodes
                .iter()
                .skip(6)
                .filter(|joint| joint.visibility != KeypointVisibility::Unannotated)
            {
                self.patch(
                    &receipt,
                    joint.point.x,
                    joint.point.y,
                    frame.content_width as f32,
                    frame.content_height as f32,
                    color,
                );
            }
        }
        if self.patches.is_empty() {
            return driver.fail_task("Explore produced no labeled joints to sample");
        }
        self.begin_pixels(driver, display, control, name, false, next)
    }
    /// Project labeled ground truth joints through sample crops into atlas coordinates.
    fn validation_pixels(
        &mut self,
        driver: &mut Driver,
        requested: Option<Surface>,
    ) -> Task<RootMessage> {
        let (display, content) = some_or_wait!(requested.and_then(surface::drawable_validation));
        let receipt = some_or_wait!(
            probe::current_receipt("validate.samples.atlas")
                .filter(|value| value.surface.frame == display.frame)
        );
        self.patches.clear();
        let metadata = &content.metadata;
        for sample in metadata.samples.iter().filter(|sample| sample.available) {
            for label in sample.labels.iter().filter(|label| label.groundtruth) {
                if label.skeleton.schema.names.len() != label.skeleton.joints.len() {
                    return driver
                        .fail_task("Validation skeleton schema differs from paired joints");
                }
                if label.skeleton.joints.len() != 17 {
                    continue;
                }
                for joint in label.skeleton.joints.iter().skip(6).filter(|joint| {
                    joint
                        .visibility
                        .is_some_and(|visibility| visibility != KeypointVisibility::Unannotated)
                }) {
                    let x = sample.crop.x as f32
                        + joint.point.x * sample.crop.width as f32
                            / sample.pixelextent.width as f32;
                    let y = sample.crop.y as f32
                        + joint.point.y * sample.crop.height as f32
                            / sample.pixelextent.height as f32;
                    self.patch_rgb(
                        &receipt,
                        x,
                        y,
                        metadata.frame.extent.width as f32,
                        metadata.frame.extent.height as f32,
                        label.rgb.0.map(f64::from),
                    );
                }
            }
        }
        if self.patches.is_empty() {
            return driver.fail_task("Validation has no paired labeled skeleton pixels");
        }
        self.begin_pixels(
            driver,
            display,
            "validate.samples.atlas",
            "keypoint-validate",
            false,
            Stage::ValidatePredictions(true),
        )
    }
    /// Sample visible joints at confidence 0.5 or above, keeping the last object's color at
    /// coincident rounded positions.
    fn object_pixels(
        &mut self,
        driver: &mut Driver,
        requested: Option<Surface>,
        name: &str,
        empty: bool,
        next: Stage,
    ) -> Task<RootMessage> {
        let (display, content) = some_or_wait!(requested.and_then(surface::drawable_prediction));
        if let Phase::Workflows(Step::Keypoints(Stage::RetainedLive(index))) = driver.phase {
            let (drawn, _, paired) = some_or_wait!(surface::drawn_live());
            if drawn.frame != display.frame
                || &paired.frame != content.input_frame()
                || surface::metadata::offered::<LiveImageMetadata>()
                    .is_none_or(|offered| offered.frame != paired.frame)
            {
                return Task::none();
            }
            // Stop and graphics delivery progress independently. Freeze the
            // product actually sampled by this pixel attempt; a later draw
            // invalidates its receipt and retries before retaining a baseline.
            self.retained_frame = Some(paired.frame.clone());
            self.retained_document = Some(paired.document.clone());
            crate::integration_control::reporting::record!(
                "integration.keypoint.retained_baseline",
                name,
                &format!(
                    "baseline={:?}; drawn={:?}; requested={:?}",
                    self.retained_frame, paired.frame, requested
                ),
                [
                    index as u64,
                    display.frame.map_or(0, |frame| frame.presentation_revision),
                    0,
                    0,
                ],
            );
        }
        let receipt = some_or_wait!(
            probe::current_receipt("workflow.visual.workspace")
                .filter(|value| value.surface.frame == display.frame)
        );
        // Full-color joint evidence needs a visible raster interior. Live's
        // native capture size can minify its three-pixel joint radius below two
        // screen pixels. Zoom to a measured scale without pushing the fixture's
        // quarter-width joints outside the viewport with a fixed wheel step.
        let input = content.input_frame();
        let display_scale = (receipt.image.width / input.extent.width as f32)
            .min(receipt.image.height / input.extent.height as f32);
        if !empty && input.source.kind == PresentationSourceKind::Live && display_scale < 0.7 {
            if self.receipt.as_ref() != Some(&receipt) {
                self.receipt = Some(receipt.clone());
                #[cfg(target_arch = "wasm32")]
                if crate::integration_control::wheel_js(
                    receipt.bounds.center_x() as f64,
                    receipt.bounds.center_y() as f64,
                    -((0.72 / f64::from(display_scale)) - 1.0) / 0.002,
                    true,
                    true,
                ) != 1
                {
                    driver.fail("Cannot zoom the retained Live joint pixels");
                }
            }
            return Task::none();
        }
        self.patches.clear();
        let preview = content.preview();
        let mut visible = 0;
        for object in content.objects() {
            if object.skeleton.schema.names.len() != object.skeleton.joints.len() {
                return driver.fail_task("Paired prediction skeleton lost joint identities");
            }
        }
        let mut sampled_locations = std::collections::HashSet::new();
        // Skeletons draw in metadata order. Coincident raster points expose
        // only the last object's color, while every semantic joint is retained.
        for object in content.objects().iter().rev() {
            if preview.is_some_and(|value| {
                !value.keypoints || object.confidence < value.confidencethreshold
            }) {
                continue;
            }
            visible += 1;
            for joint in object
                .skeleton
                .joints
                .iter()
                .filter(|joint| joint.confidence >= 0.5)
            {
                let location = [joint.point.x.round() as i32, joint.point.y.round() as i32];
                if !sampled_locations.insert(location) {
                    continue;
                }
                self.patch(
                    &receipt,
                    location[0] as f32,
                    location[1] as f32,
                    content.input_frame().extent.width as f32,
                    content.input_frame().extent.height as f32,
                    &object.color,
                );
            }
        }
        crate::integration_control::reporting::record!(
            "integration.keypoint.display_policy",
            name,
            "paired prediction skeletons",
            [
                content.objects().len() as f64,
                visible as f64,
                preview.map_or(0.0, |value| value.confidencethreshold as f64),
                (self.patches.len() / 7) as f64,
            ],
        );
        self.pixel_analyzed = content.analyzed() == Some(true);
        if empty != content.objects().is_empty() || (!empty && self.patches.is_empty()) {
            return driver.fail_task(&format!("Completed Live/Predict product does not match its detection evidence: {name}, objects={}, patches={}, input={:?}, image={:?}, clip={:?}, joint={:?}",
                content.objects().len(), self.patches.len() / 7, input.extent, receipt.image, receipt.clip,
                content.objects().first().and_then(|object| object.skeleton.joints.first())));
        }
        self.begin_pixels(
            driver,
            display,
            "workflow.visual.workspace",
            name,
            empty,
            next,
        )
    }
    /// Convert a class color to byte-scale RGB for a projected joint sample.
    fn patch(
        &mut self,
        receipt: &probe::ProbeReceipt,
        x: f32,
        y: f32,
        width: f32,
        height: f32,
        color: &AnnotationColor,
    ) {
        let color = surface::labels::class_color(color);
        self.patch_rgb(
            receipt,
            x,
            y,
            width,
            height,
            [
                color.r as f64 * 255.0,
                color.g as f64 * 255.0,
                color.b as f64 * 255.0,
            ],
        );
    }
    /// Map source coordinates to the image and skip points outside either image or clip.
    fn patch_rgb(
        &mut self,
        receipt: &probe::ProbeReceipt,
        x: f32,
        y: f32,
        width: f32,
        height: f32,
        color: [f64; 3],
    ) {
        let x = receipt.image.x + x / width * receipt.image.width;
        let y = receipt.image.y + y / height * receipt.image.height;
        // Cropped objects retain their complete semantic skeleton. Joints
        // outside the image cannot be painted in its surrounding letterbox.
        let point = iced::Point::new(x, y);
        if receipt.image.contains(point) && receipt.clip.contains(point) {
            self.patches.extend([
                x as f64,
                y as f64,
                color[0],
                color[1],
                color[2],
                32.0,
                4.0 * receipt.scale as f64,
            ]);
        }
    }
    /// Continue to crop centering only after confirmed width input delivery.
    #[cfg(any(target_arch = "wasm32", test))]
    pub(in crate::integration_control) fn camera_crop_input_delivered(
        &mut self,
        driver: &mut Driver,
        delivered: bool,
    ) {
        if driver.phase != Phase::Workflows(Step::Keypoints(Stage::CameraCropWidthPending)) {
            return;
        }
        if delivered {
            driver.phase = Phase::Workflows(Step::Keypoints(Stage::CenterCameraCrop));
        } else {
            driver.fail("Camera crop width input delivery failed");
        }
    }

    /// Dispatch stage-specific pointer, keyboard or canvas operations from current measured bounds.
    pub(super) fn located(
        &mut self,
        driver: &mut Driver,
        stage: Stage,
        control: &str,
        bounds: Rectangle,
    ) {
        if bounds.width <= 0.0 || bounds.height <= 0.0 {
            if stage == Stage::Overwrite {
                // Compilation settings can be open while their animated clip
                // still hides this row. Retry after the next presentation;
                // the phase deadline remains armed.
                return;
            }
            driver.fail(&format!(
                "Required Keypoint control {control} is absent at {stage:?}"
            ));
            return;
        }
        driver
            .reporting
            .observe(|reporting| reporting.located(&driver.phase, control, bounds));
        let mut input = surface::physical_bounds(bounds, driver.input_scale);
        if stage == Stage::PeRunning {
            // Preparing a catalog model can leave its controls scrolled into
            // view while the retained prediction workspace is offscreen.
            driver.phase = Phase::Workflows(Step::Keypoints(Stage::PePixels));
            return;
        }
        if let Stage::Pixels(attempt) = stage {
            let Some(receipt) = self.receipt.as_ref() else {
                driver.fail("Keypoint pixel request lost its paired receipt");
                return;
            };
            if probe::current_receipt(control).as_ref() != Some(receipt) {
                self.retry_pixels(driver, attempt);
                return;
            }
            driver.phase = Phase::Workflows(Step::Keypoints(Stage::AwaitPixels(attempt)));
            #[cfg(target_arch = "wasm32")]
            {
                let Some(mut output) = probe::probe_output(control) else {
                    driver.fail("Missing Keypoint canvas owner");
                    return;
                };
                let canvas = output.canvas_probe.clone();
                output.receipt = None;
                // The workflow owns this once completion. Browser receipt
                // validation must deliver invalidation after a new image draw.
                output.probe = None;
                let callback = crate::integration_control::pixel_checks::pixel_result_callback(
                    move |outcome| {
                        output.send(crate::integration_control::Message::WorkflowPixels {
                            picture: Picture::Keypoints,
                            index: attempt,
                            outcome,
                        });
                    },
                );
                let frame = receipt.surface.frame.unwrap();
                crate::integration_control::keypoint_pixels_js(
                    &canvas,
                    frame.content_sequence,
                    frame.presentation_revision,
                    &self.patches,
                    &[
                        receipt.image.x as f64,
                        receipt.image.y as f64,
                        receipt.image.width as f64,
                        receipt.image.height as f64,
                    ],
                    self.empty,
                    self.pixel_analyzed,
                    &self.pixel_name,
                    &self
                        .oks_bounds
                        .filter(|_| self.pixel_name == "keypoint-validate")
                        .map_or_else(Vec::new, |bounds| {
                            vec![
                                bounds.x as f64,
                                bounds.y as f64,
                                bounds.width as f64,
                                bounds.height as f64,
                            ]
                        }),
                    &callback,
                );
            }
            return;
        }
        let next = match stage {
            Stage::SelectPage => Stage::CompileOptions,
            Stage::CompileOptions => Stage::Overwrite,
            Stage::Overwrite => Stage::OverwriteReady,
            Stage::Compile => Stage::Compiling,
            Stage::ExplorePage => Stage::Open,
            Stage::Open => Stage::ExportSelection(true),
            Stage::ExportSelection(masked) => Stage::ExportResult(masked),
            Stage::ExportResult(masked) => {
                completed(
                    if masked {
                        "explore-export-empty"
                    } else {
                        "explore-export-saved"
                    },
                    [
                        bounds.x as f64,
                        bounds.y as f64,
                        bounds.width as f64,
                        bounds.height as f64,
                    ],
                );
                driver.phase = Phase::Workflows(Step::Keypoints(if masked {
                    Stage::ExportMasks
                } else {
                    Stage::Gallery
                }));
                return;
            }
            Stage::ExportMasks => Stage::ExportSelection(false),
            Stage::Gallery => {
                input = self.gallery_tile.take().unwrap();
                Stage::Detail
            }
            Stage::Import(index) => {
                let Some(open) = surface::viewer_annotation_request() else {
                    return;
                };
                if index >= 4 && self.retained_frame.as_ref() != Some(&open.source) {
                    return;
                }
                self.annotation_open = Some(open);
                Stage::Imported(index)
            }
            Stage::SelectObject(index) => Stage::SelectedObject(index),
            Stage::SelectJoint(index) => Stage::SelectedJoint(index),
            Stage::Occlude(index) => Stage::Occluded(index),
            Stage::Undo(index) => Stage::Undone(index),
            Stage::Redo(index) => Stage::Redone(index),
            Stage::Connect(index) => Stage::Connected(index),
            Stage::Save(index) => Stage::Saved(index),
            Stage::Reload(index) => Stage::Reloaded(index),
            Stage::TrainPage => Stage::PrepareTrain,
            Stage::PrepareTrain => Stage::TrainPrepared,
            Stage::StartTrain => Stage::Training,
            Stage::ValidatePage => Stage::DeploymentMixed(FeatureId::Validate),
            Stage::PrepareValidate => Stage::ValidatePrepared,
            Stage::StartValidate => Stage::Validating,
            Stage::ValidateOks => {
                self.oks_bounds = Some(input);
                // Caption plates can cover joints in these small atlas cells.
                // Isolate skeleton pixels through the real visibility controls,
                // then restore both caption layers before leaving Validate.
                driver.phase = Phase::Workflows(Step::Keypoints(Stage::ValidateLabels(true)));
                return;
            }
            Stage::ValidateLabels(true) => Stage::ValidateLabels(false),
            // The native compositor draws detections over ground truth. Sample
            // every labeled joint with that layer hidden, then restore it.
            Stage::ValidateLabels(false) => Stage::ValidatePredictions(false),
            Stage::ValidatePredictions(shown) => Stage::ValidatePredictionsReady(shown),
            Stage::RestoreValidateLabels(true) => Stage::RestoreValidateLabels(false),
            Stage::RestoreValidateLabels(false) => Stage::ExportPage,
            Stage::Move(index) => {
                driver.phase = Phase::Workflows(Step::Keypoints(Stage::MoveReady(index)));
                return;
            }
            Stage::CleanImportReveal => {
                driver.phase = Phase::Workflows(Step::Keypoints(Stage::CleanImportReady));
                return;
            }
            Stage::MoveReady(index) => {
                let Some(_receipt) = probe::current_receipt(control) else {
                    return;
                };
                if self.receipt.as_ref() != Some(&_receipt) {
                    return;
                }
                let scene = self.annotation.as_ref().unwrap();
                let point = self.joint_before.as_ref().unwrap();
                let _x = point.x as f64 / scene.framewidth as f64;
                let _y = point.y as f64 / scene.frameheight as f64;
                driver.phase = Phase::Workflows(Step::Keypoints(Stage::Moved(index)));
                #[cfg(target_arch = "wasm32")]
                if crate::integration_control::annotation_pointer_js(
                    _receipt.image.x as f64,
                    _receipt.image.y as f64,
                    _receipt.image.width as f64,
                    _receipt.image.height as f64,
                    _x,
                    _y,
                    (_x + 0.08).min(0.95),
                    (_y + 0.05).min(0.95),
                    false,
                    1,
                ) != 1
                {
                    driver.fail("Joint pointer move failed");
                }
                return;
            }
            Stage::ExportPage => Stage::PrepareExport,
            Stage::PrepareExport => Stage::ExportPrepared,
            Stage::DeploymentEnable(feature) => Stage::DeploymentMixed(feature),
            Stage::DeploymentMixed(feature) => Stage::DeploymentSource(feature),
            Stage::DeploymentSource(FeatureId::Export) => Stage::CalibrationDataset,
            Stage::CalibrationDataset => Stage::CalibrationTransfer(false),
            Stage::CalibrationTransfer(false) => Stage::CalibrationTransfer(true),
            Stage::CalibrationTransfer(true) => Stage::DeploymentRestore(FeatureId::Export),
            Stage::DeploymentSource(feature) => Stage::DeploymentRestore(feature),
            Stage::DeploymentRestore(feature) => Stage::DeploymentReady(feature),
            Stage::StartExport => Stage::Exporting,
            Stage::PredictPage => Stage::DeploymentEnable(FeatureId::Predict),
            Stage::PreparePredict => Stage::PredictPrepared,
            Stage::StartPredict => Stage::Predicting,
            Stage::UpscalePredict => Stage::UpscaledPredict,
            Stage::LivePage(0) => Stage::DeploymentEnable(FeatureId::Live),
            Stage::LivePage(index) => Stage::VideoDevice(index),
            Stage::VideoDevice(0) => Stage::RefreshVideoDevices,
            Stage::RefreshVideoDevices => Stage::SelectCamera,
            Stage::SelectCamera => Stage::CameraSelected,
            Stage::StartLive(index) => Stage::CameraCrop(index),
            Stage::CameraCrop(index) => Stage::CameraCropApplied(index),
            Stage::EditCameraCrop => {
                if self.camera_crop_checks == 1 {
                    Stage::CameraCropWidth
                } else {
                    Stage::OpenCameraCropMenu
                }
            }
            Stage::CameraCropWidth => {
                driver.phase = Phase::Workflows(Step::Keypoints(Stage::CameraCropWidthPending));
                #[cfg(target_arch = "wasm32")]
                if !widget_ops::replace_number_input_then(
                    input,
                    "321",
                    32,
                    crate::integration_control::Message::CameraCropInputDelivered,
                ) {
                    driver.fail("Camera crop width input dispatch failed");
                }
                return;
            }
            Stage::CenterCameraCrop => Stage::ApplyCameraCrop,
            Stage::OpenCameraCropMenu => Stage::CancelCameraCrop,
            Stage::ApplyCameraCrop | Stage::UndoCameraCrop | Stage::CancelCameraCrop => {
                Stage::CameraCropApplied(0)
            }
            Stage::InspectTiming(index) => Stage::ReadTiming(index),
            Stage::ReadTiming(index) => Stage::RestoreTiming(index),
            Stage::RestoreTiming(index) => Stage::ShowLastFrame(index),
            Stage::ShowLastFrame(index) => Stage::RevealLive(index),
            Stage::RevealLive(index) => Stage::RetainedLive(index),
            Stage::StopLive(index) => Stage::StoppedLive(index),
            Stage::EnableAnalysis => Stage::AnalysisEnabled,
            Stage::ThresholdPage(zero) => Stage::ThresholdEdit(zero),
            Stage::ThresholdEdit(zero) => {
                driver.phase = Phase::Workflows(Step::Keypoints(Stage::ThresholdReady(zero)));
                if !widget_ops::replace_number_input(input, if zero { "1" } else { "0" }, 32) {
                    driver.fail("Live threshold keyboard input failed");
                }
                return;
            }
            Stage::FailedStart => Stage::FailedCrop,
            Stage::FailedCrop => Stage::Failed,
            Stage::ModelPage => Stage::OpenPresets(FeatureId::Predict),
            Stage::OpenPresets(FeatureId::Predict) => Stage::SelectPe,
            Stage::PosePage => Stage::OpenPresets(FeatureId::Train),
            Stage::OpenPresets(FeatureId::Train) => Stage::SelectPose,
            Stage::PeSource => Stage::PeSourceReady,
            Stage::PreparePe => Stage::PePrepared,
            Stage::StartPe => Stage::PeRunning,
            Stage::CompilePose => Stage::PoseCompiled,
            Stage::PreparePose => Stage::PosePrepared,
            Stage::StartPose => Stage::PoseTraining,
            Stage::PoseSettings(index) => {
                if index < 2 {
                    driver.phase =
                        Phase::Workflows(Step::Keypoints(Stage::PoseSettingsReady(index)));
                    if !widget_ops::replace_number_input(input, "1", 32) {
                        driver.fail("Catalog training fixture keyboard input failed");
                    }
                    return;
                }
                Stage::PoseSettingsReady(index)
            }
            Stage::LiveDerivedPage => Stage::ShowForUpscale,
            Stage::ShowForUpscale => Stage::UpscaleLive,
            Stage::UpscaleLive => Stage::UpscaledLive,
            Stage::ClearImported => Stage::ClearedImported,
            Stage::RestoreImported => Stage::RestoredImported,
            Stage::LivePresetPage => Stage::OpenPresets(FeatureId::Live),
            Stage::OpenPresets(FeatureId::Live) => Stage::SelectLivePreset,

            Stage::SelectPe => Stage::PeSelected,
            Stage::SelectPose => Stage::PoseSelected,
            Stage::SelectLivePreset => Stage::LivePresetSelected,
            _ => {
                driver.fail("Unexpected Keypoint input continuation");
                return;
            }
        };
        driver.phase = Phase::Workflows(Step::Keypoints(next));
        if matches!(
            stage,
            Stage::Import(1) | Stage::UpscalePredict | Stage::CalibrationTransfer(false)
        ) {
            driver.activate_with_keyboard(control, stage == Stage::UpscalePredict);
        } else if !widget_ops::click(input) {
            driver.fail("Keypoint pointer input failed");
        }
    }
    /// Accept positive sample and match counts, retry invalidation and fail other browser outcomes.
    pub(super) fn pixels(&mut self, driver: &mut Driver, outcome: ProbeOutcome) {
        let Phase::Workflows(Step::Keypoints(Stage::AwaitPixels(attempt))) = driver.phase else {
            return;
        };
        match outcome {
            ProbeOutcome::Observed(samples, matched) if samples > 0 && matched > 0 => {
                self.pixel_attempts = 0;
                self.pixel_stage = None;
                completed(
                    &self.pixel_name,
                    [
                        samples as f64,
                        matched as f64,
                        self.patches.len() as f64 / 7.0,
                        self.empty as u8 as f64,
                    ],
                );
                driver.phase = Phase::Workflows(Step::Keypoints(self.next_pixel.take().unwrap()));
            }
            ProbeOutcome::Invalidated => self.retry_pixels(driver, attempt),
            _ => driver.fail("Completed Keypoint canvas did not contain its native joint pixels"),
        }
    }
    /// Rebuild expectations from the originating stage for up to eight retries.
    fn retry_pixels(&mut self, driver: &mut Driver, attempt: u8) {
        if attempt < 8
            && let Some(stage) = self.pixel_stage.take()
        {
            self.pixel_attempts = attempt + 1;
            self.receipt = None;
            self.patches.clear();
            driver.phase = Phase::Workflows(Step::Keypoints(stage));
        } else {
            driver.fail("Keypoint image changed before its pixel evidence settled");
        }
    }
}

#[cfg(test)]
mod catalog_cases {
    use super::*;

    #[test]
    fn ordinary_workflow_exercises_each_generated_catalog_row_once() {
        let rows: Vec<_> = catalog_prediction_rows().collect();
        let first = &RFDETR_PRESET_CATALOG[rows[0]];
        assert_eq!(first.backbone.kind, BackboneKind::PeCoreTiny);
        assert_eq!(first.decoderlayercount, 0);
        let mut executions = rows;
        executions.extend(
            RFDETR_PRESET_CATALOG
                .iter()
                .enumerate()
                .filter_map(|(index, row)| (row.task == ModelTask::Keypoints).then_some(index)),
        );
        executions.sort_unstable();
        assert_eq!(
            executions,
            (0..RFDETR_PRESET_CATALOG.len()).collect::<Vec<_>>()
        );
        assert_eq!(executions.len(), 16);
    }
}
