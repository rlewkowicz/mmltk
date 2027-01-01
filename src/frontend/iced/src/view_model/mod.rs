/// Reduces document snapshots, candidate replies and save outcomes.
mod annotation;
/// Derives action eligibility from native state and unsettled requests.
mod availability;
/// Maintains dataset browsing, export and upscale presentation state.
mod explore;
/// Matches picker updates to their initiating field or artifact.
mod file_dialog;
/// Resolves model input compatibility and preparation state for each workflow.
mod model_selection;
pub mod notices;
/// Registers correlated intents and checks conflicts and duplicate replies.
mod pending;
/// Coordinates foreground frame selection, drawable state and recovery refresh.
mod presentation;
/// Merges snapshots, events and replies while enforcing revision consistency.
mod reduction;
/// Projects settings and system information and checks device availability.
mod settings;
#[cfg(test)]
pub(crate) mod test_support;
/// Tracks workflow execution, continuation, history and pending start preparation.
mod workflow;

#[cfg(test)]
use crate::generated::VisualExtent;

/// Exposes the generated application endpoint vocabulary to model consumers.
pub use crate::generated::ApplicationIntentEndpoint;
pub use annotation::AnnotationModel;
pub use explore::{ExploreModel, ExplorePresentationState};
pub use file_dialog::DialogContext;
pub use model_selection::ModelSelectionState;
pub(crate) use model_selection::{
    ModelSettingsProjection, model_artifact_dialog, model_settings_projection,
};
pub(crate) use pending::{AcceptedIntent, IntentRegistration};
pub(crate) use presentation::{GalleryPresentation, LiveDraw};
use reduction::{
    Observation, merge_compute_snapshot, merge_live_snapshot, merge_model_snapshot,
    merge_observation, merge_presentation_snapshot,
};
#[cfg(test)]
pub(crate) use settings::settings_constraint_bounds;
pub(crate) use settings::{missing_gpu_ordinals, preference_ranges, selected_gpu_ordinals};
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

/// Bounds the number of outstanding correlated requests retained by the client.
const MAX_PENDING_INTENTS: usize = 64;

/// Identifies the transport stage that controls permission to submit application actions.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConnectionState {
    /// Waits for the initial socket connection.
    Connecting,
    /// Has a connection handle and awaits the initial native projections.
    AwaitingBootstrap,
    /// Allows normal operations after bootstrap has installed state.
    Connected,
    /// Waits for another connection after losing the previous peer.
    Reconnecting,
}

impl ConnectionState {
    /// Return a stable display label for the current connection stage.
    pub const fn label(self) -> &'static str {
        match self {
            Self::Connecting => "Connecting",
            Self::AwaitingBootstrap => "Awaiting bootstrap",
            Self::Connected => "Connected",
            Self::Reconnecting => "Reconnecting",
        }
    }
}

/// Retains the expected endpoint and context until a correlated reply settles.
#[derive(Debug, Clone)]
struct PendingRequest {
    /// Identifies the only endpoint allowed to settle this request.
    endpoint: ApplicationIntentEndpoint,
    /// Keeps any destination or model receipt needed during reply reduction.
    detail: PendingDetail,
}

/// Preserves request-specific identity across asynchronous state changes.
#[derive(Debug, Clone)]
enum PendingDetail {
    /// Requires only endpoint and correlation to identify the response.
    None,
    /// Associates a pending picker request with its intended destination.
    FileDialog(
        /// Retains the initiating target even if the modal closes before the reply.
        FileDialogTarget,
    ),
    /// Binds model preparation to the settings used at submission.
    ModelSelect(
        /// Preserves projected selection and settings revision for validation.
        ModelSelectionReceipt,
    ),
    /// Marks a model cancellation request for preparation settlement.
    ModelStop,
}

