use super::{classes, filter_edit, settings_edit};
use crate::fluent_theme::Element;
use crate::generated::{self, FeatureId, SettingsLeafConstraint};
use crate::studio::explore_dataset::{self as site, Action};
use crate::view::settings::{EditSchedule, SettingsModel};
use crate::view::shared::Choices;
use crate::view_model::{ApplicationModel, ExploreModel};

#[derive(Debug, Clone)]
pub enum Message {
    Loading(crate::view::workflow::loading::Message),
    DeviceChanged(i32),
    OpenRequested,
    StopRequested,
    DialogRequested(u64),
    SourceSelected(crate::generated::ExploreDatasetSource),
    CustomSourceChanged(String),
    MinimumInstancesChanged(u32),
    MaximumInstancesChanged(u32),
    OrderSelected(crate::generated::ExploreOrder),
    ShuffleSeedChanged(u64),
    MinimumCompiledIndexChanged(u64),
    MaximumCompiledIndexChanged(u64),
    UnlimitedCompiledIndex,
    RequireBoxesToggled(bool),
    RequireMasksToggled(bool),
    Classes(classes::Edit),
    ClearFilters,
}

#[derive(Debug, Clone)]
pub(super) enum Outcome {
    OpenRequested,
    StopRequested,
    DialogRequested(u64),
    SettingsEdited(EditSchedule),
    FilterEdited(crate::generated::ExploreFilterUpdate),
}

pub(super) fn update(
    state: &super::state::State,
    model: &ExploreModel,
    settings: &mut SettingsModel,
    message: Message,
) -> Result<Outcome, String> {
    Ok(match message {
        Message::DeviceChanged(device) => {
            Outcome::SettingsEdited(settings_edit(settings, |draft| {
                crate::generated::edit_workflowsexploredeviceid(draft, device)
            })?)
        }
        Message::Loading(message) => {
            Outcome::SettingsEdited(crate::view::workflow::loading::update(
                crate::generated::FeatureId::Explore,
                settings,
                message,
            )?)
        }
        Message::OpenRequested => Outcome::OpenRequested,
        Message::StopRequested => Outcome::StopRequested,
        Message::DialogRequested(id) => Outcome::DialogRequested(id),
        Message::SourceSelected(source) => {
            Outcome::SettingsEdited(settings_edit(settings, |draft| {
                crate::generated::edit_workflowsexploredatasetsource(draft, source)
            })?)
        }
        Message::CustomSourceChanged(value) => {
            Outcome::SettingsEdited(settings_edit(settings, |draft| {
                crate::generated::edit_workflowsexplorecustomcompiledpath(draft, value)
            })?)
        }
        Message::MinimumInstancesChanged(value) => {
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                request.filter.minimuminstances = value.min(request.filter.maximuminstances);
            })?)
        }
        Message::MaximumInstancesChanged(value) => {
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                request.filter.maximuminstances = value.max(request.filter.minimuminstances);
            })?)
        }
        Message::OrderSelected(value) => {
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                request.filter.order = value;
            })?)
        }
        Message::ShuffleSeedChanged(value) => {
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                request.filter.shuffleseed = value
            })?)
        }
        Message::MinimumCompiledIndexChanged(value) => {
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                request.filter.minimumcompiledindex =
                    value.min(request.filter.maximumcompiledindex);
            })?)
        }
        Message::MaximumCompiledIndexChanged(value) => {
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                request.filter.maximumcompiledindex =
                    value.max(request.filter.minimumcompiledindex);
            })?)
        }
        Message::UnlimitedCompiledIndex => {
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                request.filter.maximumcompiledindex = u64::MAX;
            })?)
        }
        Message::RequireBoxesToggled(value) => {
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                request.filter.requireboxes = value;
            })?)
        }
        Message::RequireMasksToggled(value) => {
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                request.filter.requiremasks = value;
            })?)
        }
        Message::Classes(edit) => {
            let class_count = model.class_count();
            if let classes::Edit::Toggle(index) = edit
                && index as usize >= class_count
            {
                return Err("Explore class identity is outside the native catalog".to_owned());
            }
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                edit.apply(&mut request.filter.classselection, class_count);
            })?)
        }
        Message::ClearFilters => {
            let defaults = crate::generated::default_request_exploreUpdateFilterfilter()?;
            Outcome::FilterEdited(filter_edit(state, model, |request| {
                request.filter = crate::generated::ExploreFilter {
                    order: request.filter.order,
                    shuffleseed: request.filter.shuffleseed,
                    ..defaults
                };
            })?)
        }
    })
}

