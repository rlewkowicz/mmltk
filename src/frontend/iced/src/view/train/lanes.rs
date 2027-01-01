//! Training membership and grouped worker assignments. The editor owns its
//! pending worker text until both vectors can be applied in one transaction.
use crate::generated::*;
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use std::borrow::Cow;

/// Borrow unsaved worker text or format installed integers as a comma-separated list.
pub(super) fn worker_text<'a>(pending: Option<&'a str>, installed: &[i32]) -> Cow<'a, str> {
    pending.map_or_else(
        || {
            Cow::Owned(
                installed
                    .iter()
                    .map(i32::to_string)
                    .collect::<Vec<_>>()
                    .join(", "),
            )
        },
        Cow::Borrowed,
    )
}

/// Select the global recipe or an existing model ID, rejecting missing models.
pub(super) fn select(settings: &mut SettingsModel, id: Option<u64>) -> Result<(), String> {
    if id.is_some_and(|id| {
        settings.draft.as_ref().is_none_or(|draft| {
            !draft
                .workflows
                .train
                .request
                .laneconfiguration
                .models
                .iter()
                .any(|model| model.modelid == id)
        })
    }) {
        return Err("The selected training model is unavailable.".into());
    }
    settings.select_recipe_model(id);
    Ok(())
}

/// Require positive lanes and request native membership changes outside shared-gradient mode.
pub(super) fn count(settings: &mut SettingsModel, value: i32) -> Result<EditSchedule, String> {
    if value < 1 {
        return Err("Lane count must be positive.".into());
    }
    let independent = settings.draft.as_ref().is_some_and(|draft| {
        draft.workflows.train.request.laneconfiguration.mode != TrainLaneMode::SharedGradients
    });
    if independent {
        settings.resize_training_models(value as u32)
    } else {
        settings.edit(EditCadence::Debounced, |draft| {
            edit_workflowstrainrequestlanes(draft, value)
        })
    }
}

/// Submit optional comma-separated counts and caps in worker order, requiring nonnegative values
/// and a feasible allocation of the full batch.
pub(super) fn apply_workers(settings: &mut SettingsModel) -> Result<EditSchedule, String> {
    let request = &settings
        .draft
        .as_ref()
        .ok_or("Settings unavailable")?
        .workflows
        .train
        .request;
    let parse = |value: Option<&str>, installed: &[i32]| -> Result<Vec<i32>, String> {
        match value {
            None => Ok(installed.to_vec()),
            Some(value) if value.trim().is_empty() => Ok(Vec::new()),
            Some(value) => value
                .split(',')
                .map(|part| {
                    part.trim()
                        .parse::<i32>()
                        .map_err(|_| "Enter worker values as comma-separated integers.".to_string())
                })
                .collect(),
        }
    };
    let counts = parse(settings.worker_counts.as_deref(), &request.rankbatches)?;
    let caps = parse(settings.worker_caps.as_deref(), &request.rankcaps)?;
    let workers = if request.workerdevices.is_empty() {
        request.deviceids.len().max(1)
    } else {
        request.workerdevices.len()
    };
    for vector in [&counts, &caps] {
        if (!vector.is_empty() && vector.len() != workers) || vector.iter().any(|v| *v < 0) {
            return Err(format!(
                "Enter {workers} nonnegative values in worker order or clear the field."
            ));
        }
    }
    let total = |values: &[i32]| values.iter().map(|v| *v as u64).sum::<u64>();
    if !counts.is_empty() && total(&counts) != request.batchsize {
        return Err(format!(
            "Worker counts must total {} images.",
            request.batchsize
        ));
    }
    if (!caps.is_empty() && total(&caps) < request.batchsize)
        || counts.iter().zip(&caps).any(|(count, cap)| count > cap)
    {
        return Err("Raise the worker caps to admit all requested images.".into());
    }
    let edit = settings.edit_group(EditCadence::Immediate, |draft| {
        [
            edit_workflowstrainrequestrankbatches(draft, counts),
            edit_workflowstrainrequestrankcaps(draft, caps),
        ]
    })?;
    settings.submitted_workers();
    Ok(edit)
}

/// Edit a cloned lane configuration and queue its replacement only if the edit succeeds.
pub(super) fn configure(
    settings: &mut SettingsModel,
    edit: impl FnOnce(&mut TrainLaneConfiguration) -> Result<(), String>,
) -> Result<EditSchedule, String> {
    let mut configuration = settings
        .draft
        .as_ref()
        .ok_or("Settings unavailable")?
        .workflows
        .train
        .request
        .laneconfiguration
        .clone();
    edit(&mut configuration)?;
    settings.replace_training_lanes(configuration)
}

/// Change the selected model within a lane transaction, failing without a matching selection.
pub(super) fn edit_model(
    settings: &mut SettingsModel,
    edit: impl FnOnce(&mut TrainModelSettings),
) -> Result<EditSchedule, String> {
    let selected = settings.recipe_model;
    configure(settings, move |configuration| {
        let model = configuration
            .models
            .iter_mut()
            .find(|model| Some(model.modelid) == selected)
            .ok_or("Select a model")?;
        edit(model);
        Ok(())
    })
}
