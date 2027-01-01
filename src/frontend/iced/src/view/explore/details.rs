use super::{classes, filter_edit};
use crate::fluent_theme::Element;
use crate::generated::{
    ExploreClassSelectionMode, ExploreExportStatus, ExploreSnapshot, FeatureId,
};
use crate::studio::explore_details::{self as site, Action};
use crate::view::workflow::output;
use crate::view_model::{ApplicationModel, ExploreModel};

/// Actions available from Explore’s details and export pane.
#[derive(Debug, Clone)]
pub enum Message {
    /// Export samples matching settled selection criteria.
    Export,
    /// Request cancellation of a running export.
    CancelExport,
    /// Change how the export destination is resolved.
    Output(
        /// Automatic output choice or path picker request.
        crate::view::workflow::output::Message,
    ),
    /// Change class visibility independently of sample inclusion.
    Classes(
        /// Class membership change applied to the overlay selection.
        classes::Edit,
    ),
}

/// Route output and class edits, rejecting export while settings or filters remain pending.
pub(super) fn update(
    state: &super::state::State,
    model: &ExploreModel,
    settings: &mut crate::view::settings::SettingsModel,
    message: Message,
) -> Result<super::Outcome, String> {
    use super::Outcome;
    match message {
        Message::Export => {
            if state.filter_pending() || settings.has_local_edits() {
                return Err("Wait for Explore edits to finish before exporting.".into());
            }
            Ok(Outcome::ExportRequested)
        }
        Message::CancelExport => Ok(Outcome::CancelExportRequested),
        Message::Output(output::Message::Auto(value)) => Ok(Outcome::SettingsEdited(
            output::automatic(settings, crate::generated::FeatureId::Explore, value)?,
        )),
        Message::Output(output::Message::Browse(id)) => Ok(Outcome::DialogRequested(id)),
        Message::Classes(edit) => Ok(Outcome::FilterEdited(filter_edit(
            state,
            model,
            |request| {
                edit.apply(&mut request.overlay.classselection, model.class_count());
            },
        )?)),
    }
}

/// Information and export controls for the installed dataset.
pub(crate) struct ExploreDetails<'a> {
    /// Borrowed dataset facts including export progress.
    pub(crate) snapshot: Option<&'a ExploreSnapshot>,
    /// Featured image preferred over the selected or inspected sample.
    pub(crate) selected: Option<u32>,
    /// Number of class names in a ready dataset, otherwise zero.
    pub(crate) total: usize,
    /// Installed overlay selection count when the dataset is ready.
    pub(crate) summary: String,
    /// Abbreviated class names for explicit subset selections.
    pub(crate) subset: Option<Subset>,
    /// Export is running or cancellation is in progress.
    pub(crate) running: bool,
    /// A settings draft has been installed.
    pub(crate) configured: bool,
    /// The current export still accepts cancellation.
    pub(crate) cancel: bool,
    /// Show additional rendering information in this pane.
    pub(crate) expanded: bool,
}

impl crate::studio::Page for ExploreDetails<'_> {
    /// Associate sample and output details with Explore.
    const FEATURE: FeatureId = FeatureId::Explore;
}

/// Compact display of an explicitly selected class subset.
pub(crate) struct Subset {
    /// Resolved names among the first three selected indices.
    pub(crate) names: String,
    /// Additional selected classes omitted from the text.
    pub(crate) extra: usize,
}

impl Subset {
    /// Summarize an explicit subset and omit all-or-none selections.
    fn from(snapshot: &ExploreSnapshot) -> Option<Self> {
        let selection = &snapshot.overlay.classselection;
        if selection.mode != ExploreClassSelectionMode::Subset {
            return None;
        }
        let catalog = &snapshot.dataset.classnames;
        let mut count = 0;
        let mut names = String::new();
        for name in selection
            .classes
            .iter()
            .take(3)
            .filter_map(|&index| catalog.get(index as usize))
        {
            if count > 0 {
                names.push_str(", ");
            }
            names.push_str(&name.value);
            count += 1;
        }
        Some(Self {
            names,
            extra: selection
                .selected_count(catalog.len())
                .saturating_sub(count),
        })
    }
}

