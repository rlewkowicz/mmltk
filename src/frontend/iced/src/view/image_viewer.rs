//! Shared image geometry and controls; source selection and product policy stay local.
use crate::fluent_theme::Element;
use crate::presentation_surface::{self, Surface};
use crate::view::shared::controls::button;
use iced::widget::{column, container, opaque, row, space, text};
use iced::{Center, Fill, Length, Padding};
pub fn image<'a, Message: 'a>(
    surface: Surface,
    labels: presentation_surface::labels::Source,
    input: Option<crate::workspace_input::Binding>,
    show_fps: bool,
    id: &'static str,
    repaint: bool,
) -> Element<'a, Message> {
    presentation_surface::labels::view(
        presentation_surface::Program {
            live_capture: None,
            surface,
            show_fps,
            input,
            local: None,
            publish: None,
            placement: presentation_surface::Placement::Contain,
            role: presentation_surface::Role::Viewer,
            control_id: id,
        },
        labels,
        repaint,
    )
}
/// Complete modal viewer shared by source owners. IDs and actions stay with each owner.
pub struct PanelIds {
    pub image: &'static str,
    pub previous: &'static str,
    pub next: &'static str,
    pub close: &'static str,
    pub annotate: &'static str,
    pub upscale: [&'static str; 3],
}
pub fn panel<'a, Message: Clone + 'a>(
    selected: u32,
    image: Element<'a, Message>,
    source: Element<'a, Message>,
    ids: PanelIds,
    previous: Option<Message>,
    next: Option<Message>,
    close: Option<Message>,
    annotate: Option<Message>,
    active: Option<crate::generated::UpscaleKernel>,
    pending: Option<crate::generated::UpscaleKernel>,
    upscale_available: bool,
    upscale_requested: impl Fn(crate::generated::UpscaleKernel) -> Message,
) -> Element<'a, Message> {
    let upscale = upscale_controls(
        ids.upscale,
        active,
        pending,
        upscale_available,
        upscale_requested,
    );
    let panel = container(
        column![
            row![
                text(format!("Sample #{}", selected)).size(20),
                space::horizontal(),
                button("Previous")
                    .focusable()
                    .id(ids.previous)
                    .on_press_maybe(previous),
                button("Next").focusable().id(ids.next).on_press_maybe(next),
                button("Close")
                    .focusable()
                    .id(ids.close)
                    .on_press_maybe(close)
                    .padding([2, 9]),
            ]
            .spacing(7)
            .align_y(Center),
            source,
            container(image)
                .id(ids.image)
                .width(Fill)
                .height(Fill)
                .style(crate::fluent_theme::container_workspace),
            row![text("Upscale"), upscale,].spacing(7).align_y(Center),
            row![
                button("Open in Annotation")
                    .focusable()
                    .id(ids.annotate)
                    .on_press_maybe(annotate)
                    .style(crate::fluent_theme::button_primary),
                space::horizontal(),
                text("Ctrl-wheel to zoom · right-drag to pan")
                    .size(12)
                    .style(crate::fluent_theme::text_secondary),
            ]
            .spacing(7)
            .align_y(Center),
        ]
        .spacing(10),
    )
    .padding(Padding::from([14, 14]))
    .width(Length::FillPortion(4))
    .height(Length::FillPortion(4))
    .style(crate::fluent_theme::container_modal);

