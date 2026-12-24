use crate::generated::{
    ApplicationIntentEndpoint, FeatureId, LiveCaptureFacts, VideoDeviceInventory, VideoDeviceLink,
};
use crate::view_model::ApplicationModel;

pub(crate) fn device_id(path: &str) -> String {
    format!("live.video.device.{path}")
}

pub(crate) struct VideoOptions<'a> {
    pub(crate) inventory: Option<&'a VideoDeviceInventory>,
    pub(crate) selected: Option<&'a str>,
    pub(crate) missing: Option<&'a str>,
    pub(crate) link: Option<&'a VideoDeviceLink>,
    pub(crate) refreshing: bool,
    pub(crate) refresh: bool,
}

impl crate::studio::Page for VideoOptions<'_> {
    const FEATURE: FeatureId = FeatureId::Live;
}

impl<'a> VideoOptions<'a> {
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
