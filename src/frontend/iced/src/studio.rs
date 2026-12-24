//! Primitive boundary between compiled site markup and Iced. The generated
//! module references only typed capabilities, values, and ordinary widgets.
mod control;
mod dropdown;
mod element;
mod flow;
pub(crate) use flow::{intrinsic_measurement, layout_instant};
mod field;
mod inline;
pub(crate) mod keyed;
mod label;
pub(crate) mod layout;
pub(crate) mod local;
pub(crate) mod motion;
#[path = "../studio-compiler/src/layout.rs"]
mod reader;
mod style;
mod typography;
mod weights;

use crate::fluent_theme::Element;
use crate::generated::BenchmarkDatasetSource;
use crate::generated::EvaluationMetricKind;
use crate::generated::LiveCatalogCursor;
use crate::generated::UpscaleKernel;
use crate::generated::WorkspaceAspectRatio;
use crate::generated::settings_access::{
    Draft, ExploreDraft, ExportDraft, PredictDraft, TrainDraft, ValidateDraft, Workflow,
};
use crate::generated::{
    AnnotationColorChannel, AnnotationColorRangeMember, AnnotationHandleRole,
    AnnotationMaskApplication, AnnotationMaskCleanup, AnnotationSetupAction, AnnotationShape,
    AnnotationSidebarCommand, AnnotationSplineHandleMode, AnnotationTool, ClassReferenceDomain,
};
use crate::generated::{
    AssistColorMember, AssistConnectivity, AssistEdgeAlgorithm, AssistMorphology,
    AssistSeedOperation,
};
use crate::generated::{
    AssistMaskOperation, LiveAssistView, LiveClassKey, LiveCropRule, LiveRuleKind,
    LiveSpatialBinding, VisualRegion,
};
use crate::generated::{
    BenchmarkDatasetVariant, CoconutValidation, CompileBackend, CompileFormat, ImageResizeMode,
    RgbResizeMethod,
};
use crate::generated::{CalibrationSource, DeploymentPrecision, InferenceArtifactKind};
use crate::generated::{ComputePrecision, TrainingTransport};
use crate::generated::{DmaState, SetupAction, SetupPhase, SourceTransfer};
use crate::generated::{EvaluatedWeights, TrainingDeploymentStatus};
use crate::generated::{EvaluationPurpose, ProviderOfferIdentity, TrainingPhase};
use crate::generated::{
    ExploreDatasetSource, ExploreExportStatus, ExploreOrder, ExploreViewportOutcome,
};
use crate::generated::{FeatureId, ModelLicense, ModelSelectionSource};
use crate::generated::{FileDialogAction, FileDialogMode};
use crate::generated::{
    LiveCollectionPhase, LiveHoldPhase, LivePresentationStatus, LiveResizePreference,
    LiveSaveGeometryPhase, LiveSaveSize,
};
use crate::generated::{
    LiveModelPhase, LiveProfileName, LiveSource, SourceRate, VideoDeviceAvailability,
};
use crate::generated::{
    ModelTask, TrainAssignmentKind, TrainBalancing, TrainFinalPolicy, TrainLaneMode,
    TrainLrSchedulerKind, TrainMergeCadence, TrainOptimizerKind, TrainRecipeSettingsEdit,
    TrainingNormalization,
};
use crate::generated::{PredictionCompiledSampling, PredictionVideoSaving, SourceKind};
use crate::generated::{TrainingMetricSource, TrainingSelection};
use crate::integration_control::training_fixture::LaneFixture;
use crate::view::Shell;
use crate::view::annotation::{
    AnnotationProperties, AnnotationReview, AnnotationSetup, AnnotationTimeline, AnnotationToolbar,
};
use crate::view::aspect_ratio::AspectChoices;
use crate::view::diagnostics::DiagnosticFacts;
use crate::view::explore::{
    classes::ExploreClasses, dataset::ExploreDataset, detail::ExploreSource,
    details::ExploreDetails, gallery::ExploreGalleryTools, overlay::Message as OverlayMessage,
};
use crate::view::file_dialog::Picker;
use crate::view::image_viewer::UpscaleOptions;
use crate::view::live::{
    CropChoice, CropEdit, CropStrip, LiveClasses, LiveTools, Panel as LivePanel,
};
use crate::view::live::{LiveAssist, LiveAssistEdit, LiveRegions, LiveTargets, RegionEdit};
use crate::view::live::{
    LiveCapture, LiveEngine, LiveProfiles, LiveTracking, LiveWorkspace, Message as LiveMessage,
    VideoOptions,
};
use crate::view::live::{
    LiveRetention, LiveSamples, LiveTiming, SampleEdit, SampleWait, TimingOptions, TimingPreference,
};
use crate::view::metrics::{
    Chart, ChartControls, Group as ChartGroup, Message as MetricMessage, Selector as MetricSelector,
};
use crate::view::modal::Cover;
use crate::view::navigation::Navigation;
use crate::view::predict::output::PredictionSaving;
use crate::view::predict::{PredictionPlayback, PredictionPreview, PredictionSource};
use crate::view::settings::{Adjustment, EditCadence, Preferences, ResetConfirmation};
use crate::view::shared::deployment::Deployment;
use crate::view::shared::deployment::Message as DeploymentMessage;
use crate::view::shared::icons::Icon;
use crate::view::shared::image_assist::Message as AssistMessage;
use crate::view::shared::image_assist::{
    ClickTool, ImageAssist, RecipeEdit, ScalarActions, ScaleTarget,
};
use crate::view::shared::source_transfer::TransferOptions;
use crate::view::status::NoticeHeading;
use crate::view::system_info::{Edit as SystemEdit, SystemInspection};
use crate::view::train::advanced::TrainingForm;
use crate::view::train::dataset::progress::CompileProgress;
use crate::view::train::dataset::{CompileAction, DatasetControls};
use crate::view::train::output::TrainingOutput;
use crate::view::train::progress::TrainProgress;
use crate::view::train::{RemoteTraining, TrainContinuationState};
use crate::view::validate::ValidationInput;
use crate::view::validate::results::ValidationResults;
use crate::view::validate::samples::{SampleFit, ValidationControls};
use crate::view::workflow::PaneLayout;
use crate::view::workflow::fields::ResizeOptions;
use crate::view::workflow::gpu::Devices;
use crate::view::workflow::loading::Message as LoadingMessage;
use crate::view::workflow::model_card::StatusTone;
use crate::view::workflow::output::Message as OutputChange;
use crate::view::workflow::output::WorkflowOutput;
use crate::view::workflow::overlay_controls::OverlayOptions;
use crate::view::workflow::progress::Progress;
use crate::view::workflow::{PrimaryActivity as Activity, WorkflowAction};
use element::{button, div, div_with, hr, img, progress, span};
#[cfg(test)]
pub(crate) use field::radio_choice;
use field::*;
use iced::widget::scrollable::ScrollPosition;
use motion::{Animation, Easing, Keyframe};
use style::{FontRole, Paint, Style, Tag};
pub(crate) use weights::Weights;
use weights::{PresetCatalogEntry, enum_name};

