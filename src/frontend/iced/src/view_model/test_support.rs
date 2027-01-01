use super::model_selection::model_settings_projection;
use super::*;

pub(crate) fn physical_surface(
    frame: crate::presentation_surface::FrameReady,
) -> crate::presentation_surface::Surface {
    crate::presentation_surface::Surface {
        high: frame.high,
        low: frame.low,
        width: frame.content_width,
        height: frame.content_height,
        frame: Some(frame),
        crop: None,
        display_extent: None,
        viewer_identity: None,
        fit_revision: 0,
    }
}

pub(crate) fn pending_start(settings: &GuiSettingsState, feature: FeatureId) -> PendingStart {
    PendingStart::new(match feature {
        FeatureId::Train => StartInputs::Train {
            settings: settings.workflows.train.clone(),
            resume_checkpoint: None,
        },
        FeatureId::Validate => StartInputs::validate(
            settings,
            crate::generated::default_request_validationStartpreview().unwrap(),
        ),
        FeatureId::Predict => StartInputs::predict(&settings.workflows.predict, None),
        _ => panic!("expected a workflow with local preparation"),
    })
}

pub(crate) fn bootstrapped() -> ApplicationModel {
    let mut model = ApplicationModel::default();
    model
        .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, bootstrap_snapshots())
        .expect("typed bootstrap");
    model
}

pub(crate) fn annotation_candidate(
    epoch: u64,
    meaning: u64,
    index: u32,
) -> crate::generated::AnnotationCandidateResult {
    use crate::generated::{
        AnnotationCandidateRequest, AnnotationCandidateResult, LiveDecision,
        LiveTrainingCandidateFacts,
    };
    AnnotationCandidateResult {
        request: AnnotationCandidateRequest {
            epoch,
            meaning,
            index,
        },
        candidate: LiveTrainingCandidateFacts {
            decision: LiveDecision {
                region: 0,
                candidate: index,
                classreference: 1,
                raw: 0.25,
                evidence: 0.0,
                adjusted: 0.25,
                threshold: 0.5,
                allowed: true,
                background: false,
                overlap: false,
                display: false,
                training: false,
                collect: false,
                evidenceavailable: false,
                duplicate: false,
                trackid: 0,
                displaybox: None,
            },
            regionxywh: [0, 0, 16, 8],
            proposalxyxy: [Some(1.0), Some(1.0), Some(3.0), Some(3.0)],
            visiblexyxy: [Some(1.0), Some(1.0), Some(3.0), Some(3.0)],
        },
    }
}

pub(crate) fn bootstrap_snapshots() -> Vec<crate::generated::ApplicationSnapshot> {
    crate::generated::application_snapshot_defaults()
        .expect("generated application defaults")
        .into_iter()
        .map(|mut fact| {
            if let crate::generated::ApplicationSnapshot::Settings(settings) = &mut fact.value {
                // A loaded Settings owner supplies the version for ordered Live edits.
                settings.livepolicyversion = 1;
                settings.learningprofiles.profiles = [
                    ("test", "rf-detr-small", 640),
                    ("scope", "rf-detr-seg-medium", 350),
                    ("hud", "rf-detr-seg-nano", 100),
                ]
                .into_iter()
                .map(
                    |(key, preset, cropsize)| crate::generated::LearningProfileDefinition {
                        key: key.into(),
                        label: key.to_uppercase(),
                        presetname: preset.into(),
                        cropsize,
                        classes: vec!["person".into(), "health_bar".into()],
                        legacyid: 0,
                    },
                )
                .collect();
                settings.cudadevices = vec![crate::generated::CudaDeviceFact {
                    ordinal: 0,
                    name: "Fixture GPU".into(),
                    totalvram: 1 << 30,
                }];
            }
            fact.value
        })
        .collect()
}

pub(crate) fn explore_snapshot() -> crate::generated::ExploreSnapshot {
    crate::generated::application_snapshot_defaults()
        .expect("generated application defaults")
        .into_iter()
        .find_map(|fact| match fact.value {
            crate::generated::ApplicationSnapshot::Explore(value) => Some(value),
            _ => None,
        })
        .expect("generated Explore snapshot")
}

