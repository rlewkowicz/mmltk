use super::Message;
use crate::fluent_theme::Element;
use crate::generated::{
    self, FeatureId, LiveTrackingSettings, LiveViewState, SettingsLeafConstraint,
};
use crate::studio::live_tracking;
pub(crate) use live_tracking::Action as Edit;

pub(crate) struct LiveTracking<'a> {
    pub(crate) value: Option<&'a LiveTrackingSettings>,
    pub(crate) editable: bool,
    pub(crate) history: u64,
    pub(crate) lost: u64,
    pub(crate) history_limit: SettingsLeafConstraint,
    pub(crate) lost_limit: SettingsLeafConstraint,
}

impl crate::studio::Page for LiveTracking<'_> {
    const FEATURE: FeatureId = FeatureId::Live;
}

pub(super) fn view<'a>(draft: Option<&LiveViewState>, editable: bool) -> Element<'a, Message> {
    let value = draft.map(|draft| &draft.display.tracking);
    live_tracking::view(
        &live_tracking::State::default(),
        &LiveTracking {
            value,
            editable,
            history: value.map_or(0, |v| u64::from(v.historyframes)),
            lost: value.map_or(0, |v| u64::from(v.lostframes)),
            history_limit: generated::constraint_workflowslivedisplaytrackinghistoryframes(),
            lost_limit: generated::constraint_workflowslivedisplaytrackinglostframes(),
        },
    )
    .map(Message::Tracking)
}

pub(super) fn update(
    settings: &mut crate::view::settings::SettingsModel,
    edit: Edit,
) -> Result<crate::view::settings::EditSchedule, String> {
    settings.edit(
        crate::view::settings::EditCadence::Immediate,
        |draft| match edit {
            Edit::TrackingEnabled(v) => {
                generated::edit_workflowslivedisplaytrackingenabled(draft, v)
            }
            Edit::TrackingSmooth(v) => {
                generated::edit_workflowslivedisplaytrackingsmoothboxes(draft, v)
            }
            Edit::TrackingHistory(v) => {
                generated::edit_workflowslivedisplaytrackinghistoryframes(draft, v as u32)
            }
            Edit::TrackingLost(v) => {
                generated::edit_workflowslivedisplaytrackinglostframes(draft, v as u32)
            }
        },
    )
}
