//! Session inspection and explicitly requested setup share the Settings owner.
use super::settings::{self, EditCadence, EditSchedule, SettingsModel};
use super::shared::{controls, source_transfer};
use crate::fluent_theme::Element;
use crate::generated::{
    self, ApplicationIntentEndpoint, CaptureTransport, DesktopTransport, DmaState, FeatureId,
    SetupAction, SetupPhase, SourceChannels, SourceTransfer, WorkflowSettingsField,
};
use crate::view_model::ApplicationModel;
use iced::widget::{column, container, row, scrollable, space, text};
use iced::{Center, Fill, Length};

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
            super::workflow::loading::Message::Transfer(value),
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

fn options<'a, T: Copy + std::fmt::Debug + PartialEq>(
    title: &'static str,
    field: WorkflowSettingsField<T>,
    values: &[T],
    edit: fn(T) -> Edit,
    enabled: bool,
) -> Element<'a, Message> {
    let mut grid = controls::grid(138.0, 3);
    for &value in values {
        grid = grid.push(controls::selected_cell(
            format!("{}.{value:?}", field.constraint.stable_field_id),
            text(format!("{value:?}")),
            field.value == value,
            enabled.then_some(Message::Edit(edit(value))),
        ));
    }
    column![text(title), grid].spacing(4).into()
}

fn heading(title: &str) -> iced::widget::Text<'_, crate::fluent_theme::Theme> {
    text(title).size(18).font(crate::fluent_theme::HEADING_FONT)
}

pub(crate) fn confirmation(state: DmaState) -> &'static str {
    match state {
        DmaState::Qualified => "confirmed for this presentation",
        DmaState::Revoked => "withdrawn or changed · verify again",
        DmaState::Refused => "refused",
        DmaState::CheckPending => "awaiting verification",
        DmaState::Installed | DmaState::Unavailable => "no current confirmation",
    }
}

fn next_action(info: &generated::SystemInfo) -> &'static str {
    if info.restored {
        if info.rebootrequired {
            "Reboot into stock to finish restoration."
        } else {
            "Stock boot selected. Capture needs a new verified trial."
        }
    } else if info.armedtrial {
        "The one-shot trial is armed. Reboot manually and verify the trial."
    } else if !info.installed {
        "Install the enrolled package before requesting a trial."
    } else if !info.runningtrial {
        "Arm the one-shot trial with the wrapper before rebooting manually."
    } else if !info.liveverified {
        "The trial is running. Select Verify trial before using DMA."
    } else if info.restartrequired {
        "Restart the application to load the verified exporter."
    } else if !info.applicationenrolled {
        "Enroll the reviewed application before verifying a Live run."
    } else {
        "Boot verified. Verify each capture route in this presentation session."
    }
}

