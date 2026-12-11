use super::dataset::{class_checklist, class_scope, class_selection, toggle_selection};
use super::filter_edit;
use crate::fluent_theme::Element;
use crate::view::shared::{controls, disclosure, status_text};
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
) -> Element<'a, super::Message> {
    let snapshot = model.explore.snapshot.as_ref();
    let filter = state.presented_filter(snapshot);
    let available = !settings.has_local_edits() && model.explore_mutation_available();
    let overlay_classes = class_checklist(
        super::OVERLAY_CLASSES_ID,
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
    let destination = settings
        .draft
        .as_ref()
        .map(|draft| &draft.workflows.explore.output);
    use crate::generated::ExploreExportStatus;
    let running = snapshot.is_some_and(|value| {
        matches!(
            value.datasetexport.status,
            ExploreExportStatus::Running | ExploreExportStatus::Cancelling
        )
    });
    let mut export = column![
        text(if running {
            "Next export"
        } else {
            "Export dataset"
        })
        .size(18)
    ];
    if let Some(value) = snapshot.filter(|value| value.ready) {
        let overlay = &value.overlay;
        let types = [
            (overlay.showboxes, "boxes"),
            (overlay.showmasks, "masks"),
            (overlay.showkeypoints, "skeletons"),
        ]
        .into_iter()
        .filter_map(|(enabled, name)| enabled.then_some(name))
        .collect::<Vec<_>>();
        export = export.push(text(format!(
            "{} visible · {} matching samples",
            class_scope(&overlay.classselection, value.dataset.classnames.len()),
            value.order.matchingcount
        )));
        if overlay.classselection.mode == crate::generated::ExploreClassSelectionMode::Subset {
            let names = overlay
                .classselection
                .classes
                .iter()
                .take(3)
                .filter_map(|&index| value.dataset.classnames.get(index as usize))
                .map(|name| name.value.as_str())
                .collect::<Vec<_>>();
            let extra = overlay
                .classselection
                .classes
                .len()
                .saturating_sub(names.len());
            let mut summary = names.join(", ");
            if extra > 0 {
                summary.push_str(&format!(" and {extra} more"));
            }
            export = export.push(text(summary));
        }
        export = export.push(text(if types.is_empty() {
            "Select an annotation type in the viewer.".into()
        } else {
            format!("Each object needs {}.", types.join(" + "))
        }));
    }
    export = export
        .push(text("Exports matching images in filtered order. Each exported object must belong to a visible class and have every selected annotation type. Masks and skeletons include their boxes."))
        .push(text(match destination {
            Some(selection) if selection.automatic => "Destination · automatic Explore output folder",
            Some(selection) if !selection.directory.is_empty() => "Destination · selected output folder",
            _ => "Choose an output folder",
        }))
        .push(Element::from(output).map(Message::Output))
        .push(controls::action_cell("Export visible classes", can_export.then_some(Message::Export))
            .id(super::EXPORT_ID).style(crate::fluent_theme::button_primary))
        .spacing(6);
    if running {
        export = export
            .push(rule::horizontal(1))
            .push(text("Current export").size(18));
    }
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
                controls::action_cell(
                    "Cancel export",
                    model
                        .explore_export_cancel_available()
                        .then_some(Message::CancelExport),
                )
                .id(super::CANCEL_EXPORT_ID),
            );
        }
    }
    let selected = snapshot.and_then(|value| value.selectedimage).map_or_else(
        || "Select a gallery image to inspect it.".to_owned(),
        |index| format!("Compiled image #{index}"),
    );
    let metadata = snapshot.filter(|value| value.ready).map(|value| {
        text(format!(
            "{} images · {} × {} px · {} classes",
            value.dataset.imagecount,
            value.dataset.imagewidth,
            value.dataset.imageheight,
            value.dataset.classnames.len()
        ))
    });
    let content = column![text("Selection").size(18), text(selected)]
        .push(metadata)
        .push(rule::horizontal(1))
        .push(
            row![
                text("Visible classes").size(18),
                space::horizontal(),
                iced::widget::button("All")
                    .focusable()
                    .on_press_maybe(available.then_some(Message::AllClasses)),
                iced::widget::button("None")
                    .focusable()
                    .id(super::OVERLAY_NONE_ID)
                    .on_press_maybe(available.then_some(Message::NoClasses)),
            ]
            .align_y(Center),
        )
        .push(overlay_classes)
        .push(rule::horizontal(1))
        .push(export)
        .spacing(6);
    let mut diagnostics = column![].spacing(4);
    if let Some(value) = snapshot {
        diagnostics = diagnostics
            .push(fact(
                "Viewport",
                format!(
                    "{} columns · {} rows",
                    value.viewport.columns, value.viewport.rowcount
                ),
            ))
            .push(fact("First row", value.viewport.firstrow.to_string()))
            .push(fact("Workers", value.nproc.to_string()))
            .push(fact("Shuffle seed", value.order.shuffleseed.to_string()))
            .push(fact("Revision", value.revision.to_string()));
    }
    super::sidebar(
        super::DETAILS_SCROLL_ID,
        "Dataset details",
        column![
            Element::from(content).map(super::Message::Details),
            controls::action_cell(
                if state.render_details {
                    "Hide render details"
                } else {
                    "Show render details"
                },
                Some(super::Message::RenderDetails(!state.render_details))
            )
            .id("explore.details.render.toggle"),
            disclosure(
                "explore.details.render",
                state.render_details,
                Element::from(diagnostics).map(super::Message::Details)
            ),
        ]
        .spacing(8),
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
