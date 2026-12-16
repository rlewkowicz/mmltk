use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view::shared::{CardHeading, card_section, controls};
use crate::view::workflow::fields;
use iced::widget::{button, checkbox, column, text, text_input};

#[derive(Debug, Clone)]
pub enum Message {
    Count(i32),
    ValidationCount(i32),
    ExecutionLanes(i32),
    Reserve(i32),
    Automatic(bool),
    Normalization(TrainingNormalization),
    Counts(String),
    Caps(String),
    ApplyWorkers,
    Mode(TrainLaneMode),
    Scope(Option<u64>),
    Seed(u64),
    Coefficient(f64),
    Balancing(TrainBalancing),
    RareThreshold(f64),
    RepeatFactor(f64),
    DrawMultiplier(f64),
    Cadence(TrainMergeCadence),
    MergeRounds(u64),
    FinalPolicy(Option<TrainFinalPolicy>),
}

pub fn update(
    settings: &mut SettingsModel,
    message: Message,
) -> Result<Option<EditSchedule>, String> {
    let cadence = EditCadence::Debounced;
    match message {
        Message::Scope(id) => {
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
            settings.recipe_model = id;
            return Ok(None);
        }
        Message::Count(value) => {
            if value < 1 {
                return Err("Lane count must be positive.".into());
            }
            let independent = settings.draft.as_ref().is_some_and(|draft| {
                draft.workflows.train.request.laneconfiguration.mode
                    != TrainLaneMode::SharedGradients
            });
            return Ok(Some(if independent {
                settings.resize_training_models(value as u32)?
            } else {
                settings.edit(cadence, |draft| {
                    edit_workflowstrainrequestlanes(draft, value)
                })?
            }));
        }
        Message::Counts(value) => {
            settings.edit_worker_text(true, value)?;
            return Ok(None);
        }
        Message::Caps(value) => {
            settings.edit_worker_text(false, value)?;
            return Ok(None);
        }
        Message::ApplyWorkers => {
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
                            part.trim().parse::<i32>().map_err(|_| {
                                "Enter worker values as comma-separated integers.".to_string()
                            })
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
                if (!vector.is_empty() && vector.len() != workers) || vector.iter().any(|v| *v < 0)
                {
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
            return Ok(Some(edit));
        }
        Message::ExecutionLanes(value) => {
            return settings
                .edit(cadence, |draft| {
                    edit_workflowstrainrequestexecutionlanes(draft, value)
                })
                .map(Some);
        }
        Message::Reserve(value) => {
            return settings
                .edit(cadence, |draft| {
                    edit_workflowstrainrequestdesktopreservemib(draft, value)
                })
                .map(Some);
        }
        Message::Automatic(value) => {
            return settings
                .edit(cadence, |draft| {
                    edit_workflowstrainrequestautomaticbatches(draft, value)
                })
                .map(Some);
        }
        Message::Normalization(value) => {
            return settings
                .edit(cadence, |draft| {
                    edit_workflowstrainrequestnormalization(draft, value)
                })
                .map(Some);
        }
        Message::ValidationCount(value) => {
            return settings
                .edit(cadence, |draft| {
                    edit_workflowstrainrequestvalidationlanes(draft, value)
                })
                .map(Some);
        }
        Message::Balancing(value) => {
            return settings
                .edit(cadence, |draft| {
                    edit_workflowstrainrequestdatapolicybalancing(draft, value)
                })
                .map(Some);
        }
        Message::RareThreshold(value) => {
            return settings
                .edit(cadence, |draft| {
                    edit_workflowstrainrequestdatapolicyrarethreshold(draft, value)
                })
                .map(Some);
        }
        Message::RepeatFactor(value) => {
            return settings
                .edit(cadence, |draft| {
                    edit_workflowstrainrequestdatapolicymaximumrepeatfactor(draft, value)
                })
                .map(Some);
        }
        Message::DrawMultiplier(value) => {
            return settings
                .edit(cadence, |draft| {
                    edit_workflowstrainrequestdatapolicymaximumdrawmultiplier(draft, value)
                })
                .map(Some);
        }
        _ => {}
    }
    let mut configuration = settings
        .draft
        .as_ref()
        .ok_or("Settings unavailable")?
        .workflows
        .train
        .request
        .laneconfiguration
        .clone();
    match message {
        Message::Mode(mode) => configuration.mode = mode,
        Message::Cadence(value) => configuration.mergecadence = value,
        Message::MergeRounds(value) => configuration.mergerounds = value,
        Message::FinalPolicy(value) => configuration.finalpolicy = value,
        Message::Seed(value) => {
            configuration
                .models
                .iter_mut()
                .find(|model| Some(model.modelid) == settings.recipe_model)
                .ok_or("Select a model")?
                .seed = value
        }
        Message::Coefficient(value) => {
            configuration
                .models
                .iter_mut()
                .find(|model| Some(model.modelid) == settings.recipe_model)
                .ok_or("Select a model")?
                .coefficient = value
        }
        _ => unreachable!(),
    }
    settings.replace_training_lanes(configuration).map(Some)
}

pub fn execution<'a>(
    request: &'a TrainRequest,
    settings: &SettingsModel,
    enabled: bool,
    admitted: Option<&TrainingExecutionFacts>,
) -> Element<'a, Message> {
    let configuration = &request.laneconfiguration;
    let enabled = enabled && !settings.training_membership_pending();
    let mut modes = controls::grid(134.0, 3);
    for mode in TRAIN_LANE_MODE_VALUES {
        let label = match mode {
            TrainLaneMode::SharedGradients => "Shared gradients",
            TrainLaneMode::Independent => "Independent models",
            TrainLaneMode::PeriodicAveraging => "Periodic averaging",
        };
        modes = modes.push(controls::selected_cell(
            format!("train.mode.{mode:?}"),
            label,
            configuration.mode == *mode,
            enabled.then_some(Message::Mode(*mode)),
        ));
    }
    let display = |values: &[i32]| {
        values
            .iter()
            .map(i32::to_string)
            .collect::<Vec<_>>()
            .join(", ")
    };
    let counts = display(&request.rankbatches);
    let caps = display(&request.rankcaps);
    let mut execution = column![
        modes,
        fields::numeric_grid()
            .push(fields::number_i32("Execution lanes per worker (0 for default)", request.executionlanes, constraint_workflowstrainrequestexecutionlanes(), enabled, Message::ExecutionLanes))
            .push(fields::number_i32("Desktop reserve per GPU (MiB)", request.desktopreservemib, constraint_workflowstrainrequestdesktopreservemib(), enabled, Message::Reserve)),
        checkbox(request.automaticbatches).focusable().id("train.batch.automatic").label("Allow measured redistribution from the starting counts").on_toggle_maybe(enabled.then_some(Message::Automatic)),
        text("Enter comma-separated values in rank order. Counts must add up to the global batch. Clear both fields for equal shares without caps.").size(12),
        text_input("Images per worker", settings.worker_counts.as_deref().unwrap_or(&counts)).id("train.batch.counts").on_input_maybe(enabled.then_some(Message::Counts)),
        text_input("Maximum images per worker", settings.worker_caps.as_deref().unwrap_or(&caps)).id("train.batch.caps").on_input_maybe(enabled.then_some(Message::Caps)),
        button("Apply counts and caps").id("train.batch.apply").on_press_maybe(enabled.then_some(Message::ApplyWorkers)),
    ].spacing(6);
    if training_local_exchange(request.transport, !request.workerdevices.is_empty()) {
        let alternating = request.normalization == TrainingNormalization::AlternateCardGlobal;
        execution = execution.push(
            checkbox(alternating)
                .focusable()
                .id("train.batch.alternate")
                .label("Alternate per-GPU and global BatchNorm by epoch (experimental)")
                .on_toggle_maybe(enabled.then_some(|selected| {
                    Message::Normalization(if selected {
                        TrainingNormalization::AlternateCardGlobal
                    } else {
                        TrainingNormalization::Global
                    })
                })),
        );
    }
    let Some(facts) = admitted else {
        return execution.into();
    };
    execution = execution.push(
        text(format!(
            "Admitted images per worker {:?} · Per GPU {:?} · Active BatchNorm layers {} · {:?}",
            facts.rankbatches, facts.cardbatches, facts.activebatchnorm, facts.normalization
        ))
        .size(12),
    );
    for worker in &facts.workerplan {
        execution = execution.push(
            text(format!(
                "Rank {} of {} · GPU {} · local rank {} · NUMA {} · CPUs {} · loader workers {}\n{}",
                worker.rank, worker.worldsize, worker.deviceid, worker.localrank,
                worker.numanode, worker.cpuaffinity, worker.workerbudget, worker.gpuuuid
            )).size(12)
        );
    }
    execution.into()
}

