use super::*;

#[cfg(test)]
mod tests;
use crate::generated::{
    FileDialogCancelledOrFileDialogSelectedVariant, FileDialogSnapshot, FileDialogTarget,
    ModelArtifactInputKind, ModelSelectionSource,
};
use crate::view::settings::SettingsModel;
use crate::view::workflow::model_card::{self, Message as Action};
use crate::view_model::StartPreparation;
use crate::view_model::{model_artifact_dialog, notices::Origin};

fn projection(
    settings: &SettingsModel,
    workflow: FeatureId,
) -> Result<crate::view_model::ModelSettingsProjection, String> {
    let draft = settings
        .draft
        .as_ref()
        .ok_or_else(|| "Model settings are unavailable.".to_owned())?;
    crate::view_model::model_settings_projection(draft, workflow)
        .ok_or_else(|| "Generated model settings projection is unavailable.".to_owned())
}

fn choose_preset(
    settings: &mut SettingsModel,
    workflow: FeatureId,
    index: usize,
) -> Result<EditSchedule, String> {
    let preset = crate::generated::RFDETR_PRESET_CATALOG
        .get(index)
        .ok_or_else(|| "Generated model preset is unavailable.".to_owned())?;
    let projection = projection(settings, workflow)?;
    let input = projection.canonical_input()?;
    let resolution = preset.resolution as i32;
    let name = preset.presetname.to_string();
    settings.edit_fields(
        EditCadence::Debounced,
        [
            (
                projection.fields.key_fields.source,
                crate::generated::SettingsFieldValue::ModelSelectionSource(
                    ModelSelectionSource::Canonical,
                ),
            ),
            (
                projection.fields.key_fields.input,
                crate::generated::SettingsFieldValue::ModelArtifactInputKind(input),
            ),
            (
                projection.fields.key_fields.resolution,
                crate::generated::SettingsFieldValue::I32(resolution),
            ),
            (
                projection.fields.key_fields.preset,
                crate::generated::SettingsFieldValue::String(name),
            ),
            (
                projection.fields.key_fields.classlayoutpath,
                crate::generated::SettingsFieldValue::String(String::new()),
            ),
        ],
    )
}

fn browse_target(
    settings: &SettingsModel,
    workflow: FeatureId,
) -> Result<FileDialogTarget, String> {
    let dialog = projection(settings, workflow)?.custom_dialog()?;
    Ok(FileDialogTarget::ModelArtifactTarget(dialog.target.clone()))
}

pub(crate) fn select_artifact(
    settings: &mut SettingsModel,
    workflow: FeatureId,
    path: String,
) -> Result<EditSchedule, String> {
    use crate::generated::SettingsFieldValue as Value;
    let dialog = model_artifact_dialog(workflow, &path)?;
    let fields = [
        (
            dialog.key_fields.source,
            Value::ModelSelectionSource(ModelSelectionSource::Custom),
        ),
        (
            dialog.key_fields.input,
            Value::ModelArtifactInputKind(dialog.target.input),
        ),
        (dialog.stable_field_id, Value::String(path)),
        (
            dialog.key_fields.classlayoutpath,
            Value::String(String::new()),
        ),
    ];
    if workflow == FeatureId::Train {
        let [source, input, artifact, class_layout] = fields;
        settings.edit_fields(
            EditCadence::Immediate,
            [
                source,
                input,
                artifact,
                class_layout,
                (
                    crate::generated::constraint_workflowstrainrequestfromscratch().stable_field_id,
                    Value::Bool(false),
                ),
                (
                    crate::generated::constraint_workflowstrainrequestencoderweightspath()
                        .stable_field_id,
                    Value::String(String::new()),
                ),
                (
                    crate::generated::constraint_workflowstrainrequestresumepath().stable_field_id,
                    Value::String(String::new()),
                ),
            ],
        )
    } else if workflow == FeatureId::Live && dialog.target.input != ModelArtifactInputKind::Weights
    {
        let [source, input, artifact, class_layout] = fields;
        settings.edit_fields(
            EditCadence::Immediate,
            [
                source,
                input,
                artifact,
                class_layout,
                (
                    crate::generated::constraint_workflowsliverequestdeployment().stable_field_id,
                    Value::Bool(false),
                ),
            ],
        )
    } else {
        settings.edit_fields(EditCadence::Immediate, fields)
    }
}

