use super::{classes, filter_edit, settings_edit};
use crate::fluent_theme::Element;
use crate::view::settings::{EditSchedule, SettingsModel};
use crate::view::shared::controls::button;
use crate::view::shared::{controls, disclosure, status_text};
use crate::view_model::{ApplicationModel, ExploreModel};
use iced::widget::{column, container, row, rule, space, text, text_input};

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
    let filter = state.presented_filter(snapshot);
    let settings_available = settings_model.draft.is_some() && model.settings_edit_available();
    let mutation_available =
        !settings_model.has_local_edits() && model.explore_mutation_available();
    let dialog = custom_compiled_dialog();
    let last_compiled_index =
        snapshot.map_or(0, |value| value.dataset.slotcount.saturating_sub(1) as u64);

    let sources = crate::generated::EXPLORE_DATASET_SOURCE_VALUES
        .iter()
        .copied()
        .fold(controls::grid(96.0, 2), |grid, source| {
            grid.push(controls::selected_cell(
                format!("explore.dataset.source.{source:?}"),
                text(source_label(source)),
                settings.is_some_and(|value| value.datasetsource == source),
                settings_available.then_some(Message::SourceSelected(source)),
            ))
        });
    let classes = classes::Checklist::Included
        .view(
            snapshot,
            filter.map(|filter| &filter.filter.classselection),
            mutation_available,
        )
        .map(Message::Classes);
    let custom_controls: Element<'a, Message> = if custom_controls_visible(settings) {
        column![
            text_input(
                "Compiled dataset path",
                settings.map_or("", |value| value.customcompiledpath.as_str())
            )
            .id(super::CUSTOM_SOURCE_ID)
            .on_input_maybe(settings_available.then_some(Message::CustomSourceChanged)),
            controls::action_cell(
                "Browse dataset",
                dialog.and_then(|fact| {
                    model
                        .file_dialog_open_available(fact, crate::generated::FeatureId::Explore)
                        .then_some(Message::DialogRequested(fact.stable_field_id))
                })
            )
            .id(super::CUSTOM_BROWSE_ID),
        ]
        .spacing(5)
        .into()
    } else {
        space::vertical().height(0).into()
    };

    let source = model
        .settings_snapshot
        .as_ref()
        .map(|value| value.exploresource.compiledsource.as_str())
        .filter(|path| !path.is_empty());
    let open = controls::action_cell(
        if snapshot.is_some_and(|value| value.ready) {
            "Reopen dataset"
        } else {
            "Open dataset"
        },
        (model.explore_open_available() && !settings_model.has_local_edits())
            .then_some(Message::OpenRequested),
    )
    .id(super::OPEN_ID)
    .style(crate::fluent_theme::button_primary);
    let stop = controls::action_cell(
        "Stop",
        model
            .explore_stop_available()
            .then_some(Message::StopRequested),
    )
    .id(super::STOP_ID)
    .style(crate::fluent_theme::button_danger);
    let mut browse = column![sources, custom_controls]
        .push(source.map(|path| status_text(path)))
        .push(controls::grid(98.0, 2).push(open).push(stop))
        .push(status_text(model.explore.presentation_title()))
        .push(rule::horizontal(1))
        .push(crate::view::shared::card_header(
            text("Sample filters")
                .size(14)
                .font(crate::fluent_theme::HEADING_FONT),
        ))
        .spacing(6);
    if let Some(committed) = snapshot.filter(|value| value.ready) {
        browse = browse.push(text(format!(
            "{} of {} samples match · {} included",
            committed.order.matchingcount,
            committed.dataset.imagecount,
            classes::summary(
                &committed.filter.classselection,
                committed.dataset.classnames.len()
            )
        )));
        if state.filter_pending() {
            browse = browse.push(text("Applying changes…"));
        }
    }
    let filters = column![
        controls::action_cell(
            "Clear sample filters",
            mutation_available.then_some(Message::ClearFilters)
        )
        .id("explore.dataset.filters.clear"),
        classes,
        controls::grid(108.0, 2)
            .push(controls::toggle_cell(
                "Require boxes",
                filter.is_some_and(|request| request.filter.requireboxes),
                mutation_available,
                Message::RequireBoxesToggled
            ))
            .push(controls::toggle_cell(
                "Require masks",
                filter.is_some_and(|request| request.filter.requiremasks),
                mutation_available,
                Message::RequireMasksToggled
            )),
        controls::grid(108.0, 2)
            .push(instance_number(
                "Min. instances",
                filter.map_or(0, |request| request.filter.minimuminstances),
                crate::generated::constraint_workflowsexploremininstances(),
                mutation_available,
                Message::MinimumInstancesChanged
            ))
            .push(instance_number(
                "Max. instances",
                filter.map_or(0, |request| request.filter.maximuminstances),
                crate::generated::constraint_workflowsexploremaxinstances(),
                mutation_available,
                Message::MaximumInstancesChanged
            )),
        crate::view::shared::card_header(
            text("Order & range")
                .size(14)
                .font(crate::fluent_theme::HEADING_FONT)
        ),
        container(
            row![
                order_button(
                    "explore.dataset.order.sequential",
                    "Sequential",
                    crate::generated::ExploreOrder::Sequential,
                    filter.as_ref().map(|request| request.filter.order),
                    mutation_available,
                ),
                order_button(
                    super::ORDER_SHUFFLED_ID,
                    "Shuffled",
                    crate::generated::ExploreOrder::Shuffled,
                    filter.as_ref().map(|request| request.filter.order),
                    mutation_available,
                ),
            ]
            .spacing(5)
        )
        .id(super::ORDER_CONTROL_ID),
        labeled_number(
            "Shuffle seed",
            crate::generated::constraint_workflowsexploreshuffleseed().stable_field_id,
            filter
                .as_ref()
                .map_or(0, |request| request.filter.shuffleseed),
            u64::MAX,
            mutation_available,
            Message::ShuffleSeedChanged,
        ),
        container(
            column![
                controls::grid(112.0, 2)
                    .push(labeled_number(
                        "First index",
                        crate::generated::constraint_workflowsexploremincompiledindex()
                            .stable_field_id,
                        filter
                            .as_ref()
                            .map_or(0, |request| request.filter.minimumcompiledindex)
                            .min(last_compiled_index),
                        last_compiled_index,
                        mutation_available,
                        Message::MinimumCompiledIndexChanged,
                    ))
                    .push(labeled_number(
                        "Last index",
                        crate::generated::constraint_workflowsexploremaxcompiledindex()
                            .stable_field_id,
                        filter
                            .as_ref()
                            .map_or(last_compiled_index, |request| request
                                .filter
                                .maximumcompiledindex
                                .min(last_compiled_index)),
                        last_compiled_index,
                        mutation_available,
                        Message::MaximumCompiledIndexChanged,
                    )),
                controls::grid(112.0, 2)
                    .push(button("Clear upper limit").focusable().on_press_maybe(
                        mutation_available.then_some(Message::UnlimitedCompiledIndex)
                    ))
                    .push(
                        button("Start at 1")
                            .focusable()
                            .id(super::RANGE_START_ONE_ID)
                            .on_press_maybe(
                                (mutation_available && last_compiled_index >= 1)
                                    .then_some(Message::MinimumCompiledIndexChanged(1)),
                            )
                    ),
            ]
            .spacing(5)
        )
        .id(super::RANGE_CONTROL_ID),
    ]
    .spacing(6);
    let loading = column![
        crate::view::workflow::loading::view(
            crate::generated::FeatureId::Explore,
            settings_model,
            settings_available
        )
        .map(Message::Loading),
        crate::view::workflow::fields::number_i32(
            "CUDA device",
            settings.map_or_else(
                || crate::generated::default_workflowsexploredeviceid()
                    .expect("native device default"),
                |value| value.deviceid
            ),
            crate::generated::constraint_workflowsexploredeviceid(),
            settings_available,
            Message::DeviceChanged
        ),
    ]
    .spacing(6);
    super::sidebar(
        super::DATASET_SCROLL_ID,
        "Dataset & filters",
        column![
            // Pending/ready summaries change within browse; filter drafts and
            // focus retain their own child tree throughout native settlement.
            Element::from(column![browse, filters].spacing(6)).map(super::Message::Dataset),
            controls::action_cell(
                if state.loading_options {
                    "Hide loading options"
                } else {
                    "Show loading options"
                },
                Some(super::Message::LoadingOptions(!state.loading_options))
            )
            .id("explore.dataset.loading.toggle"),
            disclosure(
                "explore.dataset.loading",
                state.loading_options,
                Element::from(loading).map(super::Message::Dataset)
            ),
        ]
        .spacing(8),
    )
}

