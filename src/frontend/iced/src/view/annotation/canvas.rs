#[derive(Default)]
pub(super) struct Component {
    input: crate::workspace_input::Binding,
}

impl Component {
    pub fn set_connection(&self, connection: Option<crate::transport_connection::Connection>) {
        self.input.set_connection(connection);
    }
    pub fn binding(
        &self,
        model: &crate::view_model::ApplicationModel,
        radius: u16,
        review: bool,
    ) -> crate::workspace_input::Binding {
        if review {
            return self.input.clone();
        }
        self.input.for_source(
            crate::generated::PresentationSourceKind::Annotation,
            model
                .annotation
                .snapshot
                .as_ref()
                .map_or(0, |snapshot| snapshot.inputdocumentepoch),
            Some(radius),
        )
    }
    pub fn cancel(&self, model: &crate::view_model::ApplicationModel) {
        self.input
            .for_source(
                crate::generated::PresentationSourceKind::Annotation,
                model
                    .annotation
                    .snapshot
                    .as_ref()
                    .map_or(0, |snapshot| snapshot.inputdocumentepoch),
                None,
            )
            .cancel();
    }
}

pub(super) fn view(
    surface: Option<crate::presentation_surface::Surface>,
    input: crate::workspace_input::Binding,
    assist_frame: Option<crate::generated::VisualFrame>,
    keyboard: std::sync::Arc<std::sync::atomic::AtomicBool>,
    show_fps: bool,
    repaint: bool,
) -> crate::fluent_theme::Element<'static, super::Message> {
    use crate::view::workspace;
    use iced::widget::container;
    let image: crate::fluent_theme::Element<'static, super::Message> =
        crate::presentation_surface::labels::view(
            crate::presentation_surface::Program {
                live_capture: None,
                show_fps,
                input: Some(input),
                surface: surface.unwrap_or_else(crate::presentation_surface::Surface::empty),
                publish: None,
                local: Some(std::sync::Arc::new(move |gesture| {
                    if let Some(frame) = &assist_frame {
                        return Some(super::Message::AssistGesture(frame.clone(), gesture));
                    }
                    if gesture.kind == crate::presentation_surface::SurfaceGestureKind::Pointer {
                        keyboard.store(true, std::sync::atomic::Ordering::Relaxed);
                    }
                    None
                })),
                placement: crate::presentation_surface::Placement::Contain,
                role: crate::presentation_surface::Role::Annotation,
                control_id: workspace::STABLE_ID,
            },
            crate::presentation_surface::labels::Source::Hidden,
            repaint,
        );
    let image = if surface.is_none() {
        iced::widget::stack![
            image,
            container(iced::widget::text(
                "Open an image from Explore to begin annotating"
            ))
            .center(iced::Fill)
            .width(iced::Fill)
            .height(iced::Fill)
        ]
        .into()
    } else {
        image
    };
    container(
        container(image)
            .id(workspace::STABLE_ID)
            .width(iced::Fill)
            .height(iced::Fill),
    )
    .id(super::WORKSPACE_ID)
    .style(crate::fluent_theme::container_workspace)
    .width(iced::Fill)
    .height(iced::Fill)
    .into()
}
