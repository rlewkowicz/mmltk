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

/// Resolve generated model fields for the workflow or explain why the settings draft cannot supply
/// them.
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

/// Pair source and input updates with a reset of the previous class layout path.
fn selection_fields(
    fields: &crate::generated::ModelSelectionFields,
    source: ModelSelectionSource,
    input: ModelArtifactInputKind,
) -> [(u64, crate::generated::SettingsFieldValue); 3] {
    use crate::generated::SettingsFieldValue as Value;
    [
        (fields.source, Value::ModelSelectionSource(source)),
        (fields.input, Value::ModelArtifactInputKind(input)),
        (fields.classlayoutpath, Value::String(String::new())),
    ]
}

/// Stage a debounced canonical preset edit including its resolution and input kind.
fn choose_preset(
    settings: &mut SettingsModel,
    workflow: FeatureId,
    index: usize,
) -> Result<EditSchedule, String> {
    let preset = crate::generated::RFDETR_PRESET_CATALOG
        .get(index)
        .ok_or_else(|| "Generated model preset is unavailable.".to_owned())?;
    let projection = projection(settings, workflow)?;
    let fields = &projection.fields.key_fields;
    let [source, input, clear_layout] = selection_fields(
        fields,
        ModelSelectionSource::Canonical,
        projection.canonical_input()?,
    );
    settings.edit_fields(
        EditCadence::Debounced,
        [
            source,
            input,
            (
                fields.resolution,
                crate::generated::SettingsFieldValue::I32(preset.resolution as i32),
            ),
            (
                fields.preset,
                crate::generated::SettingsFieldValue::String(preset.presetname.to_string()),
            ),
            clear_layout,
        ],
    )
}

/// Resolve the workflow's current custom artifact picker target.
fn browse_target(
    settings: &SettingsModel,
    workflow: FeatureId,
) -> Result<FileDialogTarget, String> {
    let dialog = projection(settings, workflow)?.custom_dialog()?;
    Ok(FileDialogTarget::ModelArtifactTarget(dialog.target.clone()))
}

/// Apply a path-derived custom input immediately and clear incompatible workflow settings.
pub(crate) fn select_artifact(
    settings: &mut SettingsModel,
    workflow: FeatureId,
    path: String,
) -> Result<EditSchedule, String> {
    use crate::generated::SettingsFieldValue as Value;
    let dialog = model_artifact_dialog(workflow, &path)?;
    let [source, input, clear_layout] = selection_fields(
        &dialog.key_fields,
        ModelSelectionSource::Custom,
        dialog.target.input,
    );
    let fields = [
        source,
        input,
        (dialog.stable_field_id, Value::String(path)),
        clear_layout,
    ];
    let extra = match workflow {
        FeatureId::Train => [
            Some((
                crate::generated::constraint_workflowstrainrequestfromscratch().stable_field_id,
                Value::Bool(false),
            )),
            Some((
                crate::generated::constraint_workflowstrainrequestencoderweightspath()
                    .stable_field_id,
                Value::String(String::new()),
            )),
            Some((
                crate::generated::constraint_workflowstrainrequestresumepath().stable_field_id,
                Value::String(String::new()),
            )),
        ],
        FeatureId::Live if dialog.target.input != ModelArtifactInputKind::Weights => [
            Some((
                crate::generated::constraint_workflowsliverequestdeployment().stable_field_id,
                Value::Bool(false),
            )),
            None,
            None,
        ],
        _ => [None, None, None],
    };
    settings.edit_fields(
        EditCadence::Immediate,
        fields.into_iter().chain(extra.into_iter().flatten()),
    )
}

/// Borrowed result of a completed file selection.
pub(super) struct SelectedFile<'a> {
    /// Dialog snapshot retaining the generation and cancellation state.
    pub(super) dialog: &'a FileDialogSnapshot,
    /// Original destination attached to the completed selection.
    pub(super) target: &'a FileDialogTarget,
    /// Chosen file path borrowed from the result.
    pub(super) path: &'a str,
}

/// Extract a selected file only after the dialog closes with a successful choice.
pub(super) fn selected_file(dialog: &FileDialogSnapshot) -> Option<SelectedFile<'_>> {
    if dialog.active {
        return None;
    }
    let selection = dialog.selection.as_ref()?;
    let FileDialogCancelledOrFileDialogSelectedVariant::FileDialogSelected(selected) =
        &selection.result
    else {
        return None;
    };
    Some(SelectedFile {
        dialog,
        target: &selection.target,
        path: &selected.path,
    })
}

/// Apply a matching unconsumed picker generation and derive the committed input from the selected
/// extension.
fn apply_installed_artifact(
    settings: &mut SettingsModel,
    selector: &mut model_card::Component,
    installed: Option<SelectedFile<'_>>,
    generation: u64,
) -> Result<EditSchedule, String> {
    let workflow = selector.workflow;
    let expected = browse_target(settings, workflow)?;
    let selected = installed
        .filter(|selection| {
            !selection.dialog.cancellationrequested
                && selection.dialog.generation == generation
                && generation > selector.applied_dialog_generation
                && selection.dialog.target == expected
                && selection.target == &expected
        })
        .ok_or_else(|| "The custom model selection is stale.".to_owned())?;
    // The picker combines compatible extensions. Its opening input identifies
    // the dialog, while the selected extension determines the committed input.
    let schedule = select_artifact(settings, workflow, selected.path.to_owned())?;
    selector.applied_dialog_generation = generation;
    Ok(schedule)
}

