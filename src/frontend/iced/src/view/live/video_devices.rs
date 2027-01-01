use crate::generated::{
    ApplicationIntentEndpoint, FeatureId, LiveCaptureFacts, VideoDeviceInventory, VideoDeviceLink,
};
use crate::view_model::ApplicationModel;

/// Derive a stable Live control ID from a video device path.
pub(crate) fn device_id(path: &str) -> String {
    format!("live.video.device.{path}")
}

/// Describes device discovery, selected path and USB connection for capture controls.
pub(crate) struct VideoOptions<'a> {
    /// Most recent device list when discovery results exist.
    pub(crate) inventory: Option<&'a VideoDeviceInventory>,
    /// Requested device path even when absent from the inventory.
    pub(crate) selected: Option<&'a str>,
    /// Selected path that failed to match a discovered device.
    pub(crate) missing: Option<&'a str>,
    /// USB path from the capture when present, consulting discovery only without a capture and
    /// omitting empty paths.
    pub(crate) link: Option<&'a VideoDeviceLink>,
    /// Whether a refresh request is pending or discovery is underway.
    pub(crate) refreshing: bool,
    /// Whether editing is allowed and no refresh is in progress.
    pub(crate) refresh: bool,
}

impl crate::studio::Page for VideoOptions<'_> {
    /// Bind device actions to the Live workspace.
    const FEATURE: FeatureId = FeatureId::Live;
}

impl<'a> VideoOptions<'a> {
    /// Resolve a selected path against discovered devices and compute connection and refresh
    /// availability.
    pub(super) fn new(
        model: &'a ApplicationModel,
        selected: Option<&'a str>,
        capture: Option<&'a LiveCaptureFacts>,
        editable: bool,
    ) -> Self {
        let result = model.live_video_devices.as_ref();
        let refreshing = model.has_pending(ApplicationIntentEndpoint::LiveRefreshVideoDevices)
            || result.is_some_and(|result| result.refreshing);
        let inventory = result.map(|result| &result.inventory);
        let device = inventory.and_then(|inventory| {
            inventory
                .devices
                .iter()
                .find(|device| Some(device.path.as_str()) == selected)
        });
        let link = capture
            .map(|capture| &capture.link)
            .or_else(|| device.map(|device| &device.link))
            .filter(|link| !link.usbpath.is_empty());
        Self {
            inventory,
            selected,
            missing: selected.filter(|_| device.is_none()),
            link,
            refreshing,
            refresh: editable && !refreshing,
        }
    }
}
