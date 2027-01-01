//! Session inspection and explicitly requested setup share the Settings owner.
use super::settings::{EditCadence, EditSchedule, SettingsModel};
use super::shared::source_transfer::TransferOptions;
use crate::fluent_theme::Element;
use crate::generated::{
    self, ApplicationIntentEndpoint, CaptureTransport, DesktopTransport, FeatureId, SetupAction,
    SourceChannels, SourceTransfer, WorkflowSettingsField,
};
use crate::view_model::ApplicationModel;

/// Scroll target for the system information panel.
pub const SCROLL_ID: &str = "system_info.scroll";

/// Reports an explicit setup request, a preference edit or panel dismissal.
#[derive(Debug, Clone)]
pub enum Message {
    /// Request a setup action selected by the user.
    Setup(
        /// Native setup operation to submit through settings.
        SetupAction,
    ),
    /// Change one of the transfer or capture choices.
    Edit(
        /// Workflow-specific preference change initiated from system information.
        Edit,
    ),
    /// Dismiss system information and return to the underlying surface.
    Close,
}

/// Identifies the native setting affected by a system information control.
#[derive(Debug, Clone, Copy)]
pub enum Edit {
    /// Change the loading transfer mode for one workflow.
    Source(
        /// Feature that owns the loading preference.
        FeatureId,
        /// Transfer method requested for its source data.
        SourceTransfer,
    ),
    /// Select the camera capture transport.
    Camera(
        /// New Live video device transport preference.
        CaptureTransport,
    ),
    /// Choose how desktop frames reach Live.
    Desktop(
        /// New desktop transfer preference including automatic selection.
        DesktopTransport,
    ),
    /// Select the clean capture channel arrangement.
    Order(
        /// Requested source channel order for clean frames.
        SourceChannels,
    ),
}

/// Delegate loading changes to the workflow and submit capture edits immediately, failing without
/// the required settings.
pub fn apply(state: &mut SettingsModel, edit: Edit) -> Result<EditSchedule, String> {
    if let Edit::Source(feature, value) = edit {
        return super::workflow::loading::update(
            feature,
            state,
            super::workflow::loading::Message::TransferChoose(feature, value),
        );
    }
    let fields = state
        .draft
        .as_ref()
        .and_then(|draft| generated::capture_binding(FeatureId::Live, draft))
        .ok_or_else(|| "Live capture settings are unavailable".to_owned())?;
    state.edit(EditCadence::Immediate, |draft| match edit {
        Edit::Camera(value) => (fields.camera.edit)(draft, value),
        Edit::Desktop(value) => (fields.desktop.edit)(draft, value),
        Edit::Order(value) => (fields.cleanorder.edit)(draft, value),
        Edit::Source(..) => unreachable!(),
    })
}

/// Combines host capability, setup availability, transfer preferences and worker placement.
pub(crate) struct SystemInspection<'a> {
    /// Whether dismissal of system information is available.
    pub(crate) close: bool,
    /// Whether a settings setup request awaits completion.
    pub(crate) pending: bool,
    /// Host information when a system snapshot has arrived.
    pub(crate) host: Option<Host<'a>>,
    /// Training draft's dataset compilation output choices.
    pub(crate) output: Option<&'a generated::CompileOutputOptions>,
    /// Per-workflow transfer settings available for inspection.
    pub(crate) loading: Loading<'a>,
    /// Live capture choices resolved from the draft.
    pub(crate) capture: Option<Capture>,
    /// Whether capture bindings exist and Live permits settings edits.
    pub(crate) capture_editable: bool,
    /// Borrowed Live snapshot describing current capture.
    pub(crate) live: Option<&'a generated::LiveSnapshot>,
    /// Current desktop transfer caption when reported by capture.
    pub(crate) desktop_transfer: Option<&'static str>,
    /// Planned training batch distribution from installed settings.
    pub(crate) start: Option<&'a generated::TrainingBatchDistribution>,
    /// Actual worker and device batches when training admission facts match.
    pub(crate) admitted: Option<Placement<'a>>,
}

impl crate::studio::Global for SystemInspection<'_> {}

/// Presents host capabilities with associated CUDA devices and compiled readers.
pub(crate) struct Host<'a> {
    /// Borrowed native system information.
    pub(crate) info: &'a generated::SystemInfo,
    /// Total slots across devices, using the reported per-device count.
    pub(crate) slots: usize,
    /// DMA capabilities associated with discovered CUDA device names.
    pub(crate) devices: Devices<'a>,
    /// Compiled data routes with duplicate identities distinguished.
    pub(crate) readers: Readers<'a>,
}

