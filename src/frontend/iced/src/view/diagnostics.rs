use crate::fluent_theme::Element;
use crate::studio::diagnostics as site;
use crate::view_model::{ApplicationModel, Typography};
pub(crate) use site::Action as Message;

pub(crate) struct DiagnosticFacts<'a> {
    pub(crate) connection: &'static str,
    pub(crate) pending: usize,
    pub(crate) presentation: Option<&'a crate::generated::PresentationState>,
    pub(crate) fonts: Typography,
}

impl crate::studio::Global for DiagnosticFacts<'_> {}

#[derive(Debug, Clone, Default)]
pub struct Component(site::State);

impl Component {
    pub(crate) fn unmount(&mut self) {
        self.0.unmount();
    }

    pub fn update(&mut self, message: Message) {
        self.0
            .update(message)
            .expect("local disclosure has no fallible owner operation");
    }
}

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
