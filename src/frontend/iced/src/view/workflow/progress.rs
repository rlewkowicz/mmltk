pub fn fraction(completed: u64, total: u64) -> f32 {
    if total == 0 {
        return 0.0;
    }
    (completed.min(total) as f64 / total as f64) as f32
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Presentation {
    Hidden,
    Active,
    Determinate {
        stage: String,
        activity: String,
        completed: u64,
        total: u64,
    },
    OpenEnded {
        stage: String,
        activity: String,
        completed: u64,
    },
    Terminal {
        outcome: String,
        detail: String,
    },
}

pub fn compute_presentation(state: Option<&crate::generated::ComputeUiState>) -> Presentation {
    let Some(state) = state else {
        return Presentation::Hidden;
    };
    if !state.active {
        return match state.terminal.outcome {
            crate::generated::ComputeOperationOutcome::Idle
            | crate::generated::ComputeOperationOutcome::Failed
            | crate::generated::ComputeOperationOutcome::Refused => Presentation::Hidden,
            outcome => Presentation::Terminal {
                outcome: format!("{outcome:?}"),
                detail: if state.terminal.detail.is_empty() {
                    state.terminal.output.clone()
                } else {
                    state.terminal.detail.clone()
                },
            },
        };
    }
    if state.progress.sequence == 0 || state.progress.status.is_empty() {
        return if state.terminal.detail.is_empty()
            || matches!(
                state.terminal.outcome,
                crate::generated::ComputeOperationOutcome::Failed
                    | crate::generated::ComputeOperationOutcome::Refused
            ) {
            Presentation::Active
        } else {
            Presentation::OpenEnded {
                stage: state.terminal.detail.clone(),
                activity: String::new(),
                completed: 0,
            }
        };
    }
    if state.progress.total == 0 {
        Presentation::OpenEnded {
            stage: state.progress.status.clone(),
            activity: String::new(),
            completed: state.progress.completed,
        }
    } else {
        Presentation::Determinate {
            stage: state.progress.status.clone(),
            activity: String::new(),
            completed: state.progress.completed,
            total: state.progress.total,
        }
    }
}

pub fn model_presentation(state: Option<&crate::generated::ModelUiState>) -> Presentation {
    let Some(state) = state else {
        return Presentation::Hidden;
    };
    if state.terminal.outcome == crate::generated::ModelSelectionOutcome::CancellationRequested {
        return Presentation::Terminal {
            outcome: format!("{:?}", state.terminal.outcome),
            detail: state.terminal.detail.clone(),
        };
    }
    if state.active {
        if state.progress.stage == crate::generated::ModelProgressStage::Idle
            && state.progress.activity.is_empty()
            && state.progress.completed == 0
        {
            return Presentation::Active;
        }
        let stage = format!("{:?}", state.progress.stage);
        if state.progress.totalknown && state.progress.total > 0 {
            return Presentation::Determinate {
                stage,
                activity: state.progress.activity.clone(),
                completed: state.progress.completed.min(state.progress.total),
                total: state.progress.total,
            };
        }
        return Presentation::OpenEnded {
            stage,
            activity: state.progress.activity.clone(),
            completed: state.progress.completed,
        };
    }
    match state.terminal.outcome {
        crate::generated::ModelSelectionOutcome::Idle
        | crate::generated::ModelSelectionOutcome::Rejected => Presentation::Hidden,
        outcome => Presentation::Terminal {
            outcome: format!("{outcome:?}"),
            detail: state.terminal.detail.clone(),
        },
    }
}

#[derive(Default)]
pub(crate) struct Progress {
    pub(crate) active: bool,
    pub(crate) terminal: bool,
    pub(crate) stage: String,
    pub(crate) activity: String,
    pub(crate) completed: u64,
    pub(crate) total: u64,
    pub(crate) fraction: f32,
}

impl From<Presentation> for Progress {
    fn from(value: Presentation) -> Self {
        match value {
            Presentation::Hidden => Self::default(),
            Presentation::Active => Self {
                active: true,
                ..Self::default()
            },
            Presentation::Terminal { outcome, detail } => Self {
                terminal: true,
                stage: outcome,
                activity: detail,
                ..Self::default()
            },
            Presentation::OpenEnded {
                stage,
                activity,
                completed,
            } => Self {
                stage,
                activity,
                completed,
                ..Self::default()
            },
            Presentation::Determinate {
                stage,
                activity,
                completed,
                total,
            } => Self {
                stage,
                activity,
                completed,
                total,
                fraction: fraction(completed, total),
                ..Self::default()
            },
        }
    }
}

pub(crate) fn compute(state: Option<&crate::generated::ComputeUiState>) -> Progress {
    compute_presentation(state).into()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn operation_progress_tracks_state_in_the_validation_card() {
        let renderer = crate::view::shared::transition::tests::renderer();
        let source = crate::view::validate::ValidationInput {
            training_split: true,
            field: 0,
            path: "",
            known: false,
            available: false,
        };
        let render = |value: Presentation| {
            let card = crate::studio::validate::view(&Default::default(), &source, value.into());
            crate::gui_inspector::Snapshot::inspect(card, &renderer, iced::Size::new(245.0, 700.0))
        };
        let idle = render(Presentation::Hidden);
        let base = idle.texts().collect::<Vec<_>>();
        assert_eq!(base.last(), Some(&"No dataset selected"));
        let cases: [(Presentation, &[&str]); 4] = [
            (Presentation::Active, &["Active"]),
            (
                Presentation::OpenEnded {
                    stage: "Reading".into(),
                    activity: String::new(),
                    completed: 7,
                },
                &["Reading", "7 completed"],
            ),
            (
                Presentation::Determinate {
                    stage: "Checking".into(),
                    activity: "Lane 1".into(),
                    completed: 5,
                    total: 10,
                },
                &["Checking", "Lane 1", "5 / 10"],
            ),
            (
                Presentation::Terminal {
                    outcome: "Interrupted".into(),
                    detail: "Source closed".into(),
                },
                &["Interrupted · Source closed"],
            ),
        ];
        for (state, progress) in cases {
            let active = render(state);
            assert!(active.texts().eq(base.iter().chain(progress).copied()));
        }
    }

    fn snapshots() -> Vec<crate::generated::ApplicationSnapshot> {
        crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .map(|fact| fact.value)
            .collect()
    }

    #[test]
    fn prediction_progress_preserves_processed_count_without_a_declared_total() {
        let mut predict = snapshots()
            .into_iter()
            .find_map(|snapshot| match snapshot {
                crate::generated::ApplicationSnapshot::Predict(value) => Some(value),
                _ => None,
            })
            .unwrap();
        predict.operation.active = true;
        predict.operation.progress.sequence = 1;
        predict.operation.progress.completed = 7;
        predict.operation.progress.total = 0;
        predict.operation.progress.status = "Processed".into();
        assert!(matches!(
            compute_presentation(Some(&predict.operation)),
            Presentation::OpenEnded { completed: 7, .. }
        ));
        predict.operation.progress.total = 10;
        assert!(matches!(
            compute_presentation(Some(&predict.operation)),
            Presentation::Determinate {
                completed: 7,
                total: 10,
                ..
            }
        ));
    }

    #[test]
    fn typed_compute_completion_remains_visible_and_failure_moves_to_status() {
        let mut validation = snapshots()
            .into_iter()
            .find_map(|snapshot| match snapshot {
                crate::generated::ApplicationSnapshot::Validation(value) => Some(value),
                _ => None,
            })
            .unwrap();
        validation.operation.active = false;
        validation.operation.terminal.outcome =
            crate::generated::ComputeOperationOutcome::Succeeded;
        validation.operation.terminal.output = "metrics.json".into();
        assert!(matches!(
            compute_presentation(Some(&validation.operation)),
            Presentation::Terminal { ref outcome, ref detail }
                if outcome == "Succeeded" && detail == "metrics.json"
        ));
        validation.operation.terminal.outcome = crate::generated::ComputeOperationOutcome::Failed;
        validation.operation.terminal.detail = "device unavailable".into();
        assert!(matches!(
            compute_presentation(Some(&validation.operation)),
            Presentation::Hidden
        ));
    }

    #[test]
    fn model_progress_covers_initial_known_unknown_and_terminal_states() {
        let mut model = snapshots()
            .into_iter()
            .find_map(|snapshot| match snapshot {
                crate::generated::ApplicationSnapshot::Model(value) => Some(value),
                _ => None,
            })
            .unwrap();
        model.generation = 1;
        model.active = true;
        model.progress = crate::generated::ModelProgress {
            stage: crate::generated::ModelProgressStage::Idle,
            activity: String::new(),
            completed: 0,
            total: 0,
            totalknown: false,
        };
        assert_eq!(model_presentation(Some(&model)), Presentation::Active);

        model.progress = crate::generated::ModelProgress {
            stage: crate::generated::ModelProgressStage::Downloading,
            activity: "Downloading model weights".into(),
            completed: 9000,
            total: 8192,
            totalknown: true,
        };
        assert_eq!(
            model_presentation(Some(&model)),
            Presentation::Determinate {
                stage: "Downloading".into(),
                activity: "Downloading model weights".into(),
                completed: 8192,
                total: 8192,
            }
        );

        model.progress.total = 0;
        model.progress.totalknown = false;
        model.progress.completed = 4096;
        assert_eq!(
            model_presentation(Some(&model)),
            Presentation::OpenEnded {
                stage: "Downloading".into(),
                activity: "Downloading model weights".into(),
                completed: 4096,
            }
        );

        model.active = false;
        for (outcome, expected) in [
            (
                crate::generated::ModelSelectionOutcome::Accepted,
                "Accepted",
            ),
            (
                crate::generated::ModelSelectionOutcome::Cancelled,
                "Cancelled",
            ),
        ] {
            model.terminal.outcome = outcome;
            assert!(matches!(
                model_presentation(Some(&model)),
                Presentation::Terminal { outcome, .. } if outcome == expected
            ));
        }
        model.terminal.outcome = crate::generated::ModelSelectionOutcome::Rejected;
        assert_eq!(model_presentation(Some(&model)), Presentation::Hidden);
        model.active = true;
        model.terminal.outcome = crate::generated::ModelSelectionOutcome::CancellationRequested;
        assert!(matches!(
            model_presentation(Some(&model)),
            Presentation::Terminal { ref outcome, .. }
                if outcome == "CancellationRequested"
        ));
    }
}