/// Classifies local and native failures for notices and recovery.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum UiErrorKind {
    /// Indicates that a requested action or input is invalid.
    InvalidIntent,
    /// Reports an operation that conflicts with ongoing work.
    Busy,
    /// Identifies a service or resource that cannot currently be used.
    Unavailable,
    /// Reports a command that could not complete successfully.
    Failed,
    /// Identifies failure of the browser connection or output path.
    Transport,
    /// Flags inconsistent or malformed peer data.
    Protocol,
    /// Identifies a failure displaying or recovering visual output.
    Presentation,
}

/// Pairs a classified failure with a short heading and owned explanation.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct UiError {
    /// Selects the handling category for the reported problem.
    pub kind: UiErrorKind,
    /// Supplies the concise static notice heading.
    pub title: &'static str,
    /// Owns the diagnostic text for display and clipboard use.
    pub detail: String,
}

/// Groups font sizes resolved from application preferences.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Typography {
    /// Sets the size for primary interface copy.
    pub primary: f32,
    /// Sizes supporting labels and secondary descriptions.
    pub secondary: f32,
    /// Controls the size of fixed-width text.
    pub monospace: f32,
    /// Sets the font size for editable input values.
    pub text_input: f32,
}

impl UiError {
    /// Construct an invalid request notice from the supplied explanation.
    pub fn invalid(detail: impl Into<String>) -> Self {
        Self {
            kind: UiErrorKind::InvalidIntent,
            title: "Request unavailable",
            detail: detail.into(),
        }
    }

    /// Describe an operation blocked by work already in progress.
    pub fn busy(detail: impl Into<String>) -> Self {
        Self {
            kind: UiErrorKind::Busy,
            title: "Operation already running",
            detail: detail.into(),
        }
    }

    /// Wrap a connection diagnostic as a transport failure.
    pub fn transport(detail: impl Into<String>) -> Self {
        Self {
            kind: UiErrorKind::Transport,
            title: "Connection interrupted",
            detail: detail.into(),
        }
    }

    /// Report inconsistent application data with a protocol heading.
    pub fn protocol(detail: impl Into<String>) -> Self {
        Self {
            kind: UiErrorKind::Protocol,
            title: "Protocol error",
            detail: detail.into(),
        }
    }

    /// Classify a visual output diagnostic for presentation notices.
    pub fn presentation(detail: impl Into<String>) -> Self {
        Self {
            kind: UiErrorKind::Presentation,
            title: "Presentation unavailable",
            detail: detail.into(),
        }
    }
}

