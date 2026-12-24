pub(crate) mod debounce;
pub(crate) mod deployment;
pub(crate) mod effect;
pub(crate) mod icons;
pub(crate) mod image_assist;
pub(crate) mod quad;
pub(crate) mod scroll;
pub(crate) mod separator;
pub(crate) mod source_transfer;
pub mod status_text;
pub(crate) mod tooltip;
pub use status_text::status_text;
pub mod transition;
pub use transition::disclosure;

pub(crate) struct Choices<T: 'static> {
    values: &'static [T],
    selected: Option<T>,
}

pub(crate) struct Choice<T> {
    pub(crate) kind: T,
    pub(crate) active: bool,
}

impl<T: Copy + Eq> Choices<T> {
    pub(crate) fn new(values: &'static [T], selected: Option<T>) -> Self {
        Self { values, selected }
    }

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
