/// Coalesces trailing UI updates and rejects obsolete timer expirations.
pub(crate) mod debounce;
/// Presents deployment and calibration settings across supported workflows.
pub(crate) mod deployment;
pub(crate) mod effect;
/// Renders shared vector symbols for controls and navigation.
pub(crate) mod icons;
/// Converts pixel picks, brush strokes and numeric adjustments into image selection edits.
pub(crate) mod image_assist;
/// Resolves learning profile choices and display details.
pub(crate) mod learning_profiles;
pub(crate) mod quad;
pub(crate) mod scroll;
/// Draws separators between related interface sections.
pub(crate) mod separator;
/// Projects per-workflow data transfer choices for loading and calibration.
pub(crate) mod source_transfer;
pub mod status_text;
/// Applies current tooltip appearance and display preferences.
pub(crate) mod tooltip;
pub use status_text::status_text;
pub mod transition;
pub use transition::disclosure;

/// Pairs a static list of options with an optional selected value.
pub(crate) struct Choices<T: 'static> {
    /// Borrowed choices in their authored presentation order.
    values: &'static [T],
    /// Value marked active when found in the list.
    selected: Option<T>,
}

/// Associates one selectable value with its highlight state.
pub(crate) struct Choice<T> {
    /// Value dispatched when this choice is selected.
    pub(crate) kind: T,
    /// Whether the value matches the current selection.
    pub(crate) active: bool,
}

impl<T: Copy + Eq> Choices<T> {
    /// Bind the ordered values to an optional selection without copying the list.
    pub(crate) fn new(values: &'static [T], selected: Option<T>) -> Self {
        Self { values, selected }
    }

    /// Yield each option with its selection flag in original order.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Choice<T>> {
        self.values.iter().copied().map(|kind| Choice {
            kind,
            active: self.selected == Some(kind),
        })
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn divider_uses_the_current_panel_outline_and_full_width() {
        for dark in [false, true] {
            let theme = crate::fluent_theme::app_theme(dark);
            let style = crate::fluent_theme::card_section_divider(&theme);
            assert_eq!(
                style.color,
                crate::fluent_theme::container_card(&theme).border.color
            );
            for width in [160.0, 240.0] {
                assert_eq!(style.fill_mode.fill(width), (0.0, width));
            }
        }
    }
}
