use crate::decoration::Decoration;
use crate::fluent_theme::Element;
use crate::presentation_surface::Surface;
use iced::advanced::layout;
use iced::{Fill, Length, Size};

/// Give the image and its input/overlay subtree the displayed content's exact
/// proportions. The parent still reserves room for its controls before fitting.
pub fn view<'a, Message: 'a>(
    surface: Option<Surface>,
    content: impl Into<Element<'a, Message>>,
) -> Element<'a, Message> {
    Fitted {
        extent: surface.map(Surface::display_extent),
    }
    .wrap(content.into())
}

struct Fitted {
    extent: Option<(u32, u32)>,
}

impl Decoration for Fitted {
    type State = ();
    fn size(&self, _: Size<Length>) -> Size<Length> {
        Size::new(Fill, Fill)
    }

    fn limits(&self, limits: &layout::Limits) -> layout::Limits {
        let fitted = self.extent.filter(|(w, h)| *w > 0 && *h > 0).map(|(w, h)| {
            let scale = (limits.max().width / w as f32).min(limits.max().height / h as f32);
            Size::new(
                (w as f32 * scale).min(limits.max().width),
                (h as f32 * scale).min(limits.max().height),
            )
        });
        fitted
            .filter(|size| size.width.is_finite() && size.height.is_finite())
            .map_or(*limits, |size| layout::Limits::new(size, size))
    }
}
