use crate::fluent_theme::Element;
use crate::presentation_surface::{Surface, SurfaceGesture};
use crate::studio::{bounded_surface, editor_surface, surface_content};

pub const STABLE_ID: &str = "workflow.visual.workspace";

#[derive(Debug, Clone)]
pub enum Message {
    PointerPressed(SurfaceGesture),
    Gesture(SurfaceGesture),
}

impl Message {
    fn from_surface(gesture: SurfaceGesture, event: &iced::Event) -> Self {
        if gesture.kind == crate::presentation_surface::SurfaceGestureKind::Pointer
            && gesture.sample.pressed
            && matches!(
                event,
                iced::Event::Mouse(iced::mouse::Event::ButtonPressed(iced::mouse::Button::Left))
            )
        {
            Self::PointerPressed(gesture)
        } else {
            Self::Gesture(gesture)
        }
    }
}

pub fn edit_aspect(
    settings: &mut crate::view::settings::SettingsModel,
    aspect: crate::generated::WorkspaceAspectRatio,
) -> Result<crate::view::settings::EditSchedule, String> {
    settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
        crate::generated::edit_uiworkspaceaspectratio(draft, aspect)
    })
}

pub fn surface_extent(center_width: f32, surface: Option<Surface>) -> (f32, f32) {
    let width = (center_width - crate::view::workflow::work_padding() * 2.0).max(1.0);
    (width, display_height(width, surface))
}

pub fn display_height(width: f32, surface: Option<Surface>) -> f32 {
    let (w, h) = surface
        .map(Surface::display_extent)
        .filter(|(w, h)| *w > 0 && *h > 0)
        .unwrap_or((16, 9));
    width * h as f32 / w as f32
}

pub fn view(
    surface: Option<Surface>,
    labels: crate::presentation_surface::labels::Source,
    center_width: f32,
    input: crate::workspace_input::Binding,
    show_fps: bool,
    repaint: bool,
) -> Element<'static, Message> {
    let (surface_width, surface_height) = surface_extent(center_width, surface);
    bounded_surface::view(
        STABLE_ID.into(),
        surface_width,
        surface_height,
        content(surface, labels, input, show_fps, repaint),
    )
}

pub fn image(
    surface: Option<Surface>,
    labels: crate::presentation_surface::labels::Source,
    input: crate::workspace_input::Binding,
    show_fps: bool,
    repaint: bool,
) -> Element<'static, Message> {
    editor_surface::view(
        STABLE_ID.into(),
        content(surface, labels, input, show_fps, repaint),
    )
}

fn content(
    surface: Option<Surface>,
    labels: crate::presentation_surface::labels::Source,
    input: crate::workspace_input::Binding,
    show_fps: bool,
    repaint: bool,
) -> Element<'static, Message> {
    let content: Element<'static, Message> = crate::presentation_surface::labels::view(
        crate::presentation_surface::Program {
            live_capture: None,
            show_fps,
            input: Some(input),
            local: None,
            surface: surface.unwrap_or_else(Surface::empty),
            publish: Some(Message::from_surface),
            placement: crate::presentation_surface::Placement::Contain,
            role: crate::presentation_surface::Role::Viewer,
            control_id: STABLE_ID,
        },
        labels,
        repaint,
    );
    surface_content::view(surface.is_none(), content)
}

#[cfg(test)]
mod tests {
    use super::*;
    use iced::widget::container;
    use iced::{Center, Fill};

    #[test]
    fn displayed_image_and_crop_set_exact_surface_geometry() {
        use iced::advanced::{Widget, layout, renderer::Headless, widget::Tree};
        let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("image fitting requires the container renderer");
        for page_width in [1200.0, 1500.0] {
            let center_width = crate::view::workflow::Composition::new(
                crate::generated::FeatureId::Train,
                page_width,
            )
            .center_width();
            for (w, h) in [(1920, 1080), (1080, 1920), (500, 500), (1500, 500)] {
                let mut surface = Surface {
                    width: w,
                    height: h,
                    ..Surface::empty()
                };
                let (width, height) = surface_extent(center_width, Some(surface));
                assert!(
                    (width - (center_width - 2.0 * crate::view::workflow::work_padding())).abs()
                        < f32::EPSILON
                );
                assert!((height / width - h as f32 / w as f32).abs() < 0.0001);
                surface.crop = Some([0, 0, 100, 200]);
                let (width, height) = surface_extent(center_width, Some(surface));
                assert!((height - width * 2.0).abs() < 0.0001);
                surface.display_extent = Some((400, 100));
                let (width, height) = surface_extent(center_width, Some(surface));
                assert!((height - width / 4.0).abs() < 0.0001);
            }
        }
        for (w, h) in [(1920, 1080), (1080, 1920), (500, 500), (1500, 500)] {
            let surface = Surface {
                width: w,
                height: h,
                ..Surface::empty()
            };
            for available in [iced::Size::new(910.0, 800.0), iced::Size::new(400.0, 260.0)] {
                let mut column: iced::widget::Column<'_, (), crate::fluent_theme::Theme> =
                    iced::widget::column![
                        crate::view::image_viewer::fitted(
                            Some(surface),
                            container(iced::widget::space()).width(Fill).height(Fill)
                        ),
                        iced::widget::space().width(Fill).height(40.0),
                    ]
                    .spacing(4)
                    .height(Fill)
                    .width(Fill)
                    .align_x(Center);
                let mut tree = Tree::empty();
                column.diff(&mut tree);
                let node = column.layout(
                    &mut tree,
                    &renderer,
                    &layout::Limits::new(iced::Size::ZERO, available),
                );
                let image = node.children()[0].bounds();
                let controls = node.children()[1].bounds();
                assert!((image.width / image.height - w as f32 / h as f32).abs() < 0.0001);
                assert!(
                    image.width <= available.width && image.height <= available.height - 44.0,
                    "source {w}x{h}, available {available:?}, image {image:?}, controls {controls:?}"
                );
                assert!((controls.y - image.y - image.height - 4.0).abs() < 0.0001);
                assert!((image.center_x() - available.width / 2.0).abs() < 0.0001);
            }
        }
    }
}
