use crate::transport::TransportEvent;
use crate::view::{diagnostics, file_dialog, router, settings, status};

/// Top-level event dispatched to the Iced application reducer.
#[derive(Debug, Clone)]
pub enum Message {
    /// Deliver a connection transition or incoming native record.
    Transport(
        /// Transport notification to reduce against the current peer.
        TransportEvent,
    ),
    /// Forward an Iced window event to the application.
    Window(
        /// Window lifecycle or geometry change to process.
        iced::window::Event,
    ),
    /// Update display state or honor a deferred redraw.
    Presentation(
        /// Controller event associated with a surface or frame.
        crate::app::presentation::Message,
    ),
    /// Complete a wait for outbound capacity to send a retained Explore viewport.
    ExploreWritable {
        /// Connection generation used to discard callbacks from retired peers.
        peer_generation: u64,
        /// Queue readiness or the reason the wait failed.
        result: Result<(), crate::transport_connection::OutboundSendError>,
    },
    /// Delegate an interaction to the workspace router.
    Workspace(
        /// Page-specific message for the owning component.
        router::Message,
    ),
    /// Route a model card interaction to its workflow.
    ModelSelection(
        /// Feature whose model selector received the input.
        crate::generated::FeatureId,
        /// Requested preset, browse or preparation action.
        crate::view::workflow::model_card::Message,
    ),
    /// Update the foreground file picker.
    FileDialog(
        /// Picker interaction or focus request.
        file_dialog::Message,
    ),
    /// Process a local settings editor event.
    Settings(
        /// Requested edit or scheduled write notification.
        settings::Message,
    ),
    /// Handle a host information or setup interaction.
    SystemInfo(
        /// Command emitted by the system information panel.
        crate::view::system_info::Message,
    ),
    /// Update the status panel or its notices.
    Status(
        /// Control, focus or clipboard event for the status component.
        status::Message,
    ),
    /// Report a repeated identity in a keyed Studio component.
    DuplicateKey {
        /// Component name used to locate the invalid list.
        component: &'static str,
        /// Compiled site number identifying the keyed operation.
        site: u32,
    },
    /// Forward a diagnostics panel interaction.
    Diagnostics(
        /// Requested change to diagnostics display state.
        diagnostics::Message,
    ),
    /// Dispatch a step or observation from the integration driver.
    Integration(
        /// Scenario message emitted by the active driver.
        crate::integration_control::Message,
    ),
    /// Request or deliver a measured widget tree.
    Inspector(
        /// Inspector operation or completed layout snapshot.
        crate::gui_inspector::Message,
    ),
}
