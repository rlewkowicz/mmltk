use crate::fluent_theme::Element;
use crate::studio::diagnostics as site;
use crate::view_model::{ApplicationModel, Typography};
/// Local disclosure action provided by the diagnostics template.
pub(crate) use site::Action as Message;

/// Read-only application facts borrowed for diagnostic rendering.
pub(crate) struct DiagnosticFacts<'a> {
    /// Display label for the transport connection state.
    pub(crate) connection: &'static str,
    /// Count of outstanding application requests.
    pub(crate) pending: usize,
    /// Latest available presentation facts borrowed from the model.
    pub(crate) presentation: Option<&'a crate::generated::PresentationState>,
    /// Current typography used to display diagnostic values.
    pub(crate) fonts: Typography,
}

impl crate::studio::Global for DiagnosticFacts<'_> {}

/// Retains disclosure state independently of application observations.
#[derive(Debug, Clone, Default)]
pub struct Component(
    /// Studio state underlying the diagnostics panel.
    site::State,
);

impl Component {
    /// Release local panel state when leaving the view.
    pub(crate) fn unmount(&mut self) {
        self.0.unmount();
    }

    /// Apply a local disclosure change without contacting the application.
    pub fn update(&mut self, message: Message) {
        self.0
            .update(message)
            .expect("local disclosure has no fallible owner operation");
    }
}

/// Build the panel from current model facts and retained disclosure state.
pub fn view<'a>(model: &'a ApplicationModel, component: &Component) -> Element<'a, Message> {
    site::view(
        &component.0,
        &DiagnosticFacts {
            connection: model.connection.label(),
            pending: model.pending_count(),
            presentation: model.presentation.as_ref(),
            fonts: model.typography(),
        },
    )
}