pub fn view<'a>(model: &'a ApplicationModel, settings: &'a SettingsModel) -> Element<'a, Message> {
    let mut body = column![].spacing(10).padding([0, 6]);
    if let Some(info) = model.system_info.as_ref() {
        let busy = matches!(
            info.phase,
            SetupPhase::Checking
                | SetupPhase::WaitingForCapture
                | SetupPhase::Authorizing
                | SetupPhase::Running
        );
        let enabled = !model.has_pending(ApplicationIntentEndpoint::SettingsSetup);
        let mut actions = controls::grid(120.0, 4);
        for (action, label) in [
            (SetupAction::Check, "Check"),
            (SetupAction::Install, "Install"),
            (SetupAction::Verify, "Verify trial"),
            (SetupAction::Restore, "Restore stock"),
        ] {
            actions = actions.push(
                controls::action_cell(label, (enabled && !busy).then_some(Message::Setup(action)))
                    .id(format!("system_info.{action:?}")),
            );
        }
        body=body.push(heading("Host setup"))
            .push(text("Changes require host authorization. Trial boot and reboot stay manual."))
            .push(actions)
            .push(text("Start the next Live run with an Auto or strict source and a model. Stop after an analyzed frame is displayed. Host authorization follows a clean release."))
            .push(controls::button("Verify next Live run").id("system_info.capture").focusable()
                .on_press_maybe((enabled && !busy).then_some(Message::Setup(SetupAction::Capture))));
        if busy {
            body = body.push(
                controls::button("Cancel request")
                    .id("system_info.cancel")
                    .focusable()
                    .on_press_maybe(enabled.then_some(Message::Setup(SetupAction::Cancel))),
            );
        }
        body = body.push(
            container(text(format!(
                "{:?} · {:?}  {}",
                info.action, info.phase, info.detail
            )))
            .id("system_info.result"),
        );
        if !info.kernel.is_empty() {
            body = body.push(text(format!(
                "Kernel {}   NVIDIA {}\nBoot {}\nPackage {}\nRequest {}",
                info.kernel, info.driver, info.boot, info.package, info.nonce
            )));
        }
        if matches!(info.phase, SetupPhase::Complete) {
            body = body.push(text(format!(
                "Capture enrollment {}",
                info.applicationenrolled
            )));
            body = body
                .push(text(format!(
                    "Installed {}   Verified boot {}   Reboot required {}   Restart application {}",
                    info.installed, info.liveverified, info.rebootrequired, info.restartrequired
                )))
                .push(text(next_action(info)));
        }
        body = body.push(
            container(text(format!(
                "USB {}\nDesktop {}",
                confirmation(info.usbproof),
                confirmation(info.desktopproof)
            )))
            .id("system_info.confirmations"),
        );
        body = body.push(heading("GPU source storage")).push(
            container(text(format!(
                "{} fixed slots per GPU · {} bytes each · {} slots on {} GPUs",
                info.slotcount,
                info.slotbytes,
                info.devices.len() * info.slotcount as usize,
                info.devices.len()
            )))
            .id("system_info.slots"),
        );
        for (index, device) in info.devices.iter().enumerate() {
            let name = model
                .settings_snapshot
                .as_ref()
                .and_then(|s| {
                    s.cudadevices
                        .iter()
                        .find(|fact| fact.ordinal == index as i32)
                })
                .map_or("Unknown GPU", |fact| fact.name.as_str());
            body = body.push(text(format!(
                "GPU {index} · {name} · {}\n{:?} · {} bytes resident   {}",
                device.identity.gpuuuid, device.state, device.residentbytes, device.reason
            )));
        }
        body = body.push(heading("Compiled inputs")).push(text(format!(
            "Explore saved {:?} · migrated preference {:?} · launch override {:?}",
            info.savedexplore.sourcetransfer,
            info.savedexplore.legacypreference,
            info.sourceoverride
        )));
        if info.readers.is_empty() {
            body = body.push(text(
                "No active reader in this application process at inspection.",
            ));
        }
        for route in &info.readers {
            body = body.push(text(format!(
                "GPU {} · rank {} · {} · {:?} → {:?}   {}",
                route.device,
                route.rank,
                if route.raw { "Raw region" } else { "File" },
                route.selected,
                route.actual,
                route.reason
            )));
        }
        if info.readerstruncated {
            body = body.push(text("Additional readers were active."));
        }
        for drive in &info.volumes {
            body = body.push(text(format!(
                "{} · {}\n{} bytes available",
                drive.directory, drive.uuid, drive.available
            )));
        }
        if !info.storagerefusal.is_empty() {
            body = body.push(text(&info.storagerefusal));
        }
        if !info.recoveryrefusal.is_empty() {
            body = body.push(text(&info.recoveryrefusal));
        }
        if info.operation != 0 {
            body = body.push(text(format!(
                "Generations · {} published · {} previous · {} pending · {} damaged",
                info.published, info.previous, info.pending, info.damaged
            )));
        }
        body=body.push(text("Check refreshes mount and recovery facts. Raw storage requires separate exclusive host enrollment."));
    } else {
        body = body.push(text("Waiting for the native session…"));
    }
    if let Some(state) = settings.draft.as_ref() {
        let output = &state.workflows.train.compileoutput;
        body = body.push(text(format!(
            "Compile {:?} · {:?} · {} shards · {} byte budget",
            output.format, output.backend, output.shards, output.bytebudget
        )));
        for feature in [
            FeatureId::Explore,
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
        ] {
            if let Some(fields) = generated::data_loading_binding(feature, state) {
                let enabled = model.workflow_settings_edit_available(feature);
                body = body
                    .push(text(format!(
                        "{feature:?} · comparison preference {:?}",
                        fields.legacypreference.value
                    )))
                    .push(source_transfer::choices(
                        &fields.sourcetransfer,
                        |id, label, selected, value| {
                            controls::selected_cell(
                                id,
                                label,
                                selected,
                                enabled.then_some(Message::Edit(Edit::Source(feature, value))),
                            )
                            .into()
                        },
                    ));
            }
        }
        if let Some(fields) = generated::capture_binding(FeatureId::Live, state) {
            let enabled = model.workflow_settings_edit_available(FeatureId::Live);
            body = body
                .push(heading("Live capture"))
                .push(options(
                    "Camera",
                    fields.camera,
                    generated::CAPTURE_TRANSPORT_VALUES,
                    Edit::Camera,
                    enabled,
                ))
                .push(options(
                    "Desktop",
                    fields.desktop,
                    generated::DESKTOP_TRANSPORT_VALUES,
                    Edit::Desktop,
                    enabled,
                ))
                .push(options(
                    "Clean channel order",
                    fields.cleanorder,
                    generated::CLEAN_CAPTURE_ORDERS,
                    Edit::Order,
                    enabled,
                ));
        }
    }
    if let Some(live) = model.live_snapshot.as_ref() {
        let capture = &live.capture;
        let rate = &capture.cadence.negotiated;
        body=body.push(text(format!("{} × {} · {} · {}/{} fps\nCamera {:?} · Desktop {:?} · HDMI {}\nQualification run {} · Verified route {}",
            capture.sourceextent.width,capture.sourceextent.height,capture.pixelformat,rate.numerator,rate.denominator,
            capture.transport,capture.desktoptransport,capture.activehdmi,capture.qualificationrun,capture.routeverified)));
        if !capture.transportrefusal.is_empty() {
            body = body.push(text(&capture.transportrefusal));
        }
        if let Some(reason) = capture.croprefusal.as_ref() {
            body = body.push(text(format!("Crop refused · {reason}")));
        } else if capture.fullsource {
            body = body.push(text("Full admitted source"));
        } else {
            body = body.push(text(format!("{} active crops", capture.regions.len())));
        }
        if let Some(dispatch) = live
            .admittedmodel
            .as_ref()
            .and_then(|m| m.dispatch.as_ref())
        {
            body = body.push(text(format!(
                "Model {:?} · device eligible {} · device launched {}\n{}",
                dispatch.qualification,
                dispatch.deviceeligible,
                dispatch.devicelaunched,
                dispatch.reason
            )));
        }
    }
    body = body.push(heading("Training placement"));
    if let Some(snapshot) = model.settings_snapshot.as_ref() {
        let start = &snapshot.trainingbatchdistribution;
        body = body.push(text(format!(
            "Starting plan · {} ranks · {}–{} samples each",
            start.ranks, start.minimumrankbatch, start.maximumrankbatch
        )));
    }
    if let Some(admitted) = super::workflow::fields::admitted_training(model, settings) {
        body = body.push(text(format!(
            "Admitted batches by card {:?}",
            admitted.cardbatches
        )));
        for (worker, batch) in admitted.workerplan.iter().zip(&admitted.rankbatches) {
            body = body.push(text(format!(
                "Rank {} · GPU {} · {} · {} samples",
                worker.rank, worker.deviceid, worker.gpuuuid, batch
            )));
        }
    }
    super::shared::modal(
        "system_info.modal",
        670.0,
        column![
            row![
                text("System Info")
                    .size(22)
                    .font(crate::fluent_theme::HEADING_FONT),
                space::horizontal(),
                controls::button("Close")
                    .id(settings::CLOSE_ID)
                    .focusable()
                    .on_press(Message::Close)
            ]
            .align_y(Center),
            scrollable(body)
                .id(SCROLL_ID)
                .style(crate::fluent_theme::scrollable_default)
                .width(Fill)
                .height(Fill)
        ]
        .spacing(12)
        .height(Length::Fill.max(680.0)),
    )
}
