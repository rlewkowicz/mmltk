use crate::fluent_theme::{Element, Theme};
use iced::widget::{Column, canvas, space, stack};
use iced::{Color, Fill, Point, Rectangle, mouse};
use std::cell::Cell;

/// A pair reflows inside its existing grid. The canvas occupies that pair's
/// measured bounds and yields all input to the controls underneath.
pub(crate) fn paired_groups<'a, M: 'a>(
    minimum_width: f32,
    gap: f32,
    groups: impl IntoIterator<Item = Element<'a, M>>,
) -> Element<'a, M> {
    let mut groups = groups.into_iter();
    let mut rows = Column::new().spacing(gap);
    while let Some(left) = groups.next() {
        let pair = iced::widget::Grid::new()
            .responsive_columns(minimum_width, 2)
            .height(iced::Length::Shrink)
            .spacing(gap)
            .push(left);
        if let Some(right) = groups.next() {
            rows = rows.push(stack![
                pair.push(right),
                canvas(Separator(minimum_width * 2.0 + gap))
                    .width(Fill)
                    .height(Fill)
            ]);
        } else {
            rows = rows.push(pair.push(space().width(Fill).height(0)));
        }
    }
    rows.into()
}

/// Draws a centered divider only while two control groups fit side by side.
struct Separator(
    /// Minimum combined row width in logical pixels required to show the divider.
    f32,
);

impl<M> canvas::Program<M, Theme> for Separator {
    /// Cache the divider geometry and remember its theme-dependent color.
    type State = (canvas::Cache, Cell<Option<Color>>);

    /// Paint a tapered vertical stroke when the available width meets the paired layout threshold.
    fn draw(
        &self,
        (cache, previous): &Self::State,
        renderer: &iced::Renderer,
        theme: &Theme,
        bounds: Rectangle,
        _: mouse::Cursor,
    ) -> Vec<canvas::Geometry> {
        if bounds.width < self.0 {
            return Vec::new();
        }
        let gray = if theme.is_dark() { 0x76 } else { 0x9a };
        let color = Color::from_rgb8(gray, gray, gray).scale_alpha(0.75);
        if previous.replace(Some(color)) != Some(color) {
            cache.clear();
        }
        vec![cache.draw(renderer, bounds.size(), |frame| {
            let x = bounds.width * 0.5;
            let y = bounds.height * 0.5;
            let half = bounds.height * 0.375;
            let taper = canvas::Path::new(|p| {
                p.move_to(Point::new(x - 0.5, y - half));
                p.line_to(Point::new(x + 0.5, y - half));
                p.line_to(Point::new(x + 1.5, y));
                p.line_to(Point::new(x + 0.5, y + half));
                p.line_to(Point::new(x - 0.5, y + half));
                p.line_to(Point::new(x - 1.5, y));
                p.close();
            });
            frame.fill(&taper, color);
        })]
    }
}
