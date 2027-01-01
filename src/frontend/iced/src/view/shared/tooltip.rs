use crate::fluent_theme::{Element, Theme};
use iced::time::Duration;
use iced::widget::{Responsive, Tooltip, tooltip};
use std::cell::Cell;

// Only construction is scoped. Each completed widget owns its immutable delay,
// including widgets that Iced constructs later while measuring a responsive view.
thread_local! {
    //// Construction-scoped tooltip delay, absent when tooltips are disabled.
    static DELAY: Cell<Option<Duration>> = Cell::new(configured_delay(None));
}

/// Install the UI delay for widget construction until the returned guard is dropped.
#[must_use]
pub(crate) fn appearance(ui: Option<&crate::generated::UiSettingsState>) -> impl Drop + use<> {
    crate::studio::local::replace(&DELAY, configured_delay(ui))
}

/// Resolve enabled defaults and clamp negative millisecond delays to zero.
fn configured_delay(ui: Option<&crate::generated::UiSettingsState>) -> Option<Duration> {
    let (enabled, milliseconds) = ui.map_or_else(
        || {
            (
                crate::generated::default_uishowtooltips().expect("native tooltip default"),
                crate::generated::default_uitooltipdelayms().expect("native delay default"),
            )
        },
        |ui| (ui.showtooltips, ui.tooltipdelayms),
    );
    enabled.then(|| Duration::from_millis(milliseconds.max(0) as u64))
}

/// Capture tooltip timing and Studio context for later responsive widget construction.
pub(crate) fn responsive<'a, M: 'a, E: Into<Element<'a, M>> + 'a>(
    build: impl Fn(iced::Size) -> E + 'a,
) -> Responsive<'a, M, Theme> {
    let delay = DELAY.get();
    let build = crate::studio::local::capture(crate::studio::motion::capture(build));
    iced::widget::responsive(move |size| {
        crate::studio::local::scoped(&DELAY, delay, || build(size).into())
    })
}

/// The overlay paints its label without participating in pointer hit testing.
/// Use `for_target` for data rows or actions that share a positional widget slot.
pub(crate) fn passive<'a, M: 'a>(
    target: impl Into<Element<'a, M>>,
    label: impl Into<Element<'a, M>>,
) -> Tooltip<'a, M, Theme> {
    tooltip(target, label, tooltip::Position::Top)
        .delay(DELAY.get())
        .padding(crate::studio::TOOLTIP_PADDING)
        .gap(crate::studio::TOOLTIP_GAP)
        .snap_within_viewport(true)
        .style(|theme| {
            let mut style = crate::fluent_theme::container_bordered_box(theme);
            style.background = Some(theme.tokens().neutral_background1.scale_alpha(0.96).into());
            style
        })
}