impl From<ApplicationError> for UiError {
    /// Convert a native error category to a UI kind and heading while retaining detail.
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

/// Owns the client's installed projections, outstanding requests and local presentation choices.
#[derive(Debug, Clone)]
pub struct ApplicationModel {
    /// Gates work according to the current peer lifecycle.
    pub connection: ConnectionState,
    /// Retains native settings, constraints and the available device inventory.
    pub settings_snapshot: Option<SettingsUiState>,
    /// Holds the latest revision of host setup information.
    pub system_info: Option<crate::generated::SystemInfo>,
    /// Tracks the active picker or its most recent terminal state.
    pub file_dialog: Option<FileDialogSnapshot>,
    /// Holds the native presentation projection for matching visible frames.
    pub presentation: Option<PresentationState>,
    /// Describes model preparation and its latest outcome.
    pub model_snapshot: Option<ModelUiState>,
    /// Stores the accepted capture state for the Live workspace.
    pub live_snapshot: Option<LiveSnapshot>,
    /// Holds completed catalog pages for rendering Live choices.
    pub live_catalog_rows: Vec<crate::generated::LiveCatalogPage>,
    /// Tracks the continuation position for the next Live catalog request.
    pub(super) live_catalog_cursor: Option<crate::generated::LiveCatalogCursor>,
    /// Assembles an incomplete Live catalog row across page responses.
    live_catalog_partial: Option<crate::generated::LiveCatalogPage>,
    /// Marks the catalog position already submitted to prevent duplicate fetches.
    live_catalog_requested: Option<crate::generated::LiveCatalogCursor>,
    /// Defers Live telemetry until its owning capture state arrives.
    pub(super) waiting_live_telemetry: Option<crate::generated::LiveTelemetry>,
    /// Retains a collection update awaiting the corresponding Live state.
    pub(super) waiting_live_collection: Option<crate::generated::LiveCollectionState>,
    /// Caches video capture inventory with its refresh status.
    pub live_video_devices: Option<crate::generated::LiveVideoDevicesChanged>,
    /// Tracks prediction execution and source inspection.
    pub predict_snapshot: Option<PredictSnapshot>,
    /// Retains the full prediction progress baseline across partial observations.
    predict_full_progress: Option<crate::generated::PredictProgressState>,
    /// Identifies the upscale desired by the viewer.
    pub requested_upscale: Option<crate::generated::UpscaleRequest>,
    /// Records the upscale request dispatched to the native owner.
    pub sent_upscale: Option<crate::generated::UpscaleRequest>,
    /// Keeps the accepted upscale generation and its outcome.
    pub upscale_snapshot: Option<UpscaleSnapshot>,
    /// Holds workflow projections and any launch in preparation.
    pub workflow: WorkflowModel,
    /// Combines dataset state with queued viewer navigation.
    pub explore: ExploreModel,
    /// Maintains document, candidate and save state for the annotation workspace.
    pub annotation: AnnotationModel,
    /// Retains user-visible failures and warnings across projection updates.
    pub notices: notices::NoticeStore,
    /// Supplies horizontal window extent for viewport requests.
    pub window_width: u32,
    /// Supplies vertical window extent for viewport requests.
    pub window_height: u32,
    /// Converts window measurements between logical and physical units.
    pub scale_factor: f64,
    /// Pins a file selection destination for the active picker.
    dialog_context: Option<DialogContext>,
    /// Indexes unsettled requests by correlation for reply validation.
    pending: BTreeMap<u64, PendingRequest>,
    /// Supplies the next candidate identity for request registration.
    next_correlation: u64,
    /// Retains recent correlations and fingerprints for replay checks.
    settled_replies: std::collections::VecDeque<(u64, u64)>,
    /// Tracks foreground selection and which visual requests have already been sent.
    presentation_model: presentation::PresentationModel,
}

impl Default for ApplicationModel {
    /// Initialize the client before bootstrap with no installed projections or outstanding
    /// requests.
    fn default() -> Self {
        Self {
            connection: ConnectionState::Connecting,
            settings_snapshot: None,
            system_info: None,
            file_dialog: None,
            presentation: None,
            model_snapshot: None,
            live_snapshot: None,
            live_catalog_rows: Vec::new(),
            live_catalog_cursor: None,
            live_catalog_partial: None,
            live_catalog_requested: None,
            waiting_live_collection: None,
            waiting_live_telemetry: None,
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
    /// Resolve four interface font sizes with startup defaults when settings are absent.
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
    /// Record a local notice under the supplied origin.
    pub fn report_error(&mut self, origin: notices::Origin, error: UiError) {
        self.notices.local(origin, error);
    }

    /// A new attempt or successful admission rearms only this action's episode.
    pub fn begin_admission(&mut self, endpoint: ApplicationIntentEndpoint) {
        self.notices
            .clear_condition(notices::Origin::Admission(endpoint));
    }

    /// Route transport and protocol failures globally and other rejections to the initiating
    /// action.
    pub fn report_admission_error(&mut self, endpoint: ApplicationIntentEndpoint, error: UiError) {
        let origin = match error.kind {
            UiErrorKind::Transport => notices::Origin::Transport,
            UiErrorKind::Protocol => notices::Origin::Protocol,
            _ => notices::Origin::Admission(endpoint),
        };
        self.report_error(origin, error);
    }
}