/// The site reducer owns local state and focus. Only an admitted command
/// crosses into the application, which owns scheduling and native effects.
struct Selection<'a> {
    /// Editable draft used while reducing the selector command.
    settings: &'a mut SettingsModel,
    /// Feature whose generated settings fields are being edited.
    workflow: FeatureId,
    /// Optional reason that prevents a new edit.
    refusal: Option<&'static str>,
    /// Admitted work to schedule after the local reduction.
    effect: Option<SelectionEffect>,
    /// Requested focus target and enclosing scope.
    focus: Option<(String, String)>,
}
/// Single application effect produced by a model selector interaction.
enum SelectionEffect {
    /// Schedule changes already applied to the local draft.
    Edit(
        /// Timing policy returned by the settings editor.
        EditSchedule,
    ),
    /// Open the custom artifact picker.
    Browse(
        /// Workflow-specific destination of the file selection.
        FileDialogTarget,
    ),
    /// Start preparation of the selected model.
    Prepare,
    /// Request cancellation of ongoing preparation.
    Stop,
}
impl Selection<'_> {
    /// Convert an active editing refusal into a user-facing error.
    fn allow_edit(&self) -> Result<(), String> {
        self.refusal.map_or(Ok(()), |reason| Err(reason.to_owned()))
    }
}
impl crate::studio::model_selector::Controller for Selection<'_> {
    /// Stage the indexed preset when edits are allowed and record its schedule.
    fn weights_choose(&mut self, index: usize) -> Result<(), String> {
        self.allow_edit()?;
        self.effect = Some(SelectionEffect::Edit(choose_preset(
            self.settings,
            self.workflow,
            index,
        )?));
        Ok(())
    }

    /// Resolve the current picker target and request a browse effect.
    fn weights_browse(&mut self) -> Result<(), String> {
        self.allow_edit()?;
        self.effect = Some(SelectionEffect::Browse(browse_target(
            self.settings,
            self.workflow,
        )?));
        Ok(())
    }

    /// Record a request to prepare the selected weights.
    fn weights_prepare(&mut self) -> Result<(), String> {
        self.effect = Some(SelectionEffect::Prepare);
        Ok(())
    }

    /// Record a request to stop preparation.
    fn weights_stop(&mut self) -> Result<(), String> {
        self.effect = Some(SelectionEffect::Stop);
        Ok(())
    }

    /// Keep the target and scope for focus restoration after reduction.
    fn restore_focus(&mut self, target: String, scope: String) {
        self.focus = Some((target, scope));
    }
}

impl App {
    /// Allow interaction only on the active page without a modal or open status panel.
    fn selector_has_input(&self, workflow: FeatureId) -> bool {
        self.workspace.active() == workflow && !self.modal_active() && !self.status.open
    }

    /// Reduce a visible selector action and schedule the resulting application effect and focus
    /// changes.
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
            Some(SelectionEffect::Edit(edit)) => self.model_artifact_applied(workflow, edit),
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

    /// Deliver a completed picker result to its retained selector, rejecting stale Live targets.
    pub(super) fn consume_model_selection(&mut self, generation: u64) -> Task<Message> {
        let Some(selection) = self
            .model
            .file_dialog
            .as_ref()
            .and_then(selected_file)
            .filter(|selection| !selection.dialog.cancellationrequested)
        else {
            return Task::none();
        };
        let FileDialogTarget::ModelArtifactTarget(target) = selection.target else {
            return Task::none();
        };
        let workflow = target.workflow;
        if workflow == FeatureId::Live
            && selection.dialog.livetarget.as_ref().is_none_or(|target| {
                !self
                    .settings
                    .state()
                    .matches_live_target(target, self.model.settings_snapshot.as_ref())
            })
        {
            self.model.report_error(
                Origin::Editor(workflow),
                UiError::invalid("The Live model slot changed during file selection."),
            );
            return Task::none();
        }
        let Some(selector) = self.workspace.model_selector_mut(workflow) else {
            return Task::none();
        };
        self.settings.state_mut().execution_edit_locked = self.model.execution_edit_locks();
        match apply_installed_artifact(
            self.settings.state_mut(),
            selector,
            Some(selection),
            generation,
        ) {
            Ok(schedule) => self.model_artifact_applied(workflow, schedule),
            Err(error) => {
                self.model
                    .report_error(Origin::Editor(workflow), UiError::invalid(error));
                Task::none()
            }
        }
    }

    /// Schedule the artifact edit and refresh continuation state when the training input changes.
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
            self.model.workflow.cancel_start_for(FeatureId::Train);
            self.model.workflow.train_continuation.refresh_requested = true;
        }
        let task = self.handle_settings_schedule(schedule);
        self.advance_start();
        task
    }

    /// Admit model selection from the current draft and submit the registered selection receipt.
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
            .model_selection_receipt(workflow, self.settings.draft().unwrap())
        else {
            self.model.report_admission_error(
                ApplicationIntentEndpoint::ModelSelect,
                UiError::invalid("Settings are not installed yet."),
            );
            return;
        };
        let registered = self.model.register_model_select_intent(receipt);
        let _ = self.submit_registered_intent(registered, |_, _| {});
    }

    /// Cancel active workflow preparation or issue an available native model stop.
    pub(super) fn stop_model(&mut self, page: FeatureId) {
        if self
            .model
            .workflow
            .preparation(page)
            .is_some_and(|preparation| preparation != StartPreparation::Waiting)
        {
            self.model.workflow.cancel_start();
            self.advance_start_cancellation();
            return;
        }
        if self.model.model_stop_available() {
            let registered = self.model.register_model_stop_intent();
            let _ = self.submit_registered_intent(registered, |_, _| {});
        }
    }
}
