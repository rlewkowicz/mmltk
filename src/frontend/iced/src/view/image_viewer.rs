//! Shared image geometry and controls; source selection and product policy stay local.
mod fitted;
use crate::fluent_theme::Element;
use crate::presentation_surface::{self, Surface};
pub use fitted::view as fitted;
use iced::Length;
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
    upscale_requested: impl Fn(crate::generated::UpscaleKernel) -> Message + 'a,
) -> Element<'a, Message> {
    let upscale = upscale_controls(
        ids.upscale,
        active,
        pending,
        upscale_available,
        upscale_requested,
    );
    crate::studio::viewer_panel::view(
        selected,
        ids.image.into(),
        ids.previous.into(),
        ids.next.into(),
        ids.close.into(),
        ids.annotate.into(),
        previous,
        next,
        close,
        annotate,
        image,
        source,
        upscale,
    )
}

fn upscale_controls<'a, Message: Clone + 'a>(
    ids: [&'static str; 3],
    active: Option<crate::generated::UpscaleKernel>,
    pending: Option<crate::generated::UpscaleKernel>,
    upscale_available: bool,
    upscale_requested: impl Fn(crate::generated::UpscaleKernel) -> Message + 'a,
) -> Element<'a, Message> {
    use crate::studio::upscale_options as site;
    let picker = UpscaleOptions {
        ids,
        active,
        pending,
        enabled: upscale_available,
    };
    site::view(&site::State::default(), &picker).map(move |action| match action {
        site::Action::PickerChoose(kernel) => upscale_requested(kernel),
    })
}

pub(crate) struct UpscaleOptions {
    ids: [&'static str; 3],
    active: Option<crate::generated::UpscaleKernel>,
    pending: Option<crate::generated::UpscaleKernel>,
    pub(crate) enabled: bool,
}
impl crate::studio::Global for UpscaleOptions {}

pub(crate) struct KernelOption {
    pub(crate) id: &'static str,
    pub(crate) kernel: crate::generated::UpscaleKernel,
    pub(crate) label: &'static str,
    pub(crate) active: bool,
    pub(crate) pending: bool,
}
impl UpscaleOptions {
    pub(crate) fn iter(&self) -> impl Iterator<Item = KernelOption> {
        crate::generated::UPSCALE_KERNEL_VALUES
            .iter()
            .copied()
            .zip(self.ids)
            .map(|(kernel, id)| KernelOption {
                id,
                kernel,
                label: upscale_label(kernel),
                active: self.active == Some(kernel),
                pending: self.pending == Some(kernel),
            })
    }
}
#[derive(Debug, Clone)]
pub enum ProductAction {
    Annotate,
    Upscale(crate::generated::UpscaleKernel),
}
pub fn product_actions<'a>(
    page: crate::generated::FeatureId,
    annotation_label: &'static str,
    annotation_available: bool,
    active: Option<crate::generated::UpscaleKernel>,
    requested: Option<crate::generated::UpscaleKernel>,
    upscale_available: bool,
) -> Element<'a, ProductAction> {
    let [scale, annotate] = product_controls(
        page,
        annotation_label,
        annotation_available,
        active,
        requested,
        upscale_available,
    );
    crate::studio::image_tools::view(scale, annotate)
}

pub fn product_controls<'a>(
    page: crate::generated::FeatureId,
    annotation_label: &'static str,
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
        crate::studio::upscale_row::view(upscale_controls(
            upscale,
            active,
            pending,
            upscale_available,
            ProductAction::Upscale,
        )),
        crate::studio::tool_button::view(
            annotate.into(),
            annotation_label.into(),
            annotation_available.then_some(ProductAction::Annotate),
        ),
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
pub fn control_groups<'a, Message: Clone + 'a>(
    groups: impl IntoIterator<Item = Element<'a, Message>>,
) -> Element<'a, Message> {
    crate::studio::viewer_groups::view(groups.into_iter().collect())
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
