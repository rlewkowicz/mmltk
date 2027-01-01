//! Shared image geometry and controls; source selection and product policy stay local.
/// Fits image content and interactive overlays to identical proportions.
mod fitted;
use crate::fluent_theme::Element;
use crate::generated::UpscaleKernel;
use crate::presentation_surface::{self, Surface};
pub use fitted::view as fitted;
use iced::Length;
/// Render a contained viewer surface with optional input, labels and frame timing.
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
    /// Owner-supplied identity for the displayed image region.
    pub image: &'static str,
    /// Identifies navigation to the preceding image.
    pub previous: &'static str,
    /// Identifies navigation to the following image.
    pub next: &'static str,
    /// Targets dismissal of this owner’s viewer.
    pub close: &'static str,
    /// Targets annotation import for the displayed image.
    pub annotate: &'static str,
}
/// Compose a modal viewer with caller-supplied actions and optional navigation.
pub fn panel<'a, Message: Clone + 'a>(
    selected: u32,
    image: Element<'a, Message>,
    source: Element<'a, Message>,
    ids: PanelIds,
    previous: Option<Message>,
    next: Option<Message>,
    close: Option<Message>,
    annotate: Option<Message>,
    picker: UpscaleOptions,
    upscale_requested: impl Fn(UpscaleKernel) -> Message + 'a,
) -> Element<'a, Message> {
    let upscale = upscale_controls(picker, upscale_requested);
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

/// Translate an enlargement choice through the source owner’s message constructor.
fn upscale_controls<'a, Message: Clone + 'a>(
    picker: UpscaleOptions,
    upscale_requested: impl Fn(UpscaleKernel) -> Message + 'a,
) -> Element<'a, Message> {
    use crate::studio::upscale_options as site;
    site::view(&site::State::default(), &picker).map(move |action| match action {
        site::Action::PickerChoose(kernel) => upscale_requested(kernel),
    })
}

/// Owner-specific widget identities for available upscale methods.
pub(crate) struct UpscaleIds {
    /// Identifies the default enlargement algorithm.
    pub(crate) basic: &'static str,
    /// Identifies the fast lookup-based algorithm.
    pub(crate) fast: &'static str,
    /// Identifies the neural enlargement algorithm.
    pub(crate) neural: &'static str,
}

/// Use control identities scoped to live image inspection.
pub(crate) const LIVE_UPSCALE: UpscaleIds = UpscaleIds {
    basic: "live.upscale.basic",
    fast: "live.upscale.fast",
    neural: "live.upscale.neural",
};

/// Use control identities scoped to prediction results.
pub(crate) const PREDICT_UPSCALE: UpscaleIds = UpscaleIds {
    basic: "predict.upscale.basic",
    fast: "predict.upscale.fast",
    neural: "predict.upscale.neural",
};

/// Tracks displayed and pending enlargement methods independently.
pub(crate) struct UpscaleOptions {
    /// Widget identities supplied by the current image owner.
    ids: UpscaleIds,
    /// Kernel producing the presently displayed image.
    active: Option<UpscaleKernel>,
    /// Requested or acknowledged kernel awaiting display.
    pending: Option<UpscaleKernel>,
    /// Permit another upscale request when admitted by the owner.
    pub(crate) enabled: bool,
}
impl crate::studio::Global for UpscaleOptions {}

/// Single kernel control projected for the shared picker.
pub(crate) struct KernelOption {
    /// Stable widget identity for this particular algorithm.
    pub(crate) id: &'static str,
    /// Generated kernel submitted by the picker.
    pub(crate) kernel: UpscaleKernel,
    /// Concise display name for this method.
    pub(crate) label: &'static str,
    /// This method produced the displayed result.
    pub(crate) active: bool,
    /// This method awaits a newly presented result.
    pub(crate) pending: bool,
}
impl UpscaleOptions {
    /// Prefer a distinct requested kernel over the worker’s pending selection.
    pub(crate) fn new(
        ids: UpscaleIds,
        active: Option<UpscaleKernel>,
        requested: Option<UpscaleKernel>,
        enabled: bool,
        pending_snapshot: Option<UpscaleKernel>,
    ) -> Self {
        let pending = requested
            .filter(|kernel| Some(*kernel) != active)
            .or(pending_snapshot);
        Self {
            ids,
            active,
            pending,
            enabled,
        }
    }

    /// Yield every generated kernel with its label, identity and selection flags.
    pub(crate) fn iter(&self) -> impl Iterator<Item = KernelOption> {
        crate::generated::UPSCALE_KERNEL_VALUES
            .iter()
            .copied()
            .map(|kernel| {
                let (label, id) = match kernel {
                    UpscaleKernel::Default => ("Basic", self.ids.basic),
                    UpscaleKernel::ShiftLut => ("Fast", self.ids.fast),
                    UpscaleKernel::RealPlksr => ("Neural", self.ids.neural),
                };
                KernelOption {
                    id,
                    kernel,
                    label,
                    active: self.active == Some(kernel),
                    pending: self.pending == Some(kernel),
                }
            })
    }
}

/// Source-independent action emitted by the image product controls.
#[derive(Debug, Clone)]
pub enum ProductAction {
    /// Request annotation of the displayed product.
    Annotate,
    /// Request enlargement with the chosen algorithm.
    Upscale(
        /// Kernel selected by the product viewer.
        UpscaleKernel,
    ),
}
/// Return enlargement controls and a conditionally enabled annotation button.
pub fn product_controls<'a>(
    annotate: &'static str,
    annotation_label: &'static str,
    annotation_available: bool,
    picker: UpscaleOptions,
) -> [Element<'a, ProductAction>; 2] {
    [
        crate::studio::upscale_row::view(upscale_controls(picker, ProductAction::Upscale)),
        crate::studio::tool_button::view(
            annotate.into(),
            annotation_label.into(),
            annotation_available.then_some(ProductAction::Annotate),
        ),
    ]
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
/// Measures responsive controls behind an opaque viewer without exposing input or drawing.
struct ControlFootprint<'a, Message>(
    /// Wrapped control subtree retained exclusively for sizing.
    Element<'a, Message>,
);
impl<Message> iced::advanced::Widget<Message, crate::fluent_theme::Theme, iced::Renderer>
    for ControlFootprint<'_, Message>
{
    /// Reconcile the measured child’s tree across layout changes.
    fn diff(&mut self, tree: &mut iced::advanced::widget::Tree) {
        tree.diff_children(std::slice::from_mut(&mut self.0));
    }
    /// Use the wrapped control’s requested dimensions.
    fn size(&self) -> iced::Size<Length> {
        self.0.as_widget().size()
    }
    /// Measure the original controls under the provided limits.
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
    /// Leave the reserved area visually empty.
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
