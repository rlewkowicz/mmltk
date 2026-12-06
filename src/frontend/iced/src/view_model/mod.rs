mod annotation;
mod availability;
mod explore;
mod model_selection;
pub mod notices;
mod pending;
mod presentation;
mod reduction;
mod settings;
#[cfg(test)]
pub(crate) mod test_support;
mod workflow;

#[cfg(test)]
use crate::generated::VisualExtent;
#[cfg(test)]
pub(crate) use reduction::invalid_visual_frame;

pub use crate::generated::ApplicationIntentEndpoint;
pub use annotation::AnnotationModel;
pub use explore::{ExploreModel, ExplorePresentationState};
pub(crate) use model_selection::{ModelSettingsProjection, model_settings_projection};
pub(crate) use presentation::{GalleryPresentation, LiveDraw};
use reduction::{
    Observation, merge_compute_snapshot, merge_dialog_snapshot, merge_live_snapshot,
    merge_model_snapshot, merge_observation, merge_presentation_snapshot,
};
pub(crate) use settings::{selected_gpu_ordinals, settings_constraint_bounds};
pub use workflow::{
    CheckpointCapability, ContinuationMode, HistoryLoad, ModelSelectionReceipt, PendingStart,
    StartInputs, StartPreparation, WorkflowModel,
};

use std::collections::BTreeMap;

use crate::generated::{
    ApplicationErrorCategory, ApplicationEvent, ApplicationReply, ApplicationSnapshot,
    ComputeOperationOutcome, ComputeUiState, FeatureId, FileDialogFact, FileDialogSnapshot,
    FileDialogTarget, GuiSettingsState, LiveSnapshot, ModelSelection, ModelSelectionOutcome,
    ModelSelectionSource, ModelUiState, PredictSnapshot, PresentationSourceIdentity,
    PresentationSourceKind, PresentationState, SettingsUiState, UpscaleSnapshot, VisualFrame,
};
use crate::protocol::ApplicationError;

const MAX_PENDING_INTENTS: usize = 64;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConnectionState {
    Connecting,
    AwaitingBootstrap,
    Connected,
    Reconnecting,
}

impl ConnectionState {
    pub const fn label(self) -> &'static str {
        match self {
            Self::Connecting => "Connecting",
            Self::AwaitingBootstrap => "Awaiting bootstrap",
            Self::Connected => "Connected",
            Self::Reconnecting => "Reconnecting",
        }
    }
}

#[derive(Debug, Clone)]
struct PendingRequest {
    endpoint: ApplicationIntentEndpoint,
    detail: PendingDetail,
}