/// Joins indexed DMA capabilities to optional CUDA device metadata.
pub(crate) struct Devices<'a> {
    /// Per-device DMA facts in ordinal order.
    storage: &'a [generated::DmaCapability],
    /// CUDA inventory supplying names by ordinal.
    available: &'a [generated::CudaDeviceFact],
}

/// Presents one device's transfer capabilities and optional name.
pub(crate) struct Device<'a> {
    /// Zero-based storage capability index used as the device ordinal.
    pub(crate) index: usize,
    /// CUDA device name when the ordinal resolves.
    pub(crate) name: Option<&'a str>,
    /// DMA capability record borrowed for this device.
    pub(crate) facts: &'a generated::DmaCapability,
}

impl Devices<'_> {
    /// Yield one row per DMA capability even without matching CUDA inventory.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Device<'_>> {
        self.storage.iter().enumerate().map(|(index, facts)| {
            let name = self
                .available
                .iter()
                .find(|fact| fact.ordinal == index as i32)
                .map(|fact| fact.name.as_str());
            Device { index, name, facts }
        })
    }
}

/// Distinguishes repeated compiled reader routes in the rendered list.
pub(crate) struct Readers<'a>(
    /// Native compiled reader routes in reporting order.
    &'a [generated::CompiledRoute],
);

/// Identifies one occurrence of a device and rank route.
pub(crate) struct Reader<'a> {
    /// Borrowed compiled route supplying device and rank.
    pub(crate) route: &'a generated::CompiledRoute,
    /// Zero-based occurrence among routes with the same device and rank.
    pub(crate) occurrence: usize,
}

impl Readers<'_> {
    /// Enumerate compiled reader routes with stable occurrence numbers per repeated identity.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Reader<'_>> {
        crate::studio::keyed::occurrences(self.0, |route| (route.device, route.rank))
            .map(|(route, occurrence)| Reader { route, occurrence })
    }
}

/// Resolves loading controls from available workflow settings.
pub(crate) struct Loading<'a> {
    /// Application state supplying edit permissions for each workflow.
    model: &'a ApplicationModel,
    /// Draft used to find applicable native loading bindings.
    draft: Option<&'a generated::GuiSettingsState>,
}

/// Pairs a workflow's existing preference with its current transfer choices.
pub(crate) struct LoadingSettings {
    /// Transfer preference retained separately from the workflow’s current source transfer choice.
    pub(crate) preference: SourceTransfer,
    /// Editable source transfer choices for this workflow.
    pub(crate) options: TransferOptions,
}

impl Loading<'_> {
    /// Yield Explore first and other workflows in native order when their loading bindings exist.
    pub(crate) fn iter(&self) -> impl Iterator<Item = LoadingSettings> {
        // Start with Explore, then follow the native order of every other
        // workflow with loading settings. The bindings decide applicability.
        std::iter::once(FeatureId::Explore)
            .chain(
                generated::FEATURE_ID_VALUES
                    .iter()
                    .copied()
                    .filter(|id| *id != FeatureId::Explore),
            )
            .filter_map(|feature| {
                let fields = generated::data_loading_binding(feature, self.draft?)?;
                let enabled = self.model.workflow_settings_edit_available(feature);
                Some(LoadingSettings {
                    preference: fields.legacypreference.value,
                    options: TransferOptions::new(feature, &fields.sourcetransfer, enabled, false),
                })
            })
    }
}

/// Collects camera, desktop and clean channel options for Live.
pub(crate) struct Capture {
    /// Transport choices for camera capture.
    pub(crate) camera: Choices<CaptureTransport>,
    /// Transport choices for desktop frames.
    pub(crate) desktop: Choices<DesktopTransport>,
    /// Permitted channel orders for clean capture.
    pub(crate) order: Choices<SourceChannels>,
}

/// Associates a native capture field with typed selection actions.
#[derive(Clone, Copy)]
pub(crate) struct Choices<T: 'static> {
    /// Stable settings identity of this capture preference.
    pub(crate) field: u64,
    /// Draft value used to mark the selected option.
    pub(crate) current: T,
    /// Allowed options borrowed in native order.
    values: &'static [T],
    /// Constructor converting each option to its settings operation.
    edit: fn(T) -> Edit,
}

