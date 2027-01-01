use crate::generated::{ExploreClassSelection, ExploreClassSelectionMode, ExploreSnapshot};

/// Membership change for a sample or overlay class selection.
#[derive(Debug, Clone, Copy)]
pub enum Edit {
    /// Include every catalog entry independently of search text.
    All,
    /// Exclude every class in the catalog.
    None,
    /// Invert membership of a single catalog entry.
    Toggle(
        /// Zero-based index into the current class catalog.
        u32,
    ),
}

impl Edit {
    /// Apply a valid selection edit and collapse empty or complete subsets.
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

/// Describe selected class counts relative to the supplied total.
pub(super) fn summary(selection: &ExploreClassSelection, total: usize) -> String {
    let count = selection.selected_count(total);
    match selection.mode {
        ExploreClassSelectionMode::All if count > 0 => format!("All {count} classes"),
        ExploreClassSelectionMode::Subset => format!("{count} of {total} classes"),
        ExploreClassSelectionMode::All | ExploreClassSelectionMode::None => "No classes".into(),
    }
}

/// Searchable class controls with precomputed membership.
pub(crate) struct ExploreClasses<'a> {
    /// Snapshot borrowed only when a selection can be projected.
    catalog: Option<&'a ExploreSnapshot>,
    /// Per-class selection flags aligned with catalog order.
    membership: Vec<bool>,
    /// Local query used to narrow displayed class names.
    pub(crate) search: &'a str,
    /// Both a dataset snapshot and class selection are available.
    pub(crate) ready: bool,
    /// Admission permits individual class edits.
    pub(crate) enabled: bool,
    /// Allow selecting the entire catalog.
    pub(crate) all: bool,
    /// Allow clearing the entire class selection.
    pub(crate) clear: bool,
}

impl crate::studio::Page for ExploreClasses<'_> {
    /// Associate class controls with Explore layouts.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Explore;
}

/// One matching catalog entry with visibility and color.
pub(crate) struct Class<'a> {
    /// Catalog identity protecting class actions across dataset changes.
    pub(crate) catalog: u64,
    /// Original catalog position unaffected by search filtering.
    pub(crate) index: u32,
    /// Label borrowed from the installed dataset.
    pub(crate) name: &'a str,
    /// Optional palette color associated with this class.
    pub(crate) swatch: Option<iced::Color>,
    /// The current selection includes this entry.
    pub(crate) checked: bool,
}

impl<'a> ExploreClasses<'a> {
    /// Build membership flags when both catalog and selection exist.
    pub(super) fn new(
        snapshot: Option<&'a ExploreSnapshot>,
        selection: Option<&ExploreClassSelection>,
        search: &'a str,
        enabled: bool,
    ) -> Self {
        let catalog = snapshot.zip(selection);
        Self {
            catalog: catalog.map(|(snapshot, _)| snapshot),
            search,
            membership: catalog.map_or_else(Vec::new, |(snapshot, selection)| {
                selection.membership(snapshot.dataset.classnames.len())
            }),
            ready: catalog.is_some(),
            enabled,
            all: enabled,
            clear: enabled,
        }
    }

    /// Yield catalog rows matching the trimmed query with ASCII case ignored.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Class<'a>> {
        let query = self.search.trim().as_bytes();
        self.catalog.into_iter().flat_map(move |snapshot| {
            let dataset = &snapshot.dataset;
            dataset
                .classnames
                .iter()
                .zip(&self.membership)
                .enumerate()
                .filter(move |(_, (name, _))| {
                    query.is_empty()
                        || name
                            .value
                            .as_bytes()
                            .windows(query.len())
                            .any(|part| part.eq_ignore_ascii_case(query))
                })
                .map(move |(index, (name, checked))| Class {
                    catalog: dataset.classcatalogidentity,
                    index: index as u32,
                    name: &name.value,
                    swatch: dataset
                        .palette
                        .get(index)
                        .map(crate::presentation_surface::labels::class_color),
                    checked: *checked,
                })
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn searching_a_catalog_preserves_original_class_identity_and_membership() {
        let mut snapshot = crate::view_model::test_support::explore_snapshot();
        snapshot.dataset.classcatalogidentity = 73;
        snapshot.dataset.classnames = ["cat", "Road sign", "boat", "roadway"]
            .map(|text| crate::generated::ClassName { value: text.into() })
            .to_vec();
        let selection = ExploreClassSelection {
            mode: ExploreClassSelectionMode::Subset,
            classes: vec![3],
        };
        let rows = ExploreClasses::new(Some(&snapshot), Some(&selection), " ROAD ", true);
        assert_eq!(
            rows.iter()
                .map(|entry| (entry.catalog, entry.index, entry.name, entry.checked))
                .collect::<Vec<_>>(),
            [(73, 1, "Road sign", false), (73, 3, "roadway", true)]
        );
        let all = ExploreClasses::new(Some(&snapshot), Some(&selection), "", true);
        assert_eq!(all.iter().count(), 4);
        assert_eq!(all.iter().filter(|entry| entry.checked).count(), 1);
    }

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