pub(crate) struct ExploreDataset<'a> {
    pub(crate) ready: Option<&'a generated::ExploreSnapshot>,
    pub(crate) pending: bool,
    pub(crate) sources: Choices<generated::ExploreDatasetSource>,
    pub(crate) custom: bool,
    pub(crate) path: &'a str,
    pub(crate) source: Option<&'a str>,
    pub(crate) status: &'static str,
    pub(crate) editable: bool,
    pub(crate) field: u64,
    pub(crate) browse: bool,
    pub(crate) open: bool,
    pub(crate) stop: bool,
    pub(crate) clear: bool,
    pub(crate) loading: bool,
    pub(crate) device: i32,
    pub(crate) device_bounds: SettingsLeafConstraint,
    pub(crate) included: String,
    pub(crate) boxes: bool,
    pub(crate) masks: bool,
    pub(crate) minimum: u32,
    pub(crate) maximum: u32,
    pub(crate) min_bounds: SettingsLeafConstraint,
    pub(crate) max_bounds: SettingsLeafConstraint,
    pub(crate) orders: Choices<generated::ExploreOrder>,
    pub(crate) seed: u64,
    pub(crate) seed_bounds: SettingsLeafConstraint,
    pub(crate) first: u64,
    pub(crate) last: u64,
    pub(crate) end: u64,
    pub(crate) first_bounds: SettingsLeafConstraint,
    pub(crate) last_bounds: SettingsLeafConstraint,
    pub(crate) unlimited: bool,
}

impl crate::studio::Page for ExploreDataset<'_> {
    const FEATURE: FeatureId = FeatureId::Explore;
}