/// Presents one capture option with the edit it would trigger.
pub(crate) struct Choice<T> {
    /// Native choice represented by this option.
    pub(crate) value: T,
    /// Settings action sent on selection.
    pub(crate) operation: Edit,
    /// Whether this is the automatic desktop option that prioritizes DMA.
    pub(crate) dma_first: bool,
}

impl<T: Copy> Choices<T> {
    /// Bind an ordered option list and edit constructor to a workflow field.
    fn new(field: WorkflowSettingsField<T>, values: &'static [T], edit: fn(T) -> Edit) -> Self {
        Self {
            field: field.constraint.stable_field_id,
            current: field.value,
            values,
            edit,
        }
    }

    /// Yield capture options paired with edits, marking automatic desktop transfer.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Choice<T>> {
        self.values.iter().map(|&value| {
            let operation = (self.edit)(value);
            Choice {
                value,
                operation,
                dma_first: matches!(operation, Edit::Desktop(DesktopTransport::Auto)),
            }
        })
    }
}

/// Shows admitted training batch distribution across cards and workers.
pub(crate) struct Placement<'a> {
    /// Image counts assigned to each device.
    pub(crate) card_batches: &'a [i32],
    /// Admitted workers in execution plan order.
    workers: &'a [generated::TrainingWorker],
    /// Image counts assigned in worker rank order.
    batches: &'a [i32],
}

/// Pairs one admitted worker with its batch allocation.
pub(crate) struct Assignment<'a> {
    /// Worker borrowed from the execution plan.
    pub(crate) worker: &'a generated::TrainingWorker,
    /// Number of images assigned to this worker.
    pub(crate) batch: i32,
}

impl Placement<'_> {
    /// Pair workers and rank counts in order up to the shorter list.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Assignment<'_>> {
        self.workers
            .iter()
            .zip(self.batches)
            .map(|(worker, &batch)| Assignment { worker, batch })
    }
}

impl<'a> SystemInspection<'a> {
    /// Gather optional host and training facts alongside draft controls and setup state.
    fn new(model: &'a ApplicationModel, settings: &'a SettingsModel) -> Self {
        let snapshot = model.settings_snapshot.as_ref();
        let draft = settings.draft.as_ref();
        let host = model.system_info.as_ref().map(|info| Host {
            info,
            slots: info.devices.len() * info.slotcount as usize,
            devices: Devices {
                storage: &info.devices,
                available: snapshot.map_or(&[][..], |state| state.cudadevices.as_slice()),
            },
            readers: Readers(&info.readers),
        });
        let capture = draft
            .and_then(|draft| generated::capture_binding(FeatureId::Live, draft))
            .map(|fields| Capture {
                camera: Choices::new(
                    fields.camera,
                    generated::CAPTURE_TRANSPORT_VALUES,
                    Edit::Camera,
                ),
                desktop: Choices::new(
                    fields.desktop,
                    generated::DESKTOP_TRANSPORT_VALUES,
                    Edit::Desktop,
                ),
                order: Choices::new(
                    fields.cleanorder,
                    generated::CLEAN_CAPTURE_ORDERS,
                    Edit::Order,
                ),
            });
        let admitted =
            super::workflow::fields::admitted_training(model, settings).map(|facts| Placement {
                card_batches: &facts.cardbatches,
                workers: &facts.workerplan,
                batches: &facts.rankbatches,
            });
        Self {
            close: true,
            pending: model.has_pending(ApplicationIntentEndpoint::SettingsSetup),
            host,
            output: draft.map(|state| &state.workflows.train.compileoutput),
            loading: Loading { model, draft },
            capture_editable: capture.is_some()
                && model.workflow_settings_edit_available(FeatureId::Live),
            capture,
            live: model.live_snapshot.as_ref(),
            desktop_transfer: model
                .live_snapshot
                .as_ref()
                .and_then(|live| live.capture.desktop_transfer_label()),
            start: snapshot.map(|state| &state.trainingbatchdistribution),
            admitted,
        }
    }
}

/// Render system information and route setup, transfer and dismissal input through the settings
/// surface.
pub fn view<'a>(model: &'a ApplicationModel, settings: &'a SettingsModel) -> Element<'a, Message> {
    use crate::studio::system_info as site;
    let session = SystemInspection::new(model, settings);
    site::view(&site::State::default(), &session).map(|action| match action {
        site::Action::SessionClose => Message::Close,
        site::Action::SessionSetup(action) => Message::Setup(action),
        site::Action::SessionEdit(edit) => Message::Edit(edit),
        site::Action::LoadingOptionsChoose(feature, value) => {
            Message::Edit(Edit::Source(feature, value))
        }
    })
}