pub(crate) fn gallery_layout(snapshot: &mut crate::generated::ExploreSnapshot) {
    snapshot.gallery.layout = atlas_layout(&snapshot.viewport, snapshot.viewport.extent.height);
}
pub(crate) fn gallery_image_layout(image: &mut crate::generated::ExploreImageMetadata) {
    image.gallery.layout = atlas_layout(&image.viewport, image.frame.extent.height);
}
fn atlas_layout(
    viewport: &crate::generated::ExploreViewport,
    height: u32,
) -> crate::generated::ExploreAtlasLayout {
    let side = viewport.extent.width / viewport.columns.max(1);
    crate::generated::ExploreAtlasLayout {
        firstrow: viewport.firstrow,
        rowcount: viewport.rowcount,
        rowcapacity: height / side.max(1),
        roworigin: 0,
        columns: viewport.columns,
        cardextent: side,
    }
}

pub(crate) fn visual_frame(kind: PresentationSourceKind, revision: u64) -> VisualFrame {
    VisualFrame {
        source: PresentationSourceIdentity { kind, instance: 1 },
        extent: VisualExtent {
            width: 640,
            height: 480,
        },
        revision,
        cleanrevision: revision,
        resizemode: None,
        sourceextent: crate::generated::VisualExtent {
            width: 640,
            height: 480,
        },
        content: crate::generated::VisualRegion {
            x: 0,
            y: 0,
            width: 640,
            height: 480,
        },
    }
}

/// Coherent native Explore/control state and its exact physical publication.
/// Owners may vary visual labels or allocation identity after construction.
pub(crate) fn explore_presentation() -> (ApplicationModel, crate::presentation_surface::FrameReady)
{
    let mut model = bootstrapped();
    model.set_foreground_feature(FeatureId::Explore);
    let source = visual_frame(PresentationSourceKind::Explore, 1);
    let frame = physical_frame(1, 1, 5, source.extent.width, source.extent.height);
    let explore = model.explore.snapshot.as_mut().unwrap();
    explore.ready = true;
    explore.revision = 10;
    explore.mode = crate::generated::ExploreMode::Detail;
    explore.dataset.identity = 1;
    explore.selectedimage = Some(0);
    let control = model.presentation.as_mut().unwrap();
    control.selected = source.source.clone();
    crate::presentation_surface::metadata::install_explore(
        frame,
        &crate::generated::ExploreImageMetadata::fixture(explore, source),
    );
    (model, frame)
}

/// All DOM-notification/model arrival orders. Physical GPU copy ordering is
/// independent of when either notification is consumed by the presentation model.
pub(crate) fn presentation_arrival_orders() -> impl Iterator<Item = [usize; 4]> {
    (0..4).flat_map(|domain| {
        (0..4)
            .filter(move |control| *control != domain)
            .flat_map(move |control| {
                (0..4)
                    .filter(move |publication| *publication != domain && *publication != control)
                    .map(move |publication| {
                        let copied = (0..4)
                            .find(|position| {
                                *position != domain
                                    && *position != control
                                    && *position != publication
                            })
                            .expect("remaining copy notification position");
                        [domain, control, publication, copied]
                    })
            })
    })
}

pub(crate) fn physical_frame(
    content_session: u64,
    content_sequence: u64,
    presentation_revision: u64,
    content_width: u32,
    content_height: u32,
) -> crate::presentation_surface::FrameReady {
    crate::presentation_surface::FrameReady {
        source_high: 0,
        source_low: 0,
        direct_sampling: false,
        high: 1,
        low: 2,
        layer: 0,
        slot: 0,
        content_session,
        content_sequence,
        presentation_revision,
        content_width,
        content_height,
    }
}

pub(crate) fn annotation_object(category: u16) -> crate::generated::AnnotationObject {
    use crate::generated::*;
    let point = AnnotationPoint { x: 1.0, y: 2.0 };
    let color = AnnotationColor {
        hue: 0.0,
        saturation: 1.0,
        value: 1.0,
    };
    let range = AnnotationColorRange {
        center: color.clone(),
        minus: color.clone(),
        plus: color,
        sampling: false,
    };
    AnnotationObject {
        name: AnnotationText::try_from("object").unwrap(),
        shape: AnnotationShape::Box,
        box_: AnnotationBox {
            first: point.clone(),
            second: AnnotationPoint { x: 8.0, y: 9.0 },
        },
        point,
        mask: AnnotationMask {
            runs: Vec::new(),
            cleanupradius: 0,
            cleanup: AnnotationMaskCleanup::LargestComponent,
            present: false,
        },
        sup: range.clone(),
        nosup: range,
        maskpoints: Vec::new(),
        splineknots: Vec::new(),
        skeletonnodes: Vec::new(),
        skeletonedges: Vec::new(),
        category,
        splineclosed: false,
        enabled: true,
    }
}