/// Render sample information with separate overlay selection and output controls.
pub(super) fn view<'a>(
    state: &'a super::state::State,
    model: &'a ApplicationModel,
    settings: &'a crate::view::settings::SettingsModel,
    featured: Option<u32>,
) -> Element<'a, super::Message> {
    let snapshot = model.explore.snapshot.as_ref();
    let filter = state.presented_filter(snapshot);
    let available = !settings.has_local_edits() && model.explore_mutation_available();
    let selection = classes::ExploreClasses::new(
        snapshot,
        filter.map(|request| &request.overlay.classselection),
        &state.visible_search,
        available,
    );
    let output = output::WorkflowOutput::new(FeatureId::Explore, model, settings, None);
    let ready = snapshot.filter(|value| value.ready);
    let total = ready.map_or(0, |value| value.dataset.classnames.len());
    let data = ExploreDetails {
        snapshot,
        selected: featured.or_else(|| {
            ready.and_then(|s| {
                s.selectedimage
                    .or_else(|| state.inspected_image(s.dataset.identity))
            })
        }),
        total,
        summary: ready.map_or_else(String::new, |value| {
            classes::summary(&value.overlay.classselection, total)
        }),
        subset: ready.and_then(Subset::from),
        running: snapshot.is_some_and(|value| {
            matches!(
                value.datasetexport.status,
                ExploreExportStatus::Running | ExploreExportStatus::Cancelling
            )
        }),
        configured: settings.draft.is_some(),
        cancel: model.explore_export_cancel_available(),
        expanded: state.render_details,
    };
    site::view(&site::State::default(), &data, &selection, &output).map(move |action| {
        super::Message::Details(match action {
            Action::DetailsRender(open) => return super::Message::RenderDetails(open),
            Action::DetailsCancel => Message::CancelExport,
            Action::OutputAuto(value) => Message::Output(output::Message::Auto(value)),
            Action::OutputBrowse => Message::Output(output::Message::Browse(output.target)),
            Action::SelectionAll => Message::Classes(classes::Edit::All),
            Action::SelectionClear => Message::Classes(classes::Edit::None),
            Action::SelectionSearch(query) => return super::Message::SearchVisible(query),
            Action::SelectionToggle(index, _checked) => {
                Message::Classes(classes::Edit::Toggle(index))
            }
        })
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view_model::test_support::explore_snapshot;

    #[test]
    fn overlay_class_toggle_is_one_generated_filter_update() {
        let mut model = ExploreModel::default();
        let mut snapshot = explore_snapshot();
        snapshot.ready = true;
        snapshot.dataset.classnames = vec![
            crate::generated::ClassName { value: "a".into() },
            crate::generated::ClassName { value: "b".into() },
        ];
        model.snapshot = Some(snapshot);
        let state = super::super::state::State::default();
        let super::super::Outcome::FilterEdited(request) = update(
            &state,
            &model,
            &mut Default::default(),
            Message::Classes(classes::Edit::Toggle(1)),
        )
        .unwrap() else {
            panic!("expected filter edit")
        };
        assert_eq!(
            request.overlay.classselection.mode,
            crate::generated::ExploreClassSelectionMode::Subset
        );
        assert_eq!(request.overlay.classselection.classes, vec![0]);
        assert_eq!(request.filter, model.snapshot.as_ref().unwrap().filter);
        let super::super::Outcome::FilterEdited(request) = update(
            &state,
            &model,
            &mut Default::default(),
            Message::Classes(classes::Edit::Toggle(2)),
        )
        .unwrap() else {
            panic!("expected a request for native overlay validation")
        };
        assert_eq!(request.overlay.classselection.classes, vec![0, 1, 2]);
    }
}
