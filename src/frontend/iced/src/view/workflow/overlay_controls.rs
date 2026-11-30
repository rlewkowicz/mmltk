use crate::fluent_theme::Element;
use iced::widget::{checkbox, container, row};
#[derive(Debug, Clone, Copy)]
pub enum Message {
    Labels(bool),
    Masks(bool),
    Boxes(bool),
    Keypoints(bool),
}
#[derive(Debug, Clone, Copy)]
pub enum KeypointSettingsMessage {
    Keypoints(bool),
    Uncertainty(bool),
}
pub fn update_keypoint_settings(
    settings: &mut crate::view::settings::SettingsModel,
    message: KeypointSettingsMessage,
) -> Result<crate::view::settings::EditSchedule, String> {
    settings.edit(
        crate::view::settings::EditCadence::Immediate,
        |draft| match message {
            KeypointSettingsMessage::Keypoints(value) => {
                crate::generated::edit_workflowspredictshowkeypoints(draft, value)
            }
            KeypointSettingsMessage::Uncertainty(value) => {
                crate::generated::edit_workflowspredictshowuncertainty(draft, value)
            }
        },
    )
}
pub fn view(
    labels: bool,
    masks: bool,
    boxes: bool,
    keypoints: bool,
    labels_enabled: bool,
    native_enabled: bool,
    ids: [&'static str; 4],
    supported: [bool; 2],
) -> Element<'static, Message> {
    let mut controls = row![].spacing(7).align_y(iced::Center);
    for (selected, label, enabled, visible, id, edit) in [
        (
            labels,
            "Labels",
            labels_enabled,
            true,
            ids[0],
            Message::Labels as fn(bool) -> Message,
        ),
        (
            masks,
            "Masks",
            native_enabled,
            supported[0],
            ids[1],
            Message::Masks,
        ),
        (boxes, "Boxes", native_enabled, true, ids[2], Message::Boxes),
        (
            keypoints,
            "Skeletons",
            native_enabled,
            supported[1],
            ids[3],
            Message::Keypoints,
        ),
    ] {
        if visible {
            controls = controls.push(
                container(
                    checkbox(selected)
                        .label(label)
                        .on_toggle_maybe(enabled.then_some(edit)),
                )
                .id(id),
            );
        }
    }
    controls.into()
}