#[derive(Debug, Clone)]
enum PendingDetail {
    None,
    FileDialog(FileDialogTarget),
    ModelSelect(ModelSelectionReceipt),
    ModelStop(FeatureId),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum UiErrorKind {
    InvalidIntent,
    Busy,
    Unavailable,
    Failed,
    Transport,
    Protocol,
    Presentation,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct UiError {
    pub kind: UiErrorKind,
    pub title: &'static str,
    pub detail: String,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Typography {
    pub primary: f32,
    pub secondary: f32,
    pub monospace: f32,
    pub text_input: f32,
}

impl UiError {
    pub fn invalid(detail: impl Into<String>) -> Self {
        Self {
            kind: UiErrorKind::InvalidIntent,
            title: "Request unavailable",
            detail: detail.into(),
        }
    }

    pub fn busy(detail: impl Into<String>) -> Self {
        Self {
            kind: UiErrorKind::Busy,
            title: "Operation already running",
            detail: detail.into(),
        }
    }

    pub fn transport(detail: impl Into<String>) -> Self {
        Self {
            kind: UiErrorKind::Transport,
            title: "Connection interrupted",
            detail: detail.into(),
        }
    }

    pub fn protocol(detail: impl Into<String>) -> Self {
        Self {
            kind: UiErrorKind::Protocol,
            title: "Protocol error",
            detail: detail.into(),
        }
    }

    pub fn presentation(detail: impl Into<String>) -> Self {
        Self {
            kind: UiErrorKind::Presentation,
            title: "Presentation unavailable",
            detail: detail.into(),
        }
    }
}

impl From<ApplicationError> for UiError {
    fn from(error: ApplicationError) -> Self {
        let (kind, title) = match error.category {
            ApplicationErrorCategory::InvalidIntent => {
                (UiErrorKind::InvalidIntent, "Request rejected")
            }
            ApplicationErrorCategory::Busy => (UiErrorKind::Busy, "Operation already running"),
            ApplicationErrorCategory::Unavailable => {
                (UiErrorKind::Unavailable, "Service unavailable")
            }
            ApplicationErrorCategory::Failed => (UiErrorKind::Failed, "Operation failed"),
        };
        Self {
            kind,
            title,
            detail: error.detail,
        }
    }
}

#[derive(Debug, Clone)]
pub struct ApplicationModel {
    pub connection: ConnectionState,
    pub settings_snapshot: Option<SettingsUiState>,
    pub file_dialog: Option<FileDialogSnapshot>,
    pub presentation: Option<PresentationState>,
    pub model_snapshot: Option<ModelUiState>,
    pub live_snapshot: Option<LiveSnapshot>,
    pub live_catalog_rows: Vec<crate::generated::LiveCatalogPage>,
    pub(super) live_catalog_cursor: Option<crate::generated::LiveCatalogCursor>,
    live_catalog_partial: Option<crate::generated::LiveCatalogPage>,
    live_catalog_requested: Option<crate::generated::LiveCatalogCursor>,
    pub(super) waiting_live_collection: Option<crate::generated::LiveCollectionState>,
    pub(super) waiting_live_frame: Option<crate::generated::LiveFrameCompleted>,
    pub live_video_devices: Option<crate::generated::LiveVideoDevicesChanged>,
    pub predict_snapshot: Option<PredictSnapshot>,
    predict_full_progress: Option<crate::generated::PredictProgressState>,
    pub requested_upscale: Option<crate::generated::UpscaleRequest>,
    pub sent_upscale: Option<crate::generated::UpscaleRequest>,
    pub upscale_snapshot: Option<UpscaleSnapshot>,
    pub workflow: WorkflowModel,
    pub explore: ExploreModel,
    pub annotation: AnnotationModel,
    pub notices: notices::NoticeStore,
    pub window_width: u32,
    pub window_height: u32,
    pub scale_factor: f64,
    dialog_context: Option<DialogContext>,
    pending: BTreeMap<u64, PendingRequest>,
    next_correlation: u64,
    settled_replies: std::collections::VecDeque<(u64, u64)>,
    presentation_model: presentation::PresentationModel,
}

#[derive(Debug, Clone)]
pub struct DialogContext {
    pub target: FileDialogTarget,
    pub title: &'static str,
}

fn dialog_target_stable_id(target: &FileDialogTarget) -> u64 {
    match target {
        FileDialogTarget::SettingsFieldTarget(value) => value.stableid,
        FileDialogTarget::ModelArtifactTarget(value) => value.stableid,
    }
}

impl Default for ApplicationModel {
    fn default() -> Self {
        Self {
            connection: ConnectionState::Connecting,
            settings_snapshot: None,
            file_dialog: None,
            presentation: None,
            model_snapshot: None,
            live_snapshot: None,
            live_catalog_rows: Vec::new(),
            live_catalog_cursor: None,
            live_catalog_partial: None,
            live_catalog_requested: None,
            waiting_live_collection: None,
            waiting_live_frame: None,
            live_video_devices: None,
            predict_snapshot: None,
            predict_full_progress: None,
            upscale_snapshot: None,
            requested_upscale: None,
            sent_upscale: None,
            workflow: WorkflowModel::default(),
            explore: ExploreModel::default(),
            annotation: AnnotationModel::default(),
            notices: notices::NoticeStore::default(),
            window_width: 0,
            window_height: 0,
            scale_factor: 1.0,
            dialog_context: None,
            pending: BTreeMap::new(),
            next_correlation: 1,
            settled_replies: std::collections::VecDeque::with_capacity(MAX_PENDING_INTENTS),
            presentation_model: presentation::PresentationModel::default(),
        }
    }
}

impl ApplicationModel {
    pub fn typography(&self) -> Typography {
        let ui = self
            .settings_snapshot
            .as_ref()
            .map(|snapshot| &snapshot.settingsstate.ui);
        Typography {
            primary: ui.map_or(14.0, |value| value.fontsize),
            secondary: ui.map_or(12.0, |value| value.secondaryfontsize),
            monospace: ui.map_or(12.0, |value| value.monofontsize),
            text_input: ui.map_or(13.0, |value| value.textinputfontsize),
        }
    }
}

impl ApplicationModel {
    pub fn report_error(&mut self, origin: notices::Origin, error: UiError) {
        self.notices.local(origin, error);
    }

    /// A new attempt or successful admission rearms only this action's episode.
    pub fn begin_admission(&mut self, endpoint: ApplicationIntentEndpoint) {
        self.notices
            .clear_condition(notices::Origin::Admission(endpoint));
    }

    pub fn report_admission_error(&mut self, endpoint: ApplicationIntentEndpoint, error: UiError) {
        let origin = match error.kind {
            UiErrorKind::Transport => notices::Origin::Transport,
            UiErrorKind::Protocol => notices::Origin::Protocol,
            _ => notices::Origin::Admission(endpoint),
        };
        self.report_error(origin, error);
    }
}