pub(crate) fn settings_dialog_admission(
    fact: &FileDialogFact,
    generation: u64,
    revision: u64,
) -> FileDialogSnapshot {
    FileDialogSnapshot {
        generation,
        revision,
        active: true,
        cancellationrequested: false,
        target: FileDialogTarget::SettingsFieldTarget(crate::generated::SettingsFieldTarget {
            stableid: fact.stable_field_id,
        }),
        livetarget: None,
        selection: None,
        page: Some(dialog_page(fact.mode, fact.title, fact.filter)),
    }
}

fn dialog_page(
    mode: crate::generated::FileDialogMode,
    title: &str,
    filter: &str,
) -> crate::generated::FileDialogPage {
    crate::generated::FileDialogPage {
        mode,
        title: title.into(),
        filter: filter.into(),
        root: String::new(),
        location: String::new(),
        allfiles: false,
        showhidden: false,
        previous: false,
        next: false,
        loading: true,
        overwrite: String::new(),
        error: String::new(),
        entries: vec![],
    }
}

pub(crate) fn live_model_picker(settings: &SettingsUiState) -> FileDialogSnapshot {
    let fact = model_settings_projection(&settings.settingsstate, FeatureId::Live)
        .unwrap()
        .custom_dialog()
        .unwrap();
    let mut page = dialog_page(
        crate::generated::FileDialogMode::OpenFile,
        &fact.dialog.title,
        &fact.dialog.filter,
    );
    page.loading = false;
    page.root = "/fixture".into();
    page.location = page.root.clone();
    FileDialogSnapshot {
        generation: 7,
        revision: 2,
        active: true,
        cancellationrequested: false,
        target: FileDialogTarget::ModelArtifactTarget(fact.target.clone()),
        livetarget: Some(settings.live_slot_target()),
        selection: None,
        page: Some(page),
    }
}

pub(crate) fn dialog_bootstrap(
    dialog: &FileDialogSnapshot,
    settings: &SettingsUiState,
    reverse: bool,
) -> Vec<ApplicationSnapshot> {
    let mut snapshots = bootstrap_snapshots();
    for snapshot in &mut snapshots {
        match snapshot {
            ApplicationSnapshot::Settings(value) => *value = settings.clone(),
            ApplicationSnapshot::FileDialog(value) => *value = dialog.clone(),
            _ => {}
        }
    }
    if reverse {
        snapshots.reverse();
    }
    snapshots
}

pub(crate) fn dialog_completion(
    target: FileDialogTarget,
    generation: u64,
    revision: u64,
    path: Option<&str>,
) -> FileDialogSnapshot {
    use crate::generated::{
        FileDialogCancelled, FileDialogCancelledOrFileDialogSelectedVariant as Outcome,
        FileDialogSelected, FileDialogSelection,
    };
    FileDialogSnapshot {
        generation,
        revision,
        active: false,
        cancellationrequested: false,
        target: target.clone(),
        livetarget: None,
        selection: Some(FileDialogSelection {
            target,
            result: match path {
                Some(path) => Outcome::FileDialogSelected(FileDialogSelected { path: path.into() }),
                None => Outcome::FileDialogCancelled(FileDialogCancelled {}),
            },
        }),
        page: None,
    }
}

pub(crate) fn selected_model_dialog(
    settings: &GuiSettingsState,
    workflow: FeatureId,
    path: &str,
    generation: u64,
) -> crate::generated::FileDialogSnapshot {
    let projection = model_settings_projection(settings, workflow).unwrap();
    let fact = projection.custom_dialog().expect("generated model dialog");
    let target = crate::generated::FileDialogTarget::ModelArtifactTarget(fact.target.clone());
    let mut dialog = dialog_completion(target, generation, 4, Some(path));
    if workflow == FeatureId::Live {
        dialog.livetarget = Some(crate::generated::LiveSlotTarget {
            slot: settings.workflows.live.slot,
            membershipversion: 0,
        });
    }
    dialog
}

