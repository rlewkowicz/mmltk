use super::Message;
use crate::fluent_theme::Element;
use crate::generated::{
    self, FeatureId, LiveTrackingSettings, LiveViewState, SettingsLeafConstraint,
};
use crate::studio::live_tracking;
/// Reuses Studio tracking actions as settings edits.
pub(crate) use live_tracking::Action as Edit;

/// Supplies tracking controls with the draft and frame count limits.
pub(crate) struct LiveTracking<'a> {
    /// Borrowed tracking preferences if a Live draft exists.
    pub(crate) value: Option<&'a LiveTrackingSettings>,
    /// Whether tracking changes are permitted.
    pub(crate) editable: bool,
    /// History length in frames or zero without a draft.
    pub(crate) history: u64,
    /// Lost track retention in frames or zero without a draft.
    pub(crate) lost: u64,
    /// Generated limits on the number of history frames.
    pub(crate) history_limit: SettingsLeafConstraint,
    /// Generated limits on the number of lost frames.
    pub(crate) lost_limit: SettingsLeafConstraint,
}

impl crate::studio::Page for LiveTracking<'_> {
    /// Associate tracking controls with the Live page.
    const FEATURE: FeatureId = FeatureId::Live;
}

/// Render current tracking options and route interactions to the Live editor.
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

/// Submit a tracking change immediately through settings validation and propagate errors.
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
            Edit::TrackingPace(v) => {
                generated::edit_workflowslivedisplaytrackingpacetoannotations(draft, v)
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

#[cfg(test)]
#[test]
fn pacing_persists_independently_of_track_labels_and_smoothing() {
    let mut settings = crate::view::settings::installed_settings_model();
    let initial = &settings
        .draft
        .as_ref()
        .unwrap()
        .workflows
        .live
        .display
        .tracking;
    assert!(!initial.pacetoannotations && !initial.smoothboxes && !initial.enabled);
    assert_eq!(initial.historyframes, 5);
    update(&mut settings, Edit::TrackingSmooth(true)).unwrap();
    update(&mut settings, Edit::TrackingPace(true)).unwrap();
    update(&mut settings, Edit::TrackingSmooth(false)).unwrap();
    let changed = &settings
        .draft
        .as_ref()
        .unwrap()
        .workflows
        .live
        .display
        .tracking;
    assert!(changed.pacetoannotations);
    assert!(!changed.enabled && !changed.smoothboxes);
    assert_eq!(changed.historyframes, 5);
}
