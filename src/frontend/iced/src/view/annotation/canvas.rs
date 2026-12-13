#[derive(Default)]
pub(super) struct Component {
    input: crate::workspace_input::Binding,
}

impl Component {
    pub fn set_connection(&self, connection: Option<crate::transport_connection::Connection>) {
        self.input.set_connection(connection);
    }
    pub fn binding(&self, radius: u16, review: bool) -> crate::workspace_input::Binding {
        if review {
            return self.input.clone();
        }
        self.input.for_source(
            crate::generated::PresentationSourceKind::Annotation,
            0,
            Some(radius),
        )
    }
    pub fn cancel(&self) {
        self.input
            .for_source(
                crate::generated::PresentationSourceKind::Annotation,
                0,
                None,
            )
            .for_drawn_annotation(crate::presentation_surface::annotation_input_epoch(None))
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn selected_assist_tool_without_a_readable_sample_disarms_ordinary_edits() {
        let component = Component::default();
        let (connection, mut records) = crate::transport_connection::Connection::test_channel();
        component.set_connection(Some(connection));
        for epoch in [None, Some(12)] {
            component.binding(5, true).for_drawn_annotation(epoch).send(
                crate::workspace_input::record(crate::generated::WorkspaceMouseKind::Motion, None),
            );
        }
        assert!(records.try_recv().is_err());
    }
}
