use super::Message;
use crate::fluent_theme::Element;
use crate::generated::{self, LiveViewState};
use crate::view::shared::{card, controls::grid, identified, status_text};
use crate::view::workflow::fields;
use iced::widget::column;

#[derive(Debug, Clone)]
pub enum Edit {
    Enabled(bool),
    Smooth(bool),
    History(u64),
    Lost(u64),
}

pub(super) fn view<'a>(draft: Option<&LiveViewState>, enabled: bool) -> Element<'a, Message> {
    let Some(draft) = draft else {
        return identified(
            "live.card.tracking",
            card(
                "Tracking",
                "Across frames and crop regions",
                status_text("Loading settings"),
            ),
        );
    };
    let value = &draft.display.tracking;
    identified(
        "live.card.tracking",
        card(
            "Tracking",
            "Across frames and crop regions",
            column![
                identified(
                    "live.tracking.enabled",
                    fields::toggle("Multi-object tracking", value.enabled, enabled, |v| {
                        Message::Tracking(Edit::Enabled(v))
                    })
                ),
                identified(
                    "live.tracking.smooth",
                    fields::toggle("Smooth boxes and masks", value.smoothboxes, enabled, |v| {
                        Message::Tracking(Edit::Smooth(v))
                    })
                ),
                grid(108.0, 2)
                    .push(fields::number_u64(
                        "Smoothing frames",
                        u64::from(value.historyframes),
                        generated::constraint_workflowslivedisplaytrackinghistoryframes(),
                        enabled && value.smoothboxes,
                        |v| Message::Tracking(Edit::History(v))
                    ))
                    .push(fields::number_u64(
                        "Keep lost (frames)",
                        u64::from(value.lostframes),
                        generated::constraint_workflowslivedisplaytrackinglostframes(),
                        enabled && (value.enabled || value.smoothboxes),
                        |v| Message::Tracking(Edit::Lost(v))
                    )),
            ]
            .spacing(8),
        ),
    )
}

pub(super) fn update(
    settings: &mut crate::view::settings::SettingsModel,
    edit: Edit,
) -> Result<crate::view::settings::EditSchedule, String> {
    settings.edit(
        crate::view::settings::EditCadence::Immediate,
        |draft| match edit {
            Edit::Enabled(v) => generated::edit_workflowslivedisplaytrackingenabled(draft, v),
            Edit::Smooth(v) => generated::edit_workflowslivedisplaytrackingsmoothboxes(draft, v),
            Edit::History(v) => {
                generated::edit_workflowslivedisplaytrackinghistoryframes(draft, v as u32)
            }
            Edit::Lost(v) => {
                generated::edit_workflowslivedisplaytrackinglostframes(draft, v as u32)
            }
        },
    )
}
