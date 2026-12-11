use super::controls;
use crate::fluent_theme::{CONTROL_GAP, Element, Theme};
use iced::widget::{Column, canvas, space, stack};
use iced::{Color, Fill, Point, Rectangle, mouse};
use std::cell::Cell;

/// A pair reflows inside its existing grid. The canvas occupies that pair's
/// measured bounds and yields all input to the controls underneath.
pub(crate) fn paired_groups<'a, M: 'a>(
    minimum_width: f32,
    groups: impl IntoIterator<Item = Element<'a, M>>,
) -> Element<'a, M> {
    let mut groups = groups.into_iter();
    let mut rows = Column::new().spacing(CONTROL_GAP);
    while let Some(left) = groups.next() {
        let pair = controls::grid(minimum_width, 2).push(left);
        if let Some(right) = groups.next() {
            rows = rows.push(stack![
                pair.push(right),
                canvas(Separator(minimum_width)).width(Fill).height(Fill)
            ]);
        } else {
            rows = rows.push(pair.push(space().width(Fill).height(0)));
        }
    }
    rows.into()
}

struct Separator(f32);

impl<M> canvas::Program<M, Theme> for Separator {
    type State = (canvas::Cache, Cell<Option<Color>>);

    fn draw(
        &self,
        (cache, previous): &Self::State,
        renderer: &iced::Renderer,
        theme: &Theme,
        bounds: Rectangle,
        _: mouse::Cursor,
    ) -> Vec<canvas::Geometry> {
        if bounds.width < self.0 * 2.0 + CONTROL_GAP {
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
