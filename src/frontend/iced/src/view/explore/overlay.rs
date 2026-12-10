use crate::fluent_theme::Element;

#[derive(Debug, Clone)]
pub enum Message {
    LabelsToggled(bool),
    MasksToggled(bool),
    BoxesToggled(bool),
    KeypointsToggled(bool),
}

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
        Message::LabelsToggled(value) => request.overlay.showlabels = value,
        Message::MasksToggled(value) => request.overlay.showmasks = value,
        Message::BoxesToggled(value) => request.overlay.showboxes = value,
        Message::KeypointsToggled(value) => request.overlay.showkeypoints = value,
    }
    state.record_submission(request.clone());
    Ok(request.overlay)
}

pub(super) fn view(
    overlay: &crate::generated::ExploreOverlay,
    available: bool,
    detail: bool,
) -> Element<'static, Message> {
    let ids = if detail {
        [
            super::DETAIL_LABELS_ID,
            super::DETAIL_MASKS_ID,
            super::DETAIL_BOXES_ID,
            "explore.detail.keypoints",
        ]
    } else {
        [
            super::GALLERY_LABELS_ID,
            super::GALLERY_MASKS_ID,
            super::GALLERY_BOXES_ID,
            "explore.gallery.keypoints",
        ]
    };
    let cells = crate::view::workflow::overlay_controls::cells(
        overlay.showlabels,
        overlay.showmasks,
        overlay.showboxes,
        overlay.showkeypoints,
        available,
        available,
        ids,
        [true, true],
        |message| match message {
            crate::view::workflow::overlay_controls::Message::Keypoints(value) => {
                Message::KeypointsToggled(value)
            }
            crate::view::workflow::overlay_controls::Message::Labels(value) => {
                Message::LabelsToggled(value)
            }
            crate::view::workflow::overlay_controls::Message::Masks(value) => {
                Message::MasksToggled(value)
            }
            crate::view::workflow::overlay_controls::Message::Boxes(value) => {
                Message::BoxesToggled(value)
            }
        },
    );
    if detail {
        crate::view::shared::controls::grid(110.0, 4)
            .extend(cells.map(Element::from))
            .into()
    } else {
        // The gallery toolbar shares its fixed-height strip with progress.
        crate::view::workflow::overlay_controls::toolbar(cells).into()
    }
}