pub(super) fn view<'a>(
    state: &'a super::state::State,
    model: &'a ApplicationModel,
    settings_model: &'a SettingsModel,
) -> Element<'a, super::Message> {
    let snapshot = model.explore.snapshot.as_ref();
    let settings = settings_model
        .draft
        .as_ref()
        .map(|draft| &draft.workflows.explore);
    let filter = state
        .presented_filter(snapshot)
        .map(|request| request.filter);
    let editable = settings.is_some() && model.settings_edit_available();
    let available = !settings_model.has_local_edits() && model.explore_filter_edit_available();
    let dialog = custom_compiled_dialog();
    let end = snapshot.map_or(0, |value| value.dataset.slotcount.saturating_sub(1) as u64);
    let ready = snapshot.filter(|value| value.ready);
    let selection = classes::ExploreClasses::new(
        snapshot,
        filter.map(|filter| &filter.classselection),
        &state.included_search,
        available,
    );
    let data = ExploreDataset {
        ready,
        pending: state.filter_pending(),
        sources: Choices::new(
            generated::EXPLORE_DATASET_SOURCE_VALUES,
            settings.map(|value| value.datasetsource),
        ),
        custom: custom_controls_visible(settings),
        path: settings.map_or("", |value| &value.customcompiledpath),
        source: model
            .settings_snapshot
            .as_ref()
            .map(|value| value.exploresource.compiledsource.as_str())
            .filter(|path| !path.is_empty()),
        status: model.explore.presentation_title(),
        editable,
        field: generated::constraint_workflowsexplorecustomcompiledpath().stable_field_id,
        browse: dialog
            .is_some_and(|fact| model.file_dialog_open_available(fact, FeatureId::Explore)),
        open: model.explore_open_available() && !settings_model.has_local_edits(),
        stop: model.explore_stop_available(),
        clear: available,
        loading: state.loading_options,
        device: settings.map_or_else(
            || generated::default_workflowsexploredeviceid().expect("native device default"),
            |value| value.deviceid,
        ),
        device_bounds: generated::constraint_workflowsexploredeviceid(),
        included: ready.map_or_else(String::new, |value| {
            classes::summary(&value.filter.classselection, value.dataset.classnames.len())
        }),
        boxes: filter.is_some_and(|value| value.requireboxes),
        masks: filter.is_some_and(|value| value.requiremasks),
        minimum: filter.map_or(0, |value| value.minimuminstances),
        maximum: filter.map_or(0, |value| value.maximuminstances),
        min_bounds: generated::constraint_workflowsexploremininstances(),
        max_bounds: generated::constraint_workflowsexploremaxinstances(),
        orders: Choices::new(
            generated::EXPLORE_ORDER_VALUES,
            filter.map(|value| value.order),
        ),
        seed: filter.map_or(0, |value| value.shuffleseed),
        seed_bounds: generated::constraint_workflowsexploreshuffleseed(),
        first: filter.map_or(0, |value| value.minimumcompiledindex.min(end)),
        last: filter.map_or(end, |value| value.maximumcompiledindex.min(end)),
        end,
        first_bounds: generated::constraint_workflowsexploremincompiledindex(),
        last_bounds: generated::constraint_workflowsexploremaxcompiledindex(),
        unlimited: available,
    };
    let loading =
        crate::view::workflow::loading::view(FeatureId::Explore, settings_model, editable);
    site::view(&site::State::default(), &data, &selection, loading).map(move |action| {
        super::Message::Dataset(match action {
            Action::DatasetLoadingOptions(open) => return super::Message::LoadingOptions(open),
            Action::DatasetLoadingEvent(message) => Message::Loading(message),
            Action::DatasetDevice(value) => Message::DeviceChanged(value),
            Action::DatasetOpen => Message::OpenRequested,
            Action::DatasetStop => Message::StopRequested,
            Action::DatasetBrowse => Message::DialogRequested(data.field),
            Action::DatasetChoose(source) => Message::SourceSelected(source),
            Action::DatasetPath(value) => Message::CustomSourceChanged(value),
            Action::DatasetMinimum(value) => Message::MinimumInstancesChanged(value),
            Action::DatasetMaximum(value) => Message::MaximumInstancesChanged(value),
            Action::DatasetOrder(order) => Message::OrderSelected(order),
            Action::DatasetSeed(value) => Message::ShuffleSeedChanged(value),
            Action::DatasetFirst(value) => Message::MinimumCompiledIndexChanged(value),
            Action::DatasetLast(value) => Message::MaximumCompiledIndexChanged(value),
            Action::DatasetUnlimited => Message::UnlimitedCompiledIndex,
            Action::DatasetBoxes(value) => Message::RequireBoxesToggled(value),
            Action::DatasetMasks(value) => Message::RequireMasksToggled(value),
            Action::DatasetClear => Message::ClearFilters,
            Action::SelectionAll => Message::Classes(classes::Edit::All),
            Action::SelectionClear => Message::Classes(classes::Edit::None),
            Action::SelectionSearch(query) => return super::Message::SearchIncluded(query),
            Action::SelectionToggle(index, _checked) => {
                Message::Classes(classes::Edit::Toggle(index))
            }
        })
    })
}

fn custom_controls_visible(settings: Option<&crate::generated::ExploreViewState>) -> bool {
    settings
        .is_some_and(|value| value.datasetsource == crate::generated::ExploreDatasetSource::Custom)
}