pub(crate) fn inadmissible_model_dialogs(
    selected: &crate::generated::FileDialogSnapshot,
) -> Vec<(&'static str, Option<crate::generated::FileDialogSnapshot>)> {
    let mut cases = vec![("missing dialog", None)];
    let mut variant = |label, change: fn(&mut crate::generated::FileDialogSnapshot)| {
        let mut snapshot = selected.clone();
        change(&mut snapshot);
        cases.push((label, Some(snapshot)));
    };
    variant("active", |dialog| dialog.active = true);
    variant("cancellation requested", |dialog| {
        dialog.cancellationrequested = true
    });
    variant("missing selection", |dialog| dialog.selection = None);
    variant("cancelled", |dialog| {
        dialog.selection.as_mut().unwrap().result =
            crate::generated::FileDialogCancelledOrFileDialogSelectedVariant::FileDialogCancelled(
                crate::generated::FileDialogCancelled {},
            );
    });
    variant("stale event", |dialog| dialog.generation += 1);
    variant("stale snapshot", |dialog| dialog.generation -= 1);
    variant("path mismatch", |dialog| {
        let crate::generated::FileDialogCancelledOrFileDialogSelectedVariant::FileDialogSelected(
            value,
        ) = &mut dialog.selection.as_mut().unwrap().result
        else {
            unreachable!()
        };
        value.path.push_str(".other");
    });
    variant("selection target mismatch", |dialog| {
        let crate::generated::FileDialogTarget::ModelArtifactTarget(target) =
            &mut dialog.selection.as_mut().unwrap().target
        else {
            unreachable!()
        };
        target.stableid = 0;
    });
    variant("stable field mismatch", |dialog| {
        let crate::generated::FileDialogTarget::ModelArtifactTarget(target) = &mut dialog.target
        else {
            unreachable!()
        };
        target.stableid = 0;
        dialog.selection.as_mut().unwrap().target = dialog.target.clone();
    });
    variant("workflow mismatch", |dialog| {
        let crate::generated::FileDialogTarget::ModelArtifactTarget(target) = &mut dialog.target
        else {
            unreachable!()
        };
        target.workflow = FeatureId::Explore;
        dialog.selection.as_mut().unwrap().target = dialog.target.clone();
    });
    variant("input mismatch", |dialog| {
        let crate::generated::FileDialogTarget::ModelArtifactTarget(target) = &mut dialog.target
        else {
            unreachable!()
        };
        target.input = crate::generated::ModelArtifactInputKind::None;
        dialog.selection.as_mut().unwrap().target = dialog.target.clone();
    });
    cases
}

pub(crate) fn encoder_pretraining() -> crate::generated::EncoderPretrainingProvenance {
    crate::generated::EncoderPretrainingProvenance {
        assetid: "fixture/base-encoder".into(),
        sourcerevision: "1".repeat(40),
        sha256: "2".repeat(64),
        adaptationrevision: 1,
    }
}

pub(crate) fn expected_lineage(
    source: &crate::generated::EncoderPretrainingProvenance,
) -> [String; 3] {
    [
        format!("Base encoder: {}", source.assetid),
        format!("SHA-256 {}", source.sha256),
        format!(
            "Revision {} · adaptation {}",
            source.sourcerevision, source.adaptationrevision
        ),
    ]
}

pub(crate) fn accepted_model_for(
    model: &ApplicationModel,
    settings: &GuiSettingsState,
    workflow: FeatureId,
) -> ModelUiState {
    let effective = model_settings_projection(settings, workflow).unwrap();
    let mut snapshot = model.model_snapshot.clone().unwrap();
    snapshot.generation += 1;
    snapshot.active = false;
    let artifact = if effective.selection.key.source == ModelSelectionSource::Canonical {
        crate::generated::RFDETR_PRESET_CATALOG
            .iter()
            .find(|preset| preset.presetname.as_ref() == effective.selection.key.preset)
            .unwrap()
            .canonicalweightfilename
            .as_ref()
            .to_owned()
    } else {
        effective.selection.artifact.into()
    };
    snapshot.selection.inspectiondevice = effective.selection.inspectiondevice;
    snapshot.selection.key = effective.selection.key;
    snapshot.selection.artifact = artifact;
    snapshot.terminal.outcome = ModelSelectionOutcome::Accepted;
    snapshot.terminal.detail.clear();
    snapshot
}

