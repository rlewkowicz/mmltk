//! Session inspection and explicitly requested setup share the Settings owner.
use super::settings::{EditCadence, EditSchedule, SettingsModel};
use super::shared::source_transfer::TransferOptions;
use crate::fluent_theme::Element;
use crate::generated::{
    self, ApplicationIntentEndpoint, CaptureTransport, DesktopTransport, FeatureId, SetupAction,
    SourceChannels, SourceTransfer, WorkflowSettingsField,
};
use crate::view_model::ApplicationModel;

pub const SCROLL_ID: &str = "system_info.scroll";

#[derive(Debug, Clone)]
pub enum Message {
    Setup(SetupAction),
    Edit(Edit),
    Close,
}

#[derive(Debug, Clone, Copy)]
pub enum Edit {
    Source(FeatureId, SourceTransfer),
    Camera(CaptureTransport),
    Desktop(DesktopTransport),
    Order(SourceChannels),
}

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

pub(crate) struct SystemInspection<'a> {
    pub(crate) close: bool,
    pub(crate) pending: bool,
    pub(crate) host: Option<Host<'a>>,
    pub(crate) output: Option<&'a generated::CompileOutputOptions>,
    pub(crate) loading: Loading<'a>,
    pub(crate) capture: Option<Capture>,
    pub(crate) capture_editable: bool,
    pub(crate) live: Option<&'a generated::LiveSnapshot>,
    pub(crate) start: Option<&'a generated::TrainingBatchDistribution>,
    pub(crate) admitted: Option<Placement<'a>>,
}

impl crate::studio::Global for SystemInspection<'_> {}

pub(crate) struct Host<'a> {
    pub(crate) info: &'a generated::SystemInfo,
    pub(crate) slots: usize,
    pub(crate) devices: Devices<'a>,
    pub(crate) readers: Readers<'a>,
}

pub(crate) struct Devices<'a> {
    storage: &'a [generated::DmaCapability],
    available: &'a [generated::CudaDeviceFact],
}

pub(crate) struct Device<'a> {
    pub(crate) index: usize,
    pub(crate) name: Option<&'a str>,
    pub(crate) facts: &'a generated::DmaCapability,
}

impl Devices<'_> {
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

pub(crate) struct Readers<'a>(&'a [generated::CompiledRoute]);

pub(crate) struct Reader<'a> {
    pub(crate) route: &'a generated::CompiledRoute,
    pub(crate) occurrence: usize,
}

impl Readers<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = Reader<'_>> {
        crate::studio::keyed::occurrences(self.0, |route| (route.device, route.rank))
            .map(|(route, occurrence)| Reader { route, occurrence })
    }
}

pub(crate) struct Loading<'a> {
    model: &'a ApplicationModel,
    draft: Option<&'a generated::GuiSettingsState>,
}

pub(crate) struct LoadingSettings {
    pub(crate) preference: SourceTransfer,
    pub(crate) options: TransferOptions,
}

impl Loading<'_> {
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

pub(crate) struct Capture {
    pub(crate) camera: Choices<CaptureTransport>,
    pub(crate) desktop: Choices<DesktopTransport>,
    pub(crate) order: Choices<SourceChannels>,
}

#[derive(Clone, Copy)]
pub(crate) struct Choices<T: 'static> {
    pub(crate) field: u64,
    pub(crate) current: T,
    values: &'static [T],
    edit: fn(T) -> Edit,
}

pub(crate) struct Choice<T> {
    pub(crate) value: T,
    pub(crate) operation: Edit,
}

impl<T: Copy> Choices<T> {
    fn new(field: WorkflowSettingsField<T>, values: &'static [T], edit: fn(T) -> Edit) -> Self {
        Self {
            field: field.constraint.stable_field_id,
            current: field.value,
            values,
            edit,
        }
    }

    pub(crate) fn iter(&self) -> impl Iterator<Item = Choice<T>> {
        self.values.iter().map(|&value| Choice {
            value,
            operation: (self.edit)(value),
        })
    }
}

pub(crate) struct Placement<'a> {
    pub(crate) card_batches: &'a [i32],
    workers: &'a [generated::TrainingWorker],
    batches: &'a [i32],
}

pub(crate) struct Assignment<'a> {
    pub(crate) worker: &'a generated::TrainingWorker,
    pub(crate) batch: i32,
}

impl Placement<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = Assignment<'_>> {
        self.workers
            .iter()
            .zip(self.batches)
            .map(|(worker, &batch)| Assignment { worker, batch })
    }
}

impl<'a> SystemInspection<'a> {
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
            start: snapshot.map(|state| &state.trainingbatchdistribution),
            admitted,
        }
    }
}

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