pub fn recipe_scope<'a>(
    request: &'a TrainRequest,
    settings: &SettingsModel,
    enabled: bool,
) -> Element<'a, Message> {
    let configuration = &request.laneconfiguration;
    let enabled = enabled && !settings.training_membership_pending();
    let mut scopes = controls::grid(100.0, 5).push(controls::selected_cell(
        "train.recipe.global",
        "Global defaults",
        settings.recipe_model.is_none(),
        Some(Message::Scope(None)),
    ));
    for model in &configuration.models {
        scopes = scopes.push(controls::selected_cell(
            format!("train.recipe.model.{}", model.modelid),
            text(format!("Model {}", model.modelid)),
            settings.recipe_model == Some(model.modelid),
            Some(Message::Scope(Some(model.modelid))),
        ));
    }
    let mut content = column![
        scopes,
        text("New models copy the settled global recipe. Existing model recipes and overrides remain independent.").size(12),
    ].spacing(8);
    if let Some(model) = configuration
        .models
        .iter()
        .find(|model| Some(model.modelid) == settings.recipe_model)
    {
        let coefficient = constraint_trainmodelsettingscoefficient();
        content = content.push(
            fields::numeric_grid()
                .push(fields::number_u64(
                    "Model seed",
                    model.seed,
                    constraint_trainmodelsettingsseed(),
                    enabled,
                    Message::Seed,
                ))
                .push(fields::number_f64(
                    "Soup coefficient",
                    model.coefficient,
                    coefficient,
                    enabled,
                    Message::Coefficient,
                )),
        );
    }
    card_section("Recipe scope", CardHeading::H3, content)
}

