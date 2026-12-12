use super::Message;
use crate::fluent_theme::Element;
use crate::generated::{ApplicationIntentEndpoint, VideoDeviceAvailability};
use crate::view::shared::controls::button;
use crate::view::shared::status_text;
use crate::view_model::ApplicationModel;
use iced::widget::{checkbox, column, container};

pub(crate) fn device_id(path: &str) -> String {
    format!("live.video.device.{path}")
}

pub(super) fn link<'a>(
    model: &'a ApplicationModel,
    selected: Option<&str>,
    capture: Option<&'a crate::generated::LiveCaptureFacts>,
) -> Element<'a, Message> {
    let connection = capture.map(|capture| &capture.link).or_else(|| {
        model
            .live_video_devices
            .as_ref()?
            .inventory
            .devices
            .iter()
            .find(|device| Some(device.path.as_str()) == selected)
            .map(|device| &device.link)
    });
    let label = connection
        .filter(|link| !link.usbpath.is_empty())
        .map_or_else(
            || "USB link · not reported".to_owned(),
            |link| {
                let speed = link.speedmbps.map_or_else(
                    || "speed unavailable".to_owned(),
                    |speed| {
                        if speed >= 1000.0 {
                            format!("{} Gb/s", speed / 1000.0)
                        } else {
                            format!("{speed} Mb/s")
                        }
                    },
                );
                format!("USB {} · {speed}", link.usbpath)
            },
        );
    crate::view::shared::identified("live.capture.usb", status_text(label))
}

pub(super) fn view<'a>(
    model: &'a ApplicationModel,
    selected: Option<&str>,
    editable: bool,
) -> Element<'a, Message> {
    let result = model.live_video_devices.as_ref();
    let refreshing = model.has_pending(ApplicationIntentEndpoint::LiveRefreshVideoDevices)
        || result.is_some_and(|result| result.refreshing);
    let refresh = button("Refresh devices")
        .on_press_maybe((editable && !refreshing).then_some(Message::RefreshDevices));
    let mut controls = column![container(refresh).id("live.video.refresh")].spacing(6);
    if refreshing {
        controls = controls.push(status_text("Looking for video devices…"));
    }
    if let Some(inventory) = result.map(|result| &result.inventory) {
        if !inventory.error.is_empty() {
            controls = controls.push(status_text(format!(
                "Video device discovery failed · {}",
                inventory.error
            )));
        } else if inventory.devices.is_empty() && !refreshing {
            controls = controls.push(status_text("No video capture devices found"));
        }
        for device in &inventory.devices {
            let chosen = selected == Some(device.path.as_str());
            let reason = match device.availability {
                VideoDeviceAvailability::Available => None,
                VideoDeviceAvailability::NotCapture => Some("No capture input"),
                VideoDeviceAvailability::MultiplanarOnly => Some("Requires multi-plane capture"),
                VideoDeviceAvailability::NoStreaming => Some("Streaming unavailable"),
                VideoDeviceAvailability::NoSupportedFormat => Some("NV12 or BGR capture required"),
                VideoDeviceAvailability::PermissionDenied => Some("Permission denied"),
                VideoDeviceAvailability::Unavailable => Some("Unavailable"),
            };
            let mut label = if device.name.is_empty() {
                device.path.clone()
            } else {
                format!("{} · {}", device.name, device.path)
            };
            if let Some(reason) = reason {
                label.push_str(" · ");
                label.push_str(reason);
            }
            let enabled = editable && !refreshing && reason.is_none();
            let choice = checkbox(chosen).label(label).on_toggle_maybe(
                enabled.then_some(move |_| Message::VideoDevice(device.path.clone())),
            );
            controls = controls.push(container(choice).id(device_id(&device.path)));
        }
        if inventory.truncated {
            controls = controls.push(status_text("Video device list reached capacity"));
        }
    }
    if let Some(path) = selected.filter(|path| {
        result.is_none_or(|result| {
            result
                .inventory
                .devices
                .iter()
                .all(|device| device.path != *path)
        })
    }) {
        controls = controls.push(status_text(if result.is_some() && !refreshing {
            format!("Saved video device unavailable · {path}")
        } else {
            format!("Saved video device · {path}")
        }));
    }
    controls.into()
}