pub(crate) fn validation_image_metadata() -> crate::generated::ValidationImageMetadata {
    use crate::generated::*;
    let model = bootstrapped();
    let snapshot = model.workflow.validation.unwrap();
    ValidationImageMetadata {
        display: model
            .settings_snapshot
            .unwrap()
            .settingsstate
            .workflows
            .validate
            .display,
        frame: {
            let mut frame = visual_frame(PresentationSourceKind::Validation, 1);
            frame.extent.width = 512;
            frame.extent.height = 576;
            frame.content = VisualRegion {
                x: 0,
                y: 0,
                width: 512,
                height: 576,
            };
            frame.cleanrevision = 9;
            frame
        },
        contentidentity: 9,
        detail: false,
        selected: None,
        document: crate::generated::default_request_upscaleStartdocument().unwrap(),
        overlays: snapshot.overlays,
        samples: std::array::from_fn(|index| ValidationSampleMetadata {
            identity: ValidationSampleIdentity {
                generation: 7,
                datasetindex: index as u32,
            },
            available: index < 2,
            crop: VisualRegion {
                x: index as u32 % 2 * 256 + 32,
                y: index as u32 / 2 * 192,
                width: 192,
                height: 192,
            },
            sourceextent: VisualExtent {
                width: 400,
                height: 200,
            },
            content: VisualRegion {
                x: 0,
                y: 0,
                width: 200,
                height: 200,
            },
            pixelextent: VisualExtent {
                width: 200,
                height: 200,
            },
            labels: if index < 2 {
                vec![ValidationLabel {
                    rgb: crate::application_codec::ByteArray([255, 0, 0]),
                    box_: AnnotationBox {
                        first: AnnotationPoint { x: 20.0, y: 40.0 },
                        second: AnnotationPoint { x: 80.0, y: 90.0 },
                    },
                    color: AnnotationColor {
                        hue: 120.0,
                        saturation: 1.0,
                        value: 0.8,
                    },
                    category: index as u32,
                    groundtruth: index == 0,
                    confidence: 0.75,
                    name: "paired name".into(),
                    skeleton: crate::generated::VisualSkeleton {
                        schema: crate::generated::ClassKeypointSchema {
                            names: Vec::new(),
                            skeleton: Vec::new(),
                            horizontalflip: Vec::new(),
                            okssigmas: Vec::new(),
                        },
                        joints: Vec::new(),
                    },
                }]
            } else {
                Vec::new()
            },
        }),
    }
}

pub(crate) fn select_validation_detail(
    validation: &mut crate::generated::ValidationSnapshot,
) -> crate::generated::ValidationImageMetadata {
    let mut image = validation_image_metadata();
    let sample = &mut image.samples[0];
    image.detail = true;
    image.selected = Some(sample.identity.clone());
    image.frame.extent = sample.pixelextent.clone();
    image.frame.sourceextent = sample.sourceextent.clone();
    image.frame.content = sample.content.clone();
    sample.crop = sample.content.clone();
    validation.detail = true;
    validation.selected = image.selected.clone();
    validation.contentidentity = image.contentidentity;
    image
}

pub(crate) fn source_catalog() -> crate::generated::TrainingSourceCatalog {
    use crate::generated::*;
    let source = TrainingMetricSource {
        scope: TrainingRecordScope::Model,
        modelid: 0,
        weights: EvaluatedWeights::Ordinary,
    };
    TrainingSourceCatalog {
        defaultsource: Some(source.clone()),
        available: vec![source],
    }
}