pub fn balancing<'a>(request: &'a TrainRequest, enabled: bool) -> Element<'a, Message> {
    let mut balancing = controls::grid(122.0, 3);
    for choice in TRAIN_BALANCING_VALUES {
        let label = match choice {
            TrainBalancing::Off => "Off",
            TrainBalancing::Stratified => "Stratified",
            TrainBalancing::RareRepeatsStratified => "Rare repeats + Stratified",
        };
        balancing = balancing.push(controls::selected_cell(
            format!("train.balancing.{choice:?}"),
            label,
            request.datapolicy.balancing == *choice,
            enabled.then_some(Message::Balancing(*choice)),
        ));
    }
    let mut content = column![text("Class balancing"), balancing,
        text("Balancing changes exposure; it cannot create missing class support. Unique images and repeated draws remain distinct.").size(12)].spacing(crate::view::workflow::FIELD_SPACING);
    if request.datapolicy.balancing == TrainBalancing::RareRepeatsStratified {
        content = content.push(
            fields::numeric_grid()
                .push(fields::number_f64(
                    "Rare threshold",
                    request.datapolicy.rarethreshold,
                    constraint_workflowstrainrequestdatapolicyrarethreshold(),
                    enabled,
                    Message::RareThreshold,
                ))
                .push(fields::number_f64(
                    "Maximum repeat factor",
                    request.datapolicy.maximumrepeatfactor,
                    constraint_workflowstrainrequestdatapolicymaximumrepeatfactor(),
                    enabled,
                    Message::RepeatFactor,
                ))
                .push(fields::number_f64(
                    "Maximum draw multiplier",
                    request.datapolicy.maximumdrawmultiplier,
                    constraint_workflowstrainrequestdatapolicymaximumdrawmultiplier(),
                    enabled,
                    Message::DrawMultiplier,
                )),
        );
    }
    content.into()
}

pub fn merging<'a>(request: &'a TrainRequest, enabled: bool) -> Element<'a, Message> {
    let configuration = &request.laneconfiguration;
    let mut content = column![].spacing(crate::view::workflow::FIELD_SPACING);
    if configuration.mode == TrainLaneMode::PeriodicAveraging {
        let mut cadence = controls::grid(115.0, 2);
        for value in TRAIN_MERGE_CADENCE_VALUES {
            cadence = cadence.push(controls::selected_cell(
                format!("train.merge.{value:?}"),
                match value {
                    TrainMergeCadence::Epoch => "Each epoch",
                    TrainMergeCadence::Rounds => "Every N rounds",
                },
                configuration.mergecadence == *value,
                enabled.then_some(Message::Cadence(*value)),
            ));
        }
        content = content.push(text("Merge cadence")).push(cadence)
            .push(fields::number_u64("Merge rounds", configuration.mergerounds, constraint_trainlaneconfigurationmergerounds(), enabled && configuration.mergecadence == TrainMergeCadence::Rounds, Message::MergeRounds))
            .push(text("Experimental: periodic averaging supports mixed optimizers; optimizer state and EMA remain per model.").size(12));
    }
    let effective = effective_train_final_policy(configuration);
    let mut policies = controls::grid(105.0, 5).push(
        controls::action_cell(
            "Mode default",
            enabled.then_some(Message::FinalPolicy(None)),
        )
        .id("train.final.default"),
    );
    for policy in TRAIN_FINAL_POLICY_VALUES {
        let label = match policy {
            TrainFinalPolicy::Off => "Off",
            TrainFinalPolicy::Uniform => "Uniform",
            TrainFinalPolicy::Explicit => "Explicit",
            TrainFinalPolicy::ValidationGreedy => "Validation-greedy",
        };
        policies = policies.push(controls::selected_cell(
            format!("train.final.{policy:?}"),
            label,
            effective == *policy,
            enabled.then_some(Message::FinalPolicy(Some(*policy))),
        ));
    }
    content.push(card_section(
        "Final model soup",
        CardHeading::H2,
        column![policies, text("Experimental: RF-DETR soups select native ordinary or EMA artifacts using validation. Individual models remain available.").size(12)]
            .spacing(crate::view::workflow::FIELD_SPACING),
    )).into()
}
