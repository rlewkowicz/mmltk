use crate::fluent_theme::{CONTROL_GAP, Element, Theme, button_secondary};
use iced::widget::{Button, Checkbox, Grid, button, checkbox};
use iced::{Fill, Length};

/// Reflow only the measured child positions. Drafts, focus and pointer custody
/// remain in the same child tree at every column count.
pub(crate) fn grid<'a, M>(minimum_width: f32, maximum_columns: usize) -> Grid<'a, M, Theme> {
    Grid::new()
        .responsive_columns(minimum_width, maximum_columns)
        .height(Length::Shrink)
        .spacing(CONTROL_GAP)
}

pub(crate) fn action_cell<'a, M: Clone + 'a>(
    content: impl Into<Element<'a, M>>,
    action: Option<M>,
) -> Button<'a, M, Theme> {
    button(content)
        .focusable()
        .width(Fill)
        .padding([5, 8])
        .style(button_secondary)
        .on_press_maybe(action)
}

pub(crate) fn toggle_cell<'a, M: Clone + 'a>(
    label: &'a str,
    checked: bool,
    enabled: bool,
    change: impl Fn(bool) -> M + 'a,
) -> Checkbox<'a, M, Theme> {
    checkbox(checked)
        .label(label)
        .focusable()
        .width(Fill)
        .padding([5, 8])
        .on_toggle_maybe(enabled.then_some(change))
}