pub(crate) fn saved_training_run(
    configuration: crate::generated::TrainRequest,
) -> crate::generated::TrainingOpenedRun {
    use crate::generated::*;
    let execution = ExecutionFacts {
        settingsrevision: 0,
        operationgeneration: 0,
        logicalmodels: 1,
        microbatchesperattempt: 1,
        effectivebatchpermodel: 4,
        aggregateroundimages: 4,
        configuredcapacity: 1,
        admittedcapacity: 1,
        limitation: ExecutionLimitation::None,
    };
    TrainingOpenedRun {
        checkpointpath: None,
        deployment: None,
        selected: None,
        generation: 3,
        directory: "saved-output".into(),
        run: Some(TrainingRun {
            encoderpretraining: None,
            formatversion: 3,
            runid: "saved".into(),
            attemptid: "saved-attempt".into(),
            checkpointattemptid: String::new(),
            sourcecheckpointattemptid: String::new(),
            configuration: configuration.clone(),
            sources: source_catalog(),
            execution: TrainingExecutionFacts {
                workerplan: configuration.workerplan.clone(),
                rankbatches: configuration.rankbatches.clone(),
                cardbatches: Vec::new(),
                cardbaselinebytes: Vec::new(),
                cardpeakbytes: Vec::new(),
                rankworkers: Vec::new(),
                testidentity: String::new(),
                activebatchnorm: 0,
                normalization: configuration.normalization,
                training: execution.clone(),
                validation: execution,
                datasetlimits: TrainingDatasetLimits {
                    trainmaxinstances: 1,
                    valmaxinstances: 1,
                    testmaxinstances: None,
                    largestmaxinstances: 1,
                    resolvednumqueries: 6,
                    requirednumqueries: 1,
                    automaticnumqueriescap: 6,
                    querysource: "fixture".into(),
                    requestedoverride: false,
                    automatic: false,
                },
            },
            originalweights: "fixture.pt".into(),
            originalclassdescriptor: String::new(),
            evaluatedweights: EvaluatedWeights::Ordinary,
            classlayout: crate::integration_control::training_fixture::unresolved_class_layout(),
            resumeepoch: -1,
            resumeoptimizerstep: 0,
        }),
    }
}

/// Generated subset projection, also used to exercise Dataset event delivery.
pub(crate) fn dataset_progress(
    state: &crate::generated::ArtifactUiState,
) -> crate::generated::DatasetProgress {
    crate::generated::DatasetProgress {
        snapshot: state.into(),
    }
}

pub(crate) fn collection_progress(
    state: &crate::generated::LiveSnapshot,
    saved: u64,
) -> crate::generated::LiveCollectionState {
    let mut collection = state.collection.clone();
    collection.revision += 1;
    collection.saved = saved;
    collection.phase = crate::generated::LiveCollectionPhase::Collecting;
    collection
}

pub(crate) fn offset_live_crops() -> Vec<crate::generated::VisualRegion> {
    [(744, 274), (344, 324), (1144, 324)]
        .into_iter()
        .map(|(x, y)| crate::generated::VisualRegion {
            x,
            y,
            width: 432,
            height: 432,
        })
        .collect()
}

pub(crate) fn screen_editing() -> crate::generated::LiveSnapshot {
    use crate::generated::{
        LiveCaptureMode, LiveGeometryIdentity, LiveSource, VisualExtent, VisualRegion,
    };
    let mut state = bootstrapped().live_snapshot.unwrap();
    state.revision += 1;
    state.running = true;
    let facts = &mut state.capture;
    facts.source = LiveSource::Screen;
    facts.mode = LiveCaptureMode::Editing;
    facts.identity = LiveGeometryIdentity {
        session: 31,
        generation: 2,
    };
    facts.sourceextent = VisualExtent {
        width: 1931,
        height: 1083,
    };
    facts.maximumcrop = VisualExtent {
        width: 1024,
        height: 900,
    };
    facts.defaultcrop = VisualRegion {
        x: 777,
        y: 428,
        width: 377,
        height: 227,
    };
    facts.committed = VisualRegion {
        x: 80,
        y: 100,
        width: 352,
        height: 241,
    };
    facts.regions = vec![facts.committed.clone()];
    facts.defaultregions = vec![facts.defaultcrop.clone()];
    state
}

pub(crate) fn project_single_live_slot(state: &mut crate::generated::LiveSnapshot) {
    state.modelslots = vec![crate::generated::LiveSlotStatus {
        slot: 0,
        phase: state.modelphase,
        progress: state.modelprogress.clone(),
        error: String::new(),
        admittedmodel: state.admittedmodel.clone(),
    }];
}