fn labeled_number(
    label: &'static str,
    id: u64,
    value: u64,
    maximum: u64,
    available: bool,
    message: fn(u64) -> Message,
) -> Element<'static, Message> {
    let input = iced_aw::number_input(&value, 0..=maximum, message)
        .id(id.to_string())
        .on_input_maybe(available.then_some(message))
        .ignore_buttons(true)
        .ignore_scroll(true)
        .width(crate::view::workflow::fields::NUMBER_WIDTH);
    column![text(label), input,].spacing(3).into()
}

fn order_button(
    id: &'static str,
    label: &'static str,
    value: crate::generated::ExploreOrder,
    selected: Option<crate::generated::ExploreOrder>,
    available: bool,
) -> Element<'static, Message> {
    button(label)
        .focusable()
        .id(id)
        .on_press_maybe(available.then_some(Message::OrderSelected(value)))
        .style(if selected == Some(value) {
            crate::fluent_theme::button_selected
        } else {
            crate::fluent_theme::button_secondary
        })
        .into()
}

fn instance_number<'a>(
    label: &'static str,
    value: u32,
    constraint: crate::generated::SettingsLeafConstraint,
    available: bool,
    on_change: fn(u32) -> Message,
) -> Element<'a, Message> {
    let minimum = constraint.minimum.unwrap_or(0.0).max(0.0) as u32;
    let maximum = constraint
        .maximum
        .filter(|value| value.is_finite() && *value >= minimum as f64)
        .map_or(u32::MAX, |value| value as u32);
    let input = iced_aw::number_input(&value, minimum..=maximum, on_change)
        .id(constraint.stable_field_id.to_string())
        .on_input_maybe(available.then_some(on_change))
        .ignore_buttons(true)
        .ignore_scroll(true)
        .width(crate::view::workflow::fields::NUMBER_WIDTH);
    column![text(label), input,].spacing(3).into()
}

fn source_label(source: crate::generated::ExploreDatasetSource) -> &'static str {
    match source {
        crate::generated::ExploreDatasetSource::Train => "Training",
        crate::generated::ExploreDatasetSource::Validation => "Validation",
        crate::generated::ExploreDatasetSource::Test => "Test",
        crate::generated::ExploreDatasetSource::Custom => "Custom path",
    }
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