fn custom_compiled_dialog() -> Option<&'static crate::generated::FileDialogFact> {
    let stable_field_id =
        crate::generated::constraint_workflowsexplorecustomcompiledpath().stable_field_id;
    crate::generated::FILE_DIALOGS
        .iter()
        .find(|fact| fact.stable_field_id == stable_field_id)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view::settings::installed_settings_model;
    use crate::view_model::test_support::explore_snapshot;

    fn ready_explore_model() -> ExploreModel {
        let mut snapshot = explore_snapshot();
        snapshot.ready = true;
        ExploreModel {
            snapshot: Some(snapshot),
            ..ExploreModel::default()
        }
    }

    #[test]
    fn clearing_sample_filters_retains_pending_overlay_choices() {
        let mut settings = installed_settings_model();
        let model = ready_explore_model();
        let mut state = super::super::state::State::default();
        let mut pending = state
            .presented_filter(model.snapshot.as_ref())
            .unwrap()
            .to_owned();
        pending.filter.minimuminstances = 9;
        pending.filter.order = crate::generated::ExploreOrder::Shuffled;
        pending.filter.shuffleseed = 30;
        pending.overlay.showmasks = false;
        state.record_submission(pending);
        let super::super::Outcome::FilterEdited(overlay) = super::super::details::update(
            &state,
            &model,
            &mut settings,
            super::super::details::Message::Classes(classes::Edit::None),
        )
        .unwrap() else {
            panic!("expected an overlay request");
        };
        assert_eq!(overlay.filter.minimuminstances, 9);
        assert!(!overlay.overlay.showmasks);
        assert_eq!(
            overlay.overlay.classselection.mode,
            crate::generated::ExploreClassSelectionMode::None
        );
        state.record_submission(overlay.clone());
        let Outcome::FilterEdited(cleared) =
            update(&state, &model, &mut settings, Message::ClearFilters).unwrap()
        else {
            panic!("expected a single filter request");
        };
        assert_eq!(
            cleared.filter,
            crate::generated::ExploreFilter {
                order: crate::generated::ExploreOrder::Shuffled,
                shuffleseed: 30,
                ..crate::generated::default_request_exploreUpdateFilterfilter().unwrap()
            }
        );
        assert_eq!(cleared.overlay, overlay.overlay);
    }

    #[test]
    fn included_class_edits_use_the_presented_filter_and_current_catalog() {
        use crate::generated::{ClassName, ExploreClassSelectionMode as Mode};
        use classes::Edit;
        let mut settings = installed_settings_model();
        let mut model = ready_explore_model();
        let mut state = super::super::state::State::default();
        assert_eq!(
            update(
                &state,
                &model,
                &mut settings,
                Message::Classes(Edit::Toggle(0))
            )
            .unwrap_err(),
            "Explore class identity is outside the native catalog"
        );
        let snapshot = model.snapshot.as_mut().unwrap();
        snapshot.dataset.classnames = vec![
            ClassName { value: "a".into() },
            ClassName { value: "b".into() },
        ];
        let overlay = snapshot.overlay.clone();
        for (edit, mode, indices) in [
            (Edit::None, Mode::None, vec![]),
            (Edit::Toggle(1), Mode::Subset, vec![1]),
            (Edit::Toggle(0), Mode::All, vec![]),
            (Edit::Toggle(0), Mode::Subset, vec![1]),
            (Edit::Toggle(1), Mode::None, vec![]),
            (Edit::All, Mode::All, vec![]),
        ] {
            let Outcome::FilterEdited(request) =
                update(&state, &model, &mut settings, Message::Classes(edit)).unwrap()
            else {
                panic!("expected a class filter request");
            };
            assert_eq!(request.filter.classselection.mode, mode);
            assert_eq!(request.filter.classselection.classes, indices);
            assert_eq!(request.overlay, overlay);
            state.record_submission(request);
        }
    }

    #[test]
    fn live_filter_edit_is_one_direct_native_request() {
        let mut settings = installed_settings_model();
        let model = ready_explore_model();
        let state = super::super::state::State::default();
        let Outcome::FilterEdited(request) = update(
            &state,
            &model,
            &mut settings,
            Message::MinimumInstancesChanged(4),
        )
        .unwrap() else {
            panic!("direct Explore filter");
        };
        assert_eq!(request.filter.minimuminstances, 4);
        assert_eq!(settings.queued_len(), 0);
    }

    #[test]
    fn order_seed_and_range_edits_share_the_generated_filter_request() {
        let mut settings = installed_settings_model();
        let model = ready_explore_model();
        let state = super::super::state::State::default();
        let Outcome::FilterEdited(order) = update(
            &state,
            &model,
            &mut settings,
            Message::OrderSelected(crate::generated::ExploreOrder::Shuffled),
        )
        .unwrap() else {
            panic!("order request");
        };
        assert_eq!(order.filter.order, crate::generated::ExploreOrder::Shuffled);
        let Outcome::FilterEdited(seed) = update(
            &state,
            &model,
            &mut settings,
            Message::ShuffleSeedChanged(73),
        )
        .unwrap() else {
            panic!("seed request");
        };
        assert_eq!(seed.filter.shuffleseed, 73);
        let Outcome::FilterEdited(range) = update(
            &state,
            &model,
            &mut settings,
            Message::MaximumCompiledIndexChanged(19),
        )
        .unwrap() else {
            panic!("range request");
        };
        assert_eq!(range.filter.maximumcompiledindex, 19);
    }

    #[test]
    fn integer_filter_edits_preserve_unsigned_precision_and_crossed_bounds() {
        let mut settings = installed_settings_model();
        let mut model = ready_explore_model();
        let state = super::super::state::State::default();
        for value in [(1_u64 << 53) + 1, u64::MAX - 1, u64::MAX] {
            for message in [
                Message::ShuffleSeedChanged(value),
                Message::MaximumCompiledIndexChanged(value),
            ] {
                let Outcome::FilterEdited(request) =
                    update(&state, &model, &mut settings, message.clone()).unwrap()
                else {
                    panic!("typed filter request");
                };
                assert_eq!(
                    match message {
                        Message::ShuffleSeedChanged(_) => request.filter.shuffleseed,
                        _ => request.filter.maximumcompiledindex,
                    },
                    value
                );
            }
        }
        model.snapshot.as_mut().unwrap().filter.minimuminstances = 4;
        model.snapshot.as_mut().unwrap().filter.maximuminstances = 8;
        for (message, minimum, maximum) in [
            (Message::MinimumInstancesChanged(10_000), 8, 8),
            (Message::MaximumInstancesChanged(0), 4, 4),
            (Message::MinimumInstancesChanged(0), 0, 8),
            (Message::MaximumInstancesChanged(10_000), 4, 10_000),
        ] {
            let Outcome::FilterEdited(request) =
                update(&state, &model, &mut settings, message).unwrap()
            else {
                panic!("typed filter request");
            };
            assert_eq!(
                (
                    request.filter.minimuminstances,
                    request.filter.maximuminstances
                ),
                (minimum, maximum)
            );
        }
        let Outcome::FilterEdited(request) = update(
            &state,
            &model,
            &mut settings,
            Message::UnlimitedCompiledIndex,
        )
        .unwrap() else {
            panic!("typed filter request");
        };
        assert_eq!(request.filter.maximumcompiledindex, u64::MAX);
    }

    #[test]
    fn custom_source_controls_are_conditional() {
        let mut settings = installed_settings_model();
        assert!(!custom_controls_visible(Some(
            &settings.draft.as_ref().unwrap().workflows.explore
        )));
        settings_edit(&mut settings, |draft| {
            crate::generated::edit_workflowsexploredatasetsource(
                draft,
                crate::generated::ExploreDatasetSource::Custom,
            )
        })
        .unwrap();
        assert!(custom_controls_visible(Some(
            &settings.draft.as_ref().unwrap().workflows.explore
        )));
    }

    #[test]
    fn custom_dataset_dialog_uses_the_generated_settings_identity() {
        let constraint = crate::generated::constraint_workflowsexplorecustomcompiledpath();
        let dialog = custom_compiled_dialog().expect("custom compiled dataset dialog");
        assert_eq!(dialog.stable_field_id, constraint.stable_field_id);
        assert!(
            dialog
                .workflows
                .contains(&crate::generated::FeatureId::Explore)
        );
    }
}
