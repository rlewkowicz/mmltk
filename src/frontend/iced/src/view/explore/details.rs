use super::dataset::{class_checklist, class_selection, toggle_selection};
use super::filter_edit;
use crate::fluent_theme::Element;
use crate::view::shared::status_text;
use crate::view_model::{ApplicationModel, ExploreModel};
use iced::Center;
use iced::widget::{column, container, row, rule, space, text};

#[derive(Debug, Clone)]
pub enum Message {
    Export,
    CancelExport,
    Output(crate::view::workflow::output::Message),
    ClassToggled(u32),
    AllClasses,
    NoClasses,
}

pub(super) fn update(
    state: &super::state::State,
    model: &ExploreModel,
    settings: &mut crate::view::settings::SettingsModel,
    message: Message,
) -> Result<super::Outcome, String> {
    use super::Outcome;
    use crate::view::workflow::output;
    match message {
        Message::Export => {
            if state.filter_pending() || settings.has_local_edits() {
                return Err("Wait for Explore edits to finish before exporting.".into());
            }
            return Ok(Outcome::ExportRequested);
        }
        Message::CancelExport => return Ok(Outcome::CancelExportRequested),
        Message::Output(output::Message::Auto(value)) => {
            return Ok(Outcome::SettingsEdited(output::automatic(
                settings,
                crate::generated::FeatureId::Explore,
                value,
            )?));
        }
        Message::Output(output::Message::Browse(id)) => return Ok(Outcome::DialogRequested(id)),
        _ => {}
    }
    let class_count = model
        .snapshot
        .as_ref()
        .map_or(0, |value| value.dataset.classnames.len());
    let request = filter_edit(state, model, |request| match message {
        Message::AllClasses => {
            request.overlay.classselection =
                class_selection(crate::generated::ExploreClassSelectionMode::All);
        }
        Message::NoClasses => {
            request.overlay.classselection =
                class_selection(crate::generated::ExploreClassSelectionMode::None);
        }
        Message::ClassToggled(index) => {
            toggle_selection(&mut request.overlay.classselection, class_count, index);
        }
        _ => unreachable!(),
    })?;
    Ok(Outcome::FilterEdited(request))
}

pub(super) fn view<'a>(
    state: &'a super::state::State,
    model: &'a ApplicationModel,
    settings: &'a crate::view::settings::SettingsModel,
) -> Element<'a, Message> {
    let snapshot = model.explore.snapshot.as_ref();
    let filter = state.presented_filter(snapshot);
    let available = !settings.has_local_edits() && model.explore_mutation_available();
    let status = if snapshot.is_some_and(|value| value.cancellationrequested) {
        "Stopping Explore"
    } else {
        model.explore.presentation_title()
    };
    let overlay_classes = class_checklist(
        snapshot,
        filter.map(|filter| &filter.overlay.classselection),
        available,
        Message::ClassToggled,
    );
    let can_export =
        !settings.has_local_edits() && !state.filter_pending() && model.explore_export_available();
    let output = crate::view::workflow::output::content(
        crate::generated::FeatureId::Explore,
        model,
        settings,
        None,
    );
    let mut export = column![
        text("Dataset export").size(18),
        status_text("Exports all matching images with a visible-class object that has every checked annotation type. Masks and skeletons include their boxes."),
        Element::from(output).map(Message::Output),
        container(iced::widget::button("Export visible classes").on_press_maybe(can_export.then_some(Message::Export))).id(super::EXPORT_ID),
    ].spacing(8);
    if let Some(result) = snapshot.map(|value| &value.datasetexport) {
        use crate::generated::ExploreExportStatus::*;
        let status = match result.status {
            Idle => None,
            Running | Cancelling => Some(format!(
                "{} · {} of {} checked · {} images written",
                if result.status == Cancelling {
                    "Cancelling"
                } else {
                    "Exporting"
                },
                result.processed,
                result.total,
                result.written
            )),
            Succeeded => Some(format!(
                "Exported {} images to {}",
                result.written, result.datasetpath
            )),
            Empty => Some("No images contain qualifying objects.".into()),
            Cancelled => Some("Export cancelled.".into()),
            Failed => Some(format!("Export failed: {}", result.failure)),
        };
        if let Some(status) = status {
            export = export.push(container(status_text(status)).id(super::EXPORT_STATUS_ID));
        }
        if result.status == Running || result.status == Cancelling {
            export = export.push(
                container(
                    iced::widget::button("Cancel export").on_press_maybe(
                        model
                            .explore_export_cancel_available()
                            .then_some(Message::CancelExport),
                    ),
                )
                .id(super::CANCEL_EXPORT_ID),
            );
        }
    }
    super::sidebar(
        super::DETAILS_SCROLL_ID,
        "Dataset details",
        column![
            text("Dataset metadata").size(20),
            status_text(status).style(crate::fluent_theme::text_secondary),
            fact(
                "Images",
                snapshot.map_or_else(
                    || "—".to_owned(),
                    |value| value.dataset.imagecount.to_string()
                )
            ),
            fact(
                "Compiled size",
                snapshot.map_or_else(
                    || "—".to_owned(),
                    |value| format!(
                        "{} × {}",
                        value.dataset.imagewidth, value.dataset.imageheight
                    )
                )
            ),
            fact(
                "Classes",
                snapshot.map_or_else(
                    || "—".to_owned(),
                    |value| value.dataset.classnames.len().to_string()
                )
            ),
            fact(
                "Matches",
                snapshot.map_or_else(
                    || "—".to_owned(),
                    |value| value.order.matchingcount.to_string()
                )
            ),
            rule::horizontal(1),
            text("Selected sample").size(18),
            status_text(snapshot.and_then(|value| value.selectedimage).map_or_else(
                || "None".to_owned(),
                |index| format!("Compiled image #{index}")
            )),
            rule::horizontal(1),
            text("Overlay").size(18),
            row![
                text("Visible classes"),
                space::horizontal(),
                iced::widget::button("All")
                    .on_press_maybe(available.then_some(Message::AllClasses)),
                container(
                    iced::widget::button("None")
                        .on_press_maybe(available.then_some(Message::NoClasses)),
                )
                .id(super::OVERLAY_NONE_ID),
            ],
            container(overlay_classes).id(super::OVERLAY_CLASSES_ID),
            rule::horizontal(1),
            export,
            rule::horizontal(1),
            text("Native render").size(18),
            fact(
                "Viewport",
                snapshot.map_or_else(
                    || "—".to_owned(),
                    |value| format!(
                        "{} columns · {} rows",
                        value.viewport.columns, value.viewport.rowcount
                    )
                )
            ),
            fact(
                "Shuffle seed",
                snapshot.map_or_else(
                    || "—".to_owned(),
                    |value| value.order.shuffleseed.to_string()
                )
            ),
            fact(
                "Revision",
                snapshot.map_or_else(|| "—".to_owned(), |value| value.revision.to_string())
            ),
        ]
        .spacing(10),
    )
}

fn fact<'a>(label: &'static str, value: String) -> Element<'a, Message> {
    row![text(label), space::horizontal(), text(value)]
        .align_y(Center)
        .into()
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
            Message::ClassToggled(1),
        )
        .unwrap() else {
            panic!("expected filter edit")
        };
        assert_eq!(
            request.overlay.classselection.mode,
            crate::generated::ExploreClassSelectionMode::Subset
        );
        assert_eq!(request.overlay.classselection.classes, vec![0]);
    }
}