pub(crate) fn live_image(
    state: &crate::generated::LiveSnapshot,
    revision: u64,
    preview: bool,
) -> crate::generated::LiveImageMetadata {
    use crate::generated::{LiveFrameGeometry, LiveImageMetadata, VisualExtent, VisualRegion};
    let capture = &state.capture;
    let sampled = if preview {
        VisualRegion {
            x: 0,
            y: 0,
            width: capture.sourceextent.width,
            height: capture.sourceextent.height,
        }
    } else {
        capture.committed.clone()
    };
    let mut frame = visual_frame(PresentationSourceKind::Live, revision);
    frame.extent = if preview {
        VisualExtent {
            width: 931,
            height: 522,
        }
    } else {
        VisualExtent {
            width: sampled.width,
            height: sampled.height,
        }
    };
    frame.sourceextent = frame.extent.clone();
    frame.content = VisualRegion {
        x: 0,
        y: 0,
        width: frame.extent.width,
        height: frame.extent.height,
    };
    LiveImageMetadata {
        capture: LiveFrameGeometry {
            source: capture.source,
            identity: capture.identity.clone(),
            sourceextent: capture.sourceextent.clone(),
            sampled,
            preview,
            cropregions: capture.regions.clone(),
        },
        frame,
        document: crate::generated::default_request_upscaleStartdocument().unwrap(),
        analyzed: false,
        modelgeneration: 0,
        captureframe: crate::generated::LiveFrameId {
            session: 0,
            sequence: 0,
        },
        decisions: Vec::new(),
        regioncandidatecounts: Vec::new(),
        completedecisions: false,
        decisionrevision: 0,
        previewapplied: false,
        view: state.view.clone(),
        background: Vec::new(),
        assistfailure: String::new(),
        labels: Vec::new(),
    }
}

/// Install the positional graphics record and return the exact paired surface.
/// First-use offers and encoded draws are separate steps in the caller's case.
pub(crate) fn live_surface(
    image: &crate::generated::LiveImageMetadata,
    transfer: u64,
) -> crate::presentation_surface::Surface {
    product_surface(
        &image.frame,
        crate::presentation_surface::metadata::encode_product(
            crate::generated::ApplicationSystem::Live,
            image.clone(),
        ),
        None,
        transfer,
    )
}

#[track_caller]
pub(crate) fn upscale_frame(input: &VisualFrame, revision: u64) -> VisualFrame {
    let scale = crate::generated::UpscaleImageMetadata::OUTPUT_SCALE;
    let mut frame = input.clone();
    frame.source.kind = PresentationSourceKind::Upscale;
    frame.revision = revision;
    frame.extent = input.extent.checked_scale(scale).unwrap();
    frame.content = input.content.checked_scale(scale).unwrap();
    frame
}

// Keep the supplied output intact, including deliberately invalid test geometry.
pub(crate) fn upscale_metadata(
    input: &VisualFrame,
    frame: VisualFrame,
    scene: crate::generated::AnnotationSceneContent,
) -> crate::generated::UpscaleImageMetadata {
    crate::generated::UpscaleImageMetadata {
        frame,
        kernel: crate::generated::UpscaleKernel::Default,
        input: input.clone(),
        preparedextent: input.extent.clone(),
        preparedcontent: input.content.clone(),
        scene,
    }
}

pub(crate) fn encode_explore_detail(
    source: crate::generated::ExploreImageMetadata,
    output: Option<VisualFrame>,
) -> Vec<u8> {
    use crate::generated::ApplicationSystem;
    use crate::presentation_surface::metadata::{encode, encode_product};

    if let Some(frame) = output {
        let derived = upscale_metadata(&source.frame, frame.clone(), source.scene.clone());
        encode(
            frame,
            encode_product(ApplicationSystem::Upscale, derived),
            Some(encode_product(ApplicationSystem::Explore, source)),
        )
    } else {
        encode(
            source.frame.clone(),
            encode_product(ApplicationSystem::Explore, source),
            None,
        )
    }
}

pub(crate) fn live_upscale_surface(
    model: &ApplicationModel,
    image: &crate::generated::LiveImageMetadata,
    transfer: u64,
) -> crate::presentation_surface::Surface {
    use crate::generated::ApplicationSystem;
    use crate::presentation_surface::metadata::encode_product;
    let frame = upscale_frame(&image.frame, image.frame.revision);
    let derived = upscale_metadata(
        &image.frame,
        frame.clone(),
        model.annotation.snapshot.as_ref().unwrap().ui.scene.clone(),
    );
    product_surface(
        &frame,
        encode_product(ApplicationSystem::Upscale, derived),
        Some(encode_product(ApplicationSystem::Live, image.clone())),
        transfer,
    )
}

