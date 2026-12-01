use crate::fluent_theme::{Element, Theme};
use crate::generated::{FeatureId, WorkflowOutputFacts, workflow_output_binding};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view::shared::status_text;
use crate::view_model::ApplicationModel;
use iced::widget::{Column, button, checkbox, column, container};

#[derive(Debug, Clone)]
pub enum Message {
    Auto(bool),
    Browse(u64),
}

pub fn content<'a>(
    workflow: FeatureId,
    model: &'a ApplicationModel,
    settings: &'a SettingsModel,
    facts: Option<&'a WorkflowOutputFacts>,
) -> Column<'a, Message, Theme> {
    let fields = workflow_output_binding(workflow, settings.draft.as_ref())
        .expect("workflow has no output settings");
    let automatic = fields.automatic.value.copied().unwrap_or(true);
    let manual_directory = fields
        .directory
        .value
        .filter(|_| !automatic)
        .map_or("", String::as_str);
    let directory = facts
        .filter(|facts| !facts.directory.is_empty())
        .map(|facts| facts.directory.as_str())
        .unwrap_or(manual_directory);
    let dialog = model
        .workflow
        .dialogs(workflow)
        .find(|fact| fact.stable_field_id == fields.directory.constraint.stable_field_id);
    let (_, browse_id) = widget_ids(workflow);
    let mut content = column![
        checkbox(automatic)
            .label("Auto Output")
            .on_toggle_maybe(model.settings_edit_available().then_some(Message::Auto)),
        container(
            button("Browse Output")
                .style(crate::fluent_theme::button_primary)
                .width(iced::Fill)
                .on_press_maybe(
                    dialog
                        .filter(|fact| !settings.has_local_edits()
                            && model.file_dialog_open_available(fact, workflow))
                        .map(|fact| Message::Browse(fact.stable_field_id))
                )
        )
        .id(browse_id),
        status_text(directory).size(12),
    ]
    .spacing(super::FIELD_SPACING);
    if !manual_directory.is_empty() && manual_directory != directory {
        content = content.push(status_text(format!("Next output: {manual_directory}")).size(12));
    }
    if let Some(facts) = facts {
        for path in &facts.artifacts {
            content = content.push(status_text(path.as_str()).size(12));
        }
        if facts.completedsamples > 0 {
            content = content.push(
                status_text(format!(
                    "{} samples: {}",
                    facts.completedsamples, facts.samplesdirectory
                ))
                .size(12),
            );
        }
        if !facts.recentsample.is_empty() {
            content = content.push(status_text(facts.recentsample.as_str()).size(12));
        }
        if !facts.partialvideo.is_empty() {
            content = content
                .push(status_text(format!("Recoverable video: {}", facts.partialvideo)).size(12));
        }
    }
    content
}

fn widget_ids(workflow: FeatureId) -> (&'static str, &'static str) {
    match workflow {
        FeatureId::Train => ("train.card.output", "train.output.browse"),
        FeatureId::Validate => ("validate.card.output", "validate.output.browse"),
        FeatureId::Predict => ("predict.card.output", "predict.output.browse"),
        FeatureId::Export => ("export.card.output", "export.output.browse"),
        FeatureId::Explore => ("explore.card.output", "explore.output.browse"),
        _ => unreachable!("workflow has no Output widgets"),
    }
}

pub fn view<'a>(
    workflow: FeatureId,
    model: &'a ApplicationModel,
    settings: &'a SettingsModel,
    facts: Option<&'a WorkflowOutputFacts>,
) -> Element<'a, Message> {
    let (card_id, _) = widget_ids(workflow);
    crate::view::shared::identified(
        card_id,
        crate::view::shared::card("Output", "", content(workflow, model, settings, facts)),
    )
}

pub fn automatic(
    settings: &mut SettingsModel,
    workflow: FeatureId,
    value: bool,
) -> Result<EditSchedule, String> {
    let fields = workflow_output_binding(workflow, None)
        .ok_or("Workflow output settings are unavailable")?;
    settings.edit(EditCadence::Immediate, |draft| {
        (fields.automatic.edit)(draft, value)
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view::settings::installed_settings_model;

    #[test]
    fn output_dialog_identity_and_auto_edits_preserve_the_manual_directory() {
        for feature in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
            FeatureId::Explore,
        ] {
            let fields = workflow_output_binding(feature, None).unwrap();
            assert!(fields.directory.value.is_none());
            let dialog = crate::generated::FILE_DIALOGS
                .iter()
                .find(|fact| {
                    fact.workflows.contains(&feature)
                        && fact.field_path.ends_with(".output.directory")
                })
                .unwrap();
            assert_eq!(
                fields.directory.constraint.stable_field_id,
                dialog.stable_field_id
            );
            let mut settings = installed_settings_model();
            let selected =
                (fields.directory.edit)(settings.draft.as_mut().unwrap(), "remembered".into());
            assert_eq!(selected.path, dialog.field_path);
            for enabled in [false, true, false] {
                assert_eq!(
                    automatic(&mut settings, feature, enabled).unwrap(),
                    EditSchedule::FlushNow
                );
                let draft = workflow_output_binding(feature, settings.draft.as_ref()).unwrap();
                assert_eq!(draft.automatic.value.copied(), Some(enabled));
                assert_eq!(
                    draft.directory.value.map(String::as_str),
                    Some("remembered")
                );
            }
            let request = settings.take_request([true; 3]).unwrap();
            assert_eq!(request.updates.len(), 1);
            let parent = dialog.field_path.strip_suffix(".directory").unwrap();
            assert_eq!(request.updates[0].path, format!("{parent}.automatic"));
        }
    }

    #[test]
    fn workflows_without_output_settings_have_no_binding_or_auto_edit() {
        let mut settings = installed_settings_model();
        for feature in [FeatureId::Live, FeatureId::Annotate] {
            assert!(workflow_output_binding(feature, settings.draft.as_ref()).is_none());
            assert!(automatic(&mut settings, feature, false).is_err());
        }
        assert!(!settings.has_local_edits());
    }
}
