use crate::fluent_theme::{CONTROL_GAP, Element, Theme, button_secondary};
use iced::widget::{Button, Checkbox, Grid, Radio, checkbox, container, radio, row, text};
use iced::{Fill, Length};

/// Application button cadence. Component-specific width and styles remain local.
pub(crate) fn button<'a, M: 'a>(content: impl Into<Element<'a, M>>) -> Button<'a, M, Theme> {
    iced::widget::button(content)
        .height(Length::Shrink.min(32.0))
        .padding([7, 10])
        .style(button_secondary)
}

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
    button(container(content).center_x(Fill))
        .focusable()
        .width(Fill)
        .padding([7, 8])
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

fn selection_style(
    selected: bool,
) -> fn(&Theme, iced::widget::button::Status) -> iced::widget::button::Style {
    if selected {
        crate::fluent_theme::button_selected
    } else {
        button_secondary
    }
}

pub(crate) fn selected_cell<'a, M: Clone + 'a>(
    id: impl Into<iced::widget::Id>,
    content: impl Into<Element<'a, M>>,
    selected: bool,
    action: Option<M>,
) -> Button<'a, M, Theme> {
    action_cell(content, action)
        .id(id)
        .style(selection_style(selected))
}

/// A labeled toggle for an editor or option sheet. The arrow follows its disclosure.
pub(crate) fn disclosure_button<'a, M: Clone + 'a>(
    id: impl Into<iced::widget::Id>,
    label: impl iced::widget::text::IntoFragment<'a>,
    open: bool,
    change: M,
) -> Button<'a, M, Theme> {
    let content = row![
        text(label),
        super::icons::Icon::Disclosure(open).view(open, true)
    ]
    .align_y(iced::Center)
    .spacing(CONTROL_GAP);
    button(content)
        .id(id)
        .focusable()
        .padding([4, 8])
        .style(selection_style(open))
        .on_press(change)
}

pub(crate) fn icon_action<'a, M: Clone + 'a>(
    id: impl Into<iced::widget::Id>,
    icon: super::icons::Icon,
    label: impl iced::widget::text::IntoFragment<'a>,
    selected: bool,
    action: Option<M>,
) -> Element<'a, M> {
    let id = id.into();
    let name = label.into_fragment();
    let glyph = icon.view(selected, action.is_some());
    let target = button(container(glyph).center(Fill))
        .id(id.clone())
        .accessible_name(name.clone())
        .focusable()
        .width(36)
        .height(36)
        .padding(0)
        .style(selection_style(selected))
        .on_press_maybe(action);
    super::tooltip::passive(
        target,
        text(name).wrapping(iced::widget::text::Wrapping::WordOrGlyph),
    )
    .for_target(id)
    .show_on_focus()
    .into()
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
    selected_cell(
        id,
        text(label.into()).align_x(iced::Center),
        selected,
        action,
    )
    .into()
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
