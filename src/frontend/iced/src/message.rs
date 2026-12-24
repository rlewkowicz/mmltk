use crate::transport::TransportEvent;
use crate::view::{diagnostics, file_dialog, router, settings, status};

#[derive(Debug, Clone)]
pub enum Message {
    Transport(TransportEvent),
    Window(iced::window::Event),
    Presentation(crate::app::presentation::Message),
    ExploreWritable {
        peer_generation: u64,
        result: Result<(), crate::transport_connection::OutboundSendError>,
    },
    Workspace(router::Message),
    ModelSelection(
        crate::generated::FeatureId,
        crate::view::workflow::model_card::Message,
    ),
    FileDialog(file_dialog::Message),
    Settings(settings::Message),
    SystemInfo(crate::view::system_info::Message),
    Status(status::Message),
    DuplicateKey {
        component: &'static str,
        site: u32,
    },
    Diagnostics(diagnostics::Message),
    Integration(crate::integration_control::Message),
    Inspector(crate::gui_inspector::Message),
}
