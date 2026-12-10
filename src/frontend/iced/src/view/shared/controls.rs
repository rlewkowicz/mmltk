use crate::fluent_theme::{CONTROL_GAP, Element, Theme, button_secondary};
use iced::widget::{Button, Checkbox, Grid, Radio, button, checkbox, radio, text};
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

pub(crate) fn selected_cell<'a, M: Clone + 'a>(
    id: impl Into<iced::widget::Id>,
    content: impl Into<Element<'a, M>>,
    selected: bool,
    action: Option<M>,
) -> Button<'a, M, Theme> {
    action_cell(content, action).id(id).style(if selected {
        crate::fluent_theme::button_primary
    } else {
        button_secondary
    })
}

/// Workflow radios retain their press-time acknowledgement for unavailable edits.
pub(crate) fn radio_choice<'a, M: Clone + 'a>(
    id: impl Into<iced::widget::Id>,
    label: &str,
    selected: bool,
    action: Option<M>,
    ignored: M,
) -> Radio<'a, M, Theme> {
    let enabled = action.is_some();
    radio(label, true, Some(selected), move |_| {
        action.unwrap_or(ignored)
    })
    .id(id)
    .focusable(enabled)
    .style(if enabled {
        iced_fluent_theme::radio::default
    } else {
        iced_fluent_theme::radio::disabled
    })
}

pub(crate) fn choice<'a, M: Clone + 'a>(
    id: String,
    label: impl Into<String>,
    selected: bool,
    action: Option<M>,
) -> Element<'a, M> {
    selected_cell(id, text(label.into()), selected, action).into()
}

/// Keep summary controls in place. Only the editor for a replacement identity
/// starts a fresh widget tree; reflow changes its position without remounting it.
pub(crate) fn summary_detail<'a, M: 'a>(
    summaries: Grid<'a, M, Theme>,
    visible: bool,
    editor: Option<(usize, String, Element<'a, M>)>,
) -> Element<'a, M> {
    match editor {
        Some((index, id, content)) => {
            summaries.detail_after(index, super::disclosure(id, visible, content))
        }
        None => summaries.detail_after(0, iced::widget::space().height(0)),
    }
    .into()
}