fn apply_installed_artifact(
    settings: &mut SettingsModel,
    selector: &mut model_card::Component,
    installed: Option<&FileDialogSnapshot>,
    generation: u64,
) -> Result<EditSchedule, String> {
    let workflow = selector.workflow;
    let expected = browse_target(settings, workflow)?;
    let stale = || "The custom model selection is stale.".to_owned();
    let selection = installed
        .filter(|dialog| {
            !dialog.active
                && !dialog.cancellationrequested
                && dialog.generation == generation
                && generation > selector.applied_dialog_generation
                && dialog.target == expected
        })
        .and_then(|dialog| dialog.selection.as_ref())
        .filter(|selection| selection.target == expected)
        .ok_or_else(stale)?;
    let FileDialogCancelledOrFileDialogSelectedVariant::FileDialogSelected(selected) =
        &selection.result
    else {
        return Err(stale());
    };
    // The picker combines compatible extensions. Its opening input identifies
    // the dialog, while the selected extension determines the committed input.
    let schedule = select_artifact(settings, workflow, selected.path.clone())?;
    selector.applied_dialog_generation = generation;
    Ok(schedule)
}

/// The site reducer owns local state and focus. Only an admitted command
/// crosses into the application, which owns scheduling and native effects.
struct Selection<'a> {
    settings: &'a mut SettingsModel,
    workflow: FeatureId,
    refusal: Option<&'static str>,
    effect: Option<SelectionEffect>,
    focus: Option<(String, String)>,
}
enum SelectionEffect {
    Edit(EditSchedule),
    Browse(FileDialogTarget),
    Prepare,
    Stop,
}
impl Selection<'_> {
    fn allow_edit(&self) -> Result<(), String> {
        self.refusal.map_or(Ok(()), |reason| Err(reason.to_owned()))
    }
}
impl crate::studio::model_selector::Controller for Selection<'_> {
    fn weights_choose(&mut self, index: usize) -> Result<(), String> {
        self.allow_edit()?;
        self.effect = Some(SelectionEffect::Edit(choose_preset(
            self.settings,
            self.workflow,
            index,
        )?));
        Ok(())
    }

    fn weights_browse(&mut self) -> Result<(), String> {
        self.allow_edit()?;
        self.effect = Some(SelectionEffect::Browse(browse_target(
            self.settings,
            self.workflow,
        )?));
        Ok(())
    }

    fn weights_prepare(&mut self) -> Result<(), String> {
        self.effect = Some(SelectionEffect::Prepare);
        Ok(())
    }

    fn weights_stop(&mut self) -> Result<(), String> {
        self.effect = Some(SelectionEffect::Stop);
        Ok(())
    }

    fn restore_focus(&mut self, target: String, scope: String) {
        self.focus = Some((target, scope));
    }
}

impl App {
    fn selector_has_input(&self, workflow: FeatureId) -> bool {
        self.workspace.active() == workflow && !self.modal_active() && !self.status.open
    }

    pub(super) fn on_model_selection(
        &mut self,
        workflow: FeatureId,
        action: Action,
    ) -> Task<Message> {
        // Retained editors can settle an earlier picker after navigation,
        // but only the visible editor may initiate a new interaction.
        if !self.selector_has_input(workflow) {
            return Task::none();
        }
        let Some(selector) = self.workspace.model_selector_mut(workflow) else {
            return Task::none();
        };
        let origin = Origin::Editor(workflow);
        let refusal = (!self.model.model_edit_available(workflow)).then(|| {
            if self.model.primary_action_active(workflow) {
                "Execution settings are locked during admitted work."
            } else {
                "Model settings are unavailable."
            }
        });
        self.settings.state_mut().execution_edit_locked = self.model.execution_edit_locks();
        let state = selector.state(&self.model, self.settings.state());
        let mut owner = Selection {
            settings: self.settings.state_mut(),
            workflow,
            refusal,
            effect: None,
            focus: None,
        };
        if let Err(error) =
            selector
                .site
                .update(action, &mut owner, &crate::studio::Weights::new(&state))
        {
            self.model.report_error(origin, UiError::invalid(error));
            return Task::none();
        }
        let focus = owner.focus;
        let command = match owner.effect {
            Some(SelectionEffect::Edit(edit)) => {
                self.model.notices.clear_condition(origin);
                self.handle_settings_schedule(edit)
            }
            Some(SelectionEffect::Browse(target)) => {
                self.open_model_dialog(target);
                Task::none()
            }
            Some(SelectionEffect::Prepare) => {
                self.request_model(workflow);
                Task::none()
            }
            Some(SelectionEffect::Stop) => {
                self.stop_model(workflow);
                Task::none()
            }
            None => Task::none(),
        };
        if let Some((target, scope)) = focus
            && self.selector_has_input(workflow)
        {
            Task::batch([command, crate::studio::restore_focus(target, scope)])
        } else {
            command
        }
    }

