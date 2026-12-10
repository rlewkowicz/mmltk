use crate::fluent_theme::Theme;
use crate::view::shared::controls;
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
pub fn cells<'a, M: Clone + 'a>(
    labels: bool,
    masks: bool,
    boxes: bool,
    keypoints: bool,
    labels_enabled: bool,
    native_enabled: bool,
    ids: [&'static str; 4],
    supported: [bool; 2],
    map: impl Fn(Message) -> M + Clone + 'a,
) -> impl Iterator<Item = iced::widget::Checkbox<'a, M, Theme>> {
    [
        (
            labels,
            "Labels",
            labels_enabled,
            true,
            ids[0],
            Message::Labels as fn(bool) -> Message,
        ),
        (boxes, "Boxes", native_enabled, true, ids[2], Message::Boxes),
        (
            masks,
            "Masks",
            native_enabled,
            supported[0],
            ids[1],
            Message::Masks,
        ),
        (
            keypoints,
            "Skeletons",
            native_enabled,
            supported[1],
            ids[3],
            Message::Keypoints,
        ),
    ]
    .into_iter()
    .filter_map(move |(selected, label, enabled, visible, id, edit)| {
        visible.then(|| {
            let map = map.clone();
            controls::toggle_cell(label, selected, enabled, move |value| map(edit(value))).id(id)
        })
    })
}

/// Intrinsic overlay controls share viewer toolbars with image navigation.
pub(crate) fn toolbar<'a, M: Clone + 'a>(
    cells: impl Iterator<Item = iced::widget::Checkbox<'a, M, Theme>>,
) -> iced::widget::Row<'a, M, Theme> {
    cells.fold(
        iced::widget::Row::new().spacing(crate::fluent_theme::CONTROL_GAP),
        |row, checkbox| row.push(checkbox.width(iced::Length::Shrink).padding(0)),
    )
}