include!(env!("MMLTK_STUDIO_PATH"));

pub(crate) trait Page {
    const FEATURE: FeatureId;
}
impl<W: Workflow> Page for Draft<'_, W> {
    const FEATURE: FeatureId = W::FEATURE;
}

pub(crate) trait Global {}
fn require_global<T: Global>(_: &T) {}

pub(crate) trait Identity {
    type Key;
    fn identity(&self) -> Self::Key;
}

fn join_nonempty(separator: &str, parts: &[&str]) -> String {
    let mut joined = String::new();
    for part in parts.iter().filter(|part| !part.is_empty()) {
        if !joined.is_empty() {
            joined.push_str(separator);
        }
        joined.push_str(part);
    }
    joined
}

pub(crate) fn id_segment(page: &FeatureId) -> &'static str {
    crate::view::navigation::stable_id(*page).trim_start_matches("navigation.")
}

type BatchFacts<'a> = Option<&'a crate::generated::ExecutionFacts>;

type OptionalChart = Option<Chart>;

/// Site paint expressions accept only typed presentation colors.
type OptionalColor = Option<iced::Color>;

fn data_paint(color: impl Into<OptionalColor>) -> Option<Paint> {
    color.into().map(Paint::dynamic)
}

struct Attrs<'a, Message> {
    style: Style,
    pointer: Option<layout::Pointer>,
    id: Option<String>,
    title: Option<String>,
    accessible_name: Option<String>,
    hint_for: Option<String>,
    focusable: bool,
    animate_resize: bool,
    opaque: bool,
    remember: Option<&'a ScrollPosition>,
    press: Option<Message>,
    escape: Option<Message>,
    dismiss: Option<Message>,
    handles_escape: bool,
    selected: bool,
    disabled: bool,
    #[allow(dead_code)] // Read by compiled :busy rules.
    busy: bool,
    #[allow(dead_code)] // Read by compiled :invalid rules.
    invalid: bool,
    cover: Option<(Cover, bool)>,
    return_focus: Option<String>,
    reveal: Option<bool>,
}

impl<Message> Default for Attrs<'_, Message> {
    fn default() -> Self {
        Self {
            style: Style::default(),
            pointer: None,
            id: None,
            title: None,
            accessible_name: None,
            hint_for: None,
            focusable: true,
            animate_resize: true,
            opaque: false,
            remember: None,
            press: None,
            escape: None,
            dismiss: None,
            handles_escape: false,
            selected: false,
            disabled: false,
            busy: false,
            invalid: false,
            cover: None,
            return_focus: None,
            reveal: None,
        }
    }
}

pub(crate) fn restore_focus<M>(target: String, scope: String) -> iced::Task<M> {
    use iced::advanced::widget::{Id, Operation, operation};

    struct RestoreFocus {
        scope: Id,
        target: Id,
        skip_scope: bool,
        outside_focused: bool,
    }
    impl Operation for RestoreFocus {
        fn container(&mut self, id: Option<&Id>, _: iced::Rectangle) {
            self.skip_scope = id == Some(&self.scope);
        }

        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation)) {
            if !std::mem::take(&mut self.skip_scope) && !self.outside_focused {
                visit(self);
            }
        }

        fn focusable(
            &mut self,
            _: Option<&Id>,
            _: iced::Rectangle,
            state: &mut dyn operation::Focusable,
        ) {
            self.outside_focused |= state.is_focused();
        }

        fn finish(&self) -> operation::Outcome<()> {
            // A retained control can take focus later in the same input batch.
            if self.outside_focused {
                return operation::Outcome::None;
            }
            operation::Outcome::Chain(Box::new(operation::scope(
                self.scope.clone(),
                operation::focusable::focus(self.target.clone()),
            )))
        }
    }

    iced_runtime::task::effect(iced_runtime::Action::widget(RestoreFocus {
        scope: scope.into(),
        target: target.into(),
        skip_scope: false,
        outside_focused: false,
    }))
}
