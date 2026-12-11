use crate::fluent_theme::Element;
use crate::generated::{ExploreClassSelection, ExploreClassSelectionMode, ExploreSnapshot};
use crate::view::shared::controls::button;
use iced::widget::{checkbox, column, container, row, scrollable, space, text};
use iced::{Center, Fill, Length};

#[derive(Debug, Clone, Copy)]
pub enum Edit {
    All,
    None,
    Toggle(u32),
}

impl Edit {
    pub(super) fn apply(self, selection: &mut ExploreClassSelection, class_count: usize) {
        use ExploreClassSelectionMode as Mode;
        selection.mode = match self {
            Self::All => Mode::All,
            Self::None => Mode::None,
            Self::Toggle(index) => {
                let classes = &mut selection.classes;
                match selection.mode {
                    Mode::All => {
                        classes.clear();
                        classes.extend(0..class_count as u32);
                    }
                    Mode::None => classes.clear(),
                    Mode::Subset => {}
                }
                if let Some(position) = classes.iter().position(|value| *value == index) {
                    classes.remove(position);
                } else {
                    classes.push(index);
                    classes.sort_unstable();
                }
                if classes.is_empty() {
                    Mode::None
                } else if classes.len() == class_count {
                    Mode::All
                } else {
                    Mode::Subset
                }
            }
        };
        if selection.mode != Mode::Subset {
            selection.classes.clear();
        }
    }
}

pub(super) fn summary(selection: &ExploreClassSelection, total: usize) -> String {
    let count = selection.selected_count(total);
    match selection.mode {
        ExploreClassSelectionMode::All if count > 0 => format!("All {count} classes"),
        ExploreClassSelectionMode::Subset => format!("{count} of {total} classes"),
        ExploreClassSelectionMode::All | ExploreClassSelectionMode::None => "No classes".into(),
    }
}

pub(super) enum Checklist {
    Included,
    Visible,
}

impl Checklist {
    pub(super) fn view<'a>(
        self,
        snapshot: Option<&'a ExploreSnapshot>,
        selection: Option<&ExploreClassSelection>,
        enabled: bool,
    ) -> Element<'a, Edit> {
        let mut none = button("None")
            .focusable()
            .on_press_maybe(enabled.then_some(Edit::None));
        let (id, title) = match self {
            Self::Included => (super::FILTER_CLASSES_ID, text("Included classes")),
            Self::Visible => {
                none = none.id(super::OVERLAY_NONE_ID);
                (
                    super::OVERLAY_CLASSES_ID,
                    text("Visible classes")
                        .size(14)
                        .font(crate::fluent_theme::HEADING_FONT),
                )
            }
        };
        let header = row![
            title,
            space::horizontal(),
            button("All")
                .focusable()
                .on_press_maybe(enabled.then_some(Edit::All)),
            none
        ]
        .align_y(Center);
        let checklist: Element<'a, Edit> = if let Some((snapshot, selection)) =
            snapshot.zip(selection)
        {
            let dataset = &snapshot.dataset;
            let membership = selection.membership(dataset.classnames.len());
            let mut list = column![].spacing(3);
            for (index, name) in dataset.classnames.iter().enumerate() {
                list = list.push(
                    checkbox(membership[index])
                        .width(Fill)
                        .focusable()
                        .id(format!("{id}.{}.{index}", dataset.classcatalogidentity))
                        .label(name.value.as_str())
                        .on_toggle_maybe(enabled.then_some(move |_| Edit::Toggle(index as u32))),
                );
            }
            scrollable(list)
                .id(id)
                .height(Length::Shrink.max(176.0))
                .width(Fill)
                .style(crate::fluent_theme::scrollable_default)
                .into()
        } else {
            container(text("Class names appear after opening a dataset."))
                .id(id)
                .into()
        };
        column![crate::view::shared::card_header(header), checklist]
            .spacing(6)
            .into()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn summaries_identify_the_committed_selection_even_when_a_subset_covers_the_catalog() {
        use ExploreClassSelectionMode as Mode;
        for (mode, classes, total, expected) in [
            (Mode::All, vec![], 0, "No classes"),
            (Mode::All, vec![], 3, "All 3 classes"),
            (Mode::None, vec![], 3, "No classes"),
            (Mode::Subset, vec![2], 3, "1 of 3 classes"),
            (Mode::Subset, vec![0, 1], 2, "2 of 2 classes"),
        ] {
            assert_eq!(
                summary(&ExploreClassSelection { mode, classes }, total),
                expected
            );
        }
    }
}
