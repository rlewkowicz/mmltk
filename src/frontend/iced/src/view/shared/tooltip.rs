use crate::fluent_theme::{Element, Theme};
use iced::widget::{Tooltip, tooltip};

/// The overlay paints its label without participating in pointer hit testing.
pub(crate) fn passive<'a, M: 'a>(
    target: impl Into<Element<'a, M>>,
    label: impl Into<Element<'a, M>>,
) -> Tooltip<'a, M, Theme> {
    tooltip(target, label, tooltip::Position::Top)
        .padding(6)
        .gap(4)
        .snap_within_viewport(true)
        .style(|theme| {
            let mut style = crate::fluent_theme::container_bordered_box(theme);
            style.background = Some(theme.tokens().neutral_background1.scale_alpha(0.96).into());
            style
        })
}
