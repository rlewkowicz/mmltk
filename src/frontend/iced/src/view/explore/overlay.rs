use crate::fluent_theme::Element;

pub(crate) use crate::view::workflow::overlay_controls::Message;

pub(super) fn update(
    state: &mut super::state::State,
    snapshot: Option<&crate::generated::ExploreSnapshot>,
    message: Message,
) -> Result<crate::generated::ExploreOverlay, String> {
    let mut request = state
        .presented_filter(snapshot)
        .ok_or_else(|| "Explore overlays are not installed".to_owned())?
        .to_owned();
    match message {
        Message::OverlayLabels(value) => request.overlay.showlabels = value,
        Message::OverlayMasks(value) => request.overlay.showmasks = value,
        Message::OverlayBoxes(value) => request.overlay.showboxes = value,
        Message::OverlayKeypoints(value) => request.overlay.showkeypoints = value,
    }
    state.record_submission(request.clone());
    Ok(request.overlay)
}

pub(super) fn view(
    overlay: &crate::generated::ExploreOverlay,
    available: bool,
    detail: bool,
) -> Element<'static, Message> {
    crate::view::workflow::overlay_controls::OverlayOptions {
        prefix: if detail {
            "explore.detail"
        } else {
            "explore.gallery"
        },
        labels: overlay.showlabels,
        masks: overlay.showmasks,
        boxes: overlay.showboxes,
        keypoints: overlay.showkeypoints,
        labels_enabled: available,
        editable: available,
    }
    .view()
}