    pub(super) fn consume_model_selection(&mut self, generation: u64) -> Task<Message> {
        let installed = self.model.file_dialog.as_ref();
        let Some(selection) = installed
            .filter(|dialog| !dialog.active && !dialog.cancellationrequested)
            .and_then(|dialog| dialog.selection.as_ref())
        else {
            return Task::none();
        };
        let FileDialogTarget::ModelArtifactTarget(target) = &selection.target else {
            return Task::none();
        };
        if !matches!(
            selection.result,
            FileDialogCancelledOrFileDialogSelectedVariant::FileDialogSelected(_)
        ) {
            return Task::none();
        }
        let workflow = target.workflow;
        let Some(selector) = self.workspace.model_selector_mut(workflow) else {
            return Task::none();
        };
        self.settings.state_mut().execution_edit_locked = self.model.execution_edit_locks();
        match apply_installed_artifact(self.settings.state_mut(), selector, installed, generation) {
            Ok(schedule) => self.model_artifact_applied(workflow, schedule),
            Err(error) => {
                self.model
                    .report_error(Origin::Editor(workflow), UiError::invalid(error));
                Task::none()
            }
        }
    }

    pub(super) fn model_artifact_applied(
        &mut self,
        workflow: FeatureId,
        schedule: EditSchedule,
    ) -> Task<Message> {
        self.model.notices.clear_condition(Origin::Editor(workflow));
        if workflow == FeatureId::Train {
            if let Some(saved) = self.model.workflow.output.saved_mut() {
                saved.continuation_selected = true;
            }
            if self
                .model
                .workflow
                .pending_start
                .as_ref()
                .is_some_and(|pending| pending.feature == FeatureId::Train)
            {
                self.model.workflow.cancel_start();
            }
            self.model.workflow.train_continuation.refresh_requested = true;
        }
        let task = self.handle_settings_schedule(schedule);
        self.advance_start();
        task
    }

    pub(super) fn request_model(&mut self, page: FeatureId) {
        self.model
            .begin_admission(ApplicationIntentEndpoint::ModelSelect);
        if self.settings.has_local_edits()
            || !self
                .settings
                .draft()
                .is_some_and(|draft| self.model.model_selection_available(draft, page))
        {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::ModelSelect,
                UiError::busy("Wait for settings and model activity to finish."),
            );
            return;
        }
        let workflow = page;
        let Some(receipt) = self
            .model
            .workflow
            .model_selection_receipt(workflow, self.settings.draft().unwrap())
        else {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::ModelSelect,
                UiError::invalid("Settings are not installed yet."),
            );
            return;
        };
        let registered = self.model.register_model_select_intent(receipt);
        let _ = self.submit_registered_intent(registered);
    }

    pub(super) fn stop_model(&mut self, page: FeatureId) {
        if self
            .model
            .workflow
            .pending_start
            .as_ref()
            .is_some_and(|pending| {
                pending.feature == page && pending.preparation != StartPreparation::Waiting
            })
        {
            self.model.workflow.cancel_start();
            self.advance_start_cancellation();
            return;
        }
        if self.model.model_stop_available() {
            let registered = self.model.register_model_stop_intent(page);
            let _ = self.submit_registered_intent(registered);
        }
    }
}