pub(crate) fn draw_live_image(
    model: &mut ApplicationModel,
    image: &crate::generated::LiveImageMetadata,
    transfer: u64,
) -> impl Drop + use<> {
    use crate::presentation_surface as surface;
    let offered = live_surface(image, transfer);
    let frame = offered.frame.unwrap();
    assert!(surface::accept_publication(frame));
    let read = surface::test_sample_read(frame);
    model.set_drawable_live(Some(offered));
    surface::record_workspace_draw(offered, surface::Placement::Contain);
    read
}

pub(crate) fn product_surface(
    product: &VisualFrame,
    encoded: crate::generated::SystemSnapshot,
    source: Option<crate::generated::SystemSnapshot>,
    transfer: u64,
) -> crate::presentation_surface::Surface {
    let surface = staged_product(product, encoded, source, transfer);
    crate::presentation_surface::metadata::select(surface.frame.unwrap());
    surface
}

pub(crate) fn staged_product(
    product: &VisualFrame,
    encoded: crate::generated::SystemSnapshot,
    source: Option<crate::generated::SystemSnapshot>,
    transfer: u64,
) -> crate::presentation_surface::Surface {
    use crate::presentation_surface::metadata;
    let mut frame = physical_frame(
        crate::generated::presentation_source_session(product.source.kind),
        product.revision,
        transfer,
        product.extent.width,
        product.extent.height,
    );
    frame.slot = (transfer % 2) as u32;
    let bytes = metadata::encode(product.clone(), encoded, source);
    metadata::install(
        frame,
        frame.content_width,
        frame.content_height,
        transfer,
        &bytes,
    )
    .unwrap();
    metadata::surface(frame).unwrap()
}

pub(crate) fn current_explore_frame() -> Option<VisualFrame> {
    crate::presentation_surface::metadata::offered::<crate::generated::ExploreImageMetadata>()
        .map(|image| image.frame.clone())
}

pub(crate) fn offered_explore() -> crate::generated::ExploreImageMetadata {
    (*crate::presentation_surface::metadata::offered::<crate::generated::ExploreImageMetadata>()
        .expect("paired Explore product"))
    .clone()
}

pub(crate) fn offer_explore(
    image: &crate::generated::ExploreImageMetadata,
    transfer: u64,
) -> crate::presentation_surface::Surface {
    product_surface(
        &image.frame,
        crate::presentation_surface::metadata::encode_product(
            crate::generated::ApplicationSystem::Explore,
            image.clone(),
        ),
        None,
        transfer,
    )
}

pub(crate) fn draw_surface(surface: crate::presentation_surface::Surface) {
    crate::presentation_surface::record_workspace_draw(
        surface,
        crate::presentation_surface::Placement::Contain,
    );
}

pub(crate) fn upscale_image(
    request: &crate::generated::UpscaleRequest,
    revision: u64,
) -> crate::generated::UpscaleImageMetadata {
    let mut image = upscale_metadata(
        &request.source,
        upscale_frame(&request.source, revision),
        crate::generated::fixture_upscaleimagemetadata()
            .unwrap()
            .scene,
    );
    image.kernel = request.kernel;
    image
}

pub(crate) fn gallery_image(
    control: &crate::generated::ExploreSnapshot,
) -> crate::generated::ExploreImageMetadata {
    let mut frame = visual_frame(PresentationSourceKind::Explore, 1);
    let layout = &control.gallery.layout;
    frame.extent.width = layout.columns.saturating_mul(layout.cardextent);
    frame.extent.height = layout.rowcapacity.saturating_mul(layout.cardextent);
    frame.sourceextent = frame.extent.clone();
    frame.content.width = frame.extent.width;
    frame.content.height = frame.extent.height;
    crate::generated::ExploreImageMetadata::fixture(control, frame)
}

pub(crate) fn annotation_offer(
    control: &crate::generated::AnnotationSnapshot,
    revision: u64,
) -> crate::presentation_surface::Surface {
    let frame = visual_frame(PresentationSourceKind::Annotation, revision);
    let image = crate::generated::AnnotationImageMetadata::fixture(control, frame.clone());
    product_surface(
        &frame,
        crate::presentation_surface::metadata::encode_product(
            crate::generated::ApplicationSystem::Annotation,
            image,
        ),
        None,
        revision,
    )
}