    opaque(
        container(panel)
            .padding(32)
            .center(Fill)
            .width(Fill)
            .height(Fill)
            .style(|_theme| iced::widget::container::Style {
                background: Some(iced::Color::BLACK.into()),
                ..Default::default()
            }),
    )
    .into()
}
fn upscale_controls<'a, Message: Clone + 'a>(
    ids: [&'static str; 3],
    active: Option<crate::generated::UpscaleKernel>,
    pending: Option<crate::generated::UpscaleKernel>,
    upscale_available: bool,
    upscale_requested: impl Fn(crate::generated::UpscaleKernel) -> Message,
) -> Element<'a, Message> {
    let upscale = crate::generated::UPSCALE_KERNEL_VALUES
        .iter()
        .copied()
        .zip(ids)
        .fold(row![].spacing(5), |row, (kernel, id)| {
            row.push(
                button(text(if pending == Some(kernel) {
                    format!("{}…", upscale_label(kernel))
                } else {
                    upscale_label(kernel).to_owned()
                }))
                .style(if active == Some(kernel) {
                    crate::fluent_theme::button_primary
                } else {
                    crate::fluent_theme::button_secondary
                })
                .focusable()
                .id(id)
                .on_press_maybe(upscale_available.then(|| upscale_requested(kernel))),
            )
        });
    upscale.into()
}
#[derive(Debug, Clone)]
pub enum ProductAction {
    Annotate,
    Upscale(crate::generated::UpscaleKernel),
}
pub fn product_actions<'a>(
    page: crate::generated::FeatureId,
    annotation_available: bool,
    active: Option<crate::generated::UpscaleKernel>,
    requested: Option<crate::generated::UpscaleKernel>,
    upscale_available: bool,
) -> [Element<'a, ProductAction>; 2] {
    let (annotate, upscale) = match page {
        crate::generated::FeatureId::Live => (
            "live.annotate",
            [
                "live.upscale.basic",
                "live.upscale.fast",
                "live.upscale.neural",
            ],
        ),
        _ => (
            "predict.annotate",
            [
                "predict.upscale.basic",
                "predict.upscale.fast",
                "predict.upscale.neural",
            ],
        ),
    };
    let pending = requested.filter(|kernel| Some(*kernel) != active);
    [
        row![
            text("Upscale"),
            upscale_controls(
                upscale,
                active,
                pending,
                upscale_available,
                ProductAction::Upscale
            )
        ]
        .spacing(5)
        .align_y(Center)
        .into(),
        button("Open in Annotation")
            .focusable()
            .id(annotate)
            .on_press_maybe(annotation_available.then_some(ProductAction::Annotate))
            .into(),
    ]
}
pub fn upscale_label(kernel: crate::generated::UpscaleKernel) -> &'static str {
    match kernel {
        crate::generated::UpscaleKernel::Default => "Basic",
        crate::generated::UpscaleKernel::ShiftLut => "Fast",
        crate::generated::UpscaleKernel::RealPlksr => "Neural",
    }
}

/// Source owners provide cohesive groups; wrapping preserves natural typography sizes.
pub fn control_groups<'a, Message: 'a>(
    groups: impl IntoIterator<Item = Element<'a, Message>>,
) -> Element<'a, Message> {
    iced::widget::Row::with_children(groups)
        .spacing(20)
        .align_y(Center)
        .wrap()
        .into()
}
/// Reserve the exact responsive control layout beneath an opaque detail panel.
/// This subtree supplies measurement only: no widget identities, input, or drawing
/// are exposed, so only the detail controls participate in widget operations.
pub fn control_footprint<'a, Message: 'a>(controls: Element<'a, Message>) -> Element<'a, Message> {
    Element::new(ControlFootprint(controls))
}
struct ControlFootprint<'a, Message>(Element<'a, Message>);
impl<Message> iced::advanced::Widget<Message, crate::fluent_theme::Theme, iced::Renderer>
    for ControlFootprint<'_, Message>
{
    fn diff(&mut self, tree: &mut iced::advanced::widget::Tree) {
        tree.diff_children(std::slice::from_mut(&mut self.0));
    }
    fn size(&self) -> iced::Size<Length> {
        self.0.as_widget().size()
    }
    fn layout(
        &mut self,
        tree: &mut iced::advanced::widget::Tree,
        renderer: &iced::Renderer,
        limits: &iced::advanced::layout::Limits,
    ) -> iced::advanced::layout::Node {
        self.0
            .as_widget_mut()
            .layout(&mut tree.children[0], renderer, limits)
    }
    fn draw(
        &self,
        _tree: &iced::advanced::widget::Tree,
        _renderer: &mut iced::Renderer,
        _theme: &crate::fluent_theme::Theme,
        _style: &iced::advanced::renderer::Style,
        _layout: iced::advanced::Layout<'_>,
        _cursor: iced::advanced::mouse::Cursor,
        _viewport: &iced::Rectangle,
    ) {
    }
}
