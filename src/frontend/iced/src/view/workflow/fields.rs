//! Borrow the matching native execution facts for the current workflow draft.

/// Presents an RGB resampling choice and optional perceptual downscaling.
pub(crate) struct ResizeOptions {
    /// Control prefix distinguishing resize options across views.
    pub(crate) frame: &'static str,
    /// Current RGB resize method in the draft.
    pub(crate) selected: crate::generated::RgbResizeMethod,
    /// Whether perceptual downscaling is selected.
    pub(crate) perceptual: bool,
    /// Whether the caller supplied a perceptual downscaling preference.
    pub(crate) allow_perceptual: bool,
    /// Whether resampling controls accept edits.
    pub(crate) editable: bool,
}

impl ResizeOptions {
    /// Offer resize method controls in Train and Predict.
    pub(crate) const fn supports(feature: crate::generated::FeatureId) -> bool {
        use crate::generated::FeatureId;
        matches!(feature, FeatureId::Train | FeatureId::Predict)
    }

    /// Bind the selected method and expose perceptual controls only when a preference was supplied.
    pub(crate) fn new(
        frame: &'static str,
        selected: crate::generated::RgbResizeMethod,
        perceptual_downscale: Option<bool>,
        editable: bool,
    ) -> Self {
        Self {
            frame,
            selected,
            perceptual: perceptual_downscale == Some(true),
            allow_perceptual: perceptual_downscale.is_some(),
            editable,
        }
    }
}

/// Require a matching operation generation and positive admitted capacity.
fn current_capacity(
    operation: &crate::generated::ComputeUiState,
    facts: &crate::generated::ExecutionFacts,
) -> bool {
    facts.operationgeneration == operation.generationfrontier && facts.admittedcapacity > 0
}

/// For a matching draft, prefer admitted capacity and fall back to a revision-matched plan during
/// training or while idle.
pub fn execution_facts<'a>(
    feature: crate::generated::FeatureId,
    training_validation: bool,
    model: &'a crate::view_model::ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
) -> Option<&'a crate::generated::ExecutionFacts> {
    use crate::generated::FeatureId;
    let accepted = model.settings_snapshot.as_ref()?;
    let draft = settings.draft.as_ref()?;
    let matching = match feature {
        FeatureId::Train => {
            draft.workflows.train.request == accepted.settingsstate.workflows.train.request
        }
        FeatureId::Validate => {
            draft.workflows.validate.request == accepted.settingsstate.workflows.validate.request
        }
        FeatureId::Predict => {
            draft.workflows.predict.request == accepted.settingsstate.workflows.predict.request
        }
        _ => false,
    };
    if !matching || (feature == FeatureId::Train && settings.training_membership_pending()) {
        return None;
    }
    let admitted = model
        .current_native_operation(feature)
        .and_then(|operation| {
            let facts = match feature {
                FeatureId::Train => {
                    let state = model.workflow.training.as_ref()?;
                    let execution = state.sources.execution.as_ref()?;
                    if training_validation {
                        &execution.validation
                    } else {
                        &execution.training
                    }
                }
                FeatureId::Validate => {
                    let state = model.workflow.validation.as_ref()?;
                    &state.execution
                }
                FeatureId::Predict => {
                    let state = model.predict_snapshot.as_ref()?;
                    &state.execution
                }
                _ => return None,
            };
            current_capacity(operation, facts).then_some(facts)
        });
    if admitted.is_some() {
        return admitted;
    }
    // Training's configured batch math is independent of worker startup and
    // physical lane admission. Never substitute a previous run's capacity.
    if feature != FeatureId::Train && model.primary_action_active(feature) {
        return None;
    }
    let facts = match feature {
        FeatureId::Train if training_validation => &accepted.trainingvalidationexecution,
        FeatureId::Train => &accepted.trainexecution,
        FeatureId::Validate => &accepted.validationexecution,
        FeatureId::Predict => &accepted.predictionexecution,
        _ => return None,
    };
    (facts.settingsrevision == accepted.revision).then_some(facts)
}

/// Return placement only for a current admitted training request with matching settings, settled
/// membership and nonempty rank counts.
pub(crate) fn admitted_training<'a>(
    model: &'a crate::view_model::ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
) -> Option<&'a crate::generated::TrainingExecutionFacts> {
    use crate::generated::FeatureId;
    let snapshot = model.settings_snapshot.as_ref()?;
    let current = model.current_native_operation(FeatureId::Train)?;
    let facts = model
        .workflow
        .training
        .as_ref()?
        .sources
        .execution
        .as_ref()?;
    (current_capacity(current, &facts.training)
        && snapshot.revision == facts.training.settingsrevision
        && !facts.rankbatches.is_empty()
        && !settings.training_membership_pending()
        && settings.draft.as_ref()?.workflows.train == snapshot.settingsstate.workflows.train)
        .then_some(facts)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wrapped_numeric_labels_share_their_row_input_baseline() {
        use crate::generated::settings_access::ValidateDraft;
        use crate::studio::validation_settings;
        use iced::advanced::widget::{Id, Operation, operation::Field};
        use iced::{Rectangle, Size};

        #[derive(Default, Debug)]
        struct Form {
            labels: Vec<(String, Rectangle)>,
            inputs: Vec<Rectangle>,
        }
        impl Operation for Form {
            fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation)) {
                visit(self);
            }
            fn text(&mut self, _: Option<&Id>, bounds: Rectangle, value: &str) {
                self.labels.push((value.into(), bounds));
            }
            fn field(&mut self, _: Option<&Id>, bounds: Rectangle, field: Field<'_>) {
                if matches!(field, Field::TextInput(_)) {
                    self.inputs.push(bounds);
                }
            }
        }

        let mut renderer = crate::test_support::widgets::renderer();
        // The real two-column form pairs a short editable field with the
        // wrapping pre-admission label above its read-only companion.
        let draft = ValidateDraft::optional(None, false, 0);
        let state = validation_settings::State::default();
        let mut ui = iced_runtime::UserInterface::build(
            validation_settings::view(&state, &draft, None),
            Size::new(270.0, 800.0),
            Default::default(),
            &mut renderer,
        );
        let mut form = Form::default();
        ui.operate(&renderer, &mut form);
        let labels = [
            "Batch size",
            "Effective batch (pre-admission)",
            "Validate lanes",
            "Display confidence (preview only)",
        ]
        .map(|label| {
            form.labels
                .iter()
                .find(|(text, _)| text == label)
                .unwrap()
                .1
        });
        assert_eq!(form.inputs.len(), labels.len(), "{form:?}");
        assert!(labels[1].height >= 2.0 * labels[0].height, "{form:?}");
        for (label, field) in labels.into_iter().zip(&form.inputs) {
            assert!(label.y + label.height < field.y, "{form:?}");
            assert!((label.x - field.x).abs() <= 1.0, "{form:?}");
        }
        for row in form.inputs.chunks_exact(2) {
            assert!(row[0].x + row[0].width < row[1].x, "{form:?}");
            let bottom = |field: Rectangle| field.y + field.height;
            assert!((bottom(row[0]) - bottom(row[1])).abs() <= 1.0, "{form:?}");
        }
        assert!(
            form.inputs[1].y + form.inputs[1].height < labels[2].y,
            "{form:?}"
        );
    }

    #[test]
    fn effective_facts_require_matching_drafts_revisions_and_admitted_generation() {
        use crate::generated::*;
        let mut model = crate::view_model::test_support::bootstrapped();
        let snapshot = model.settings_snapshot.as_mut().unwrap();
        assert_eq!(
            [
                snapshot.settingsstate.workflows.train.request.lanes,
                snapshot
                    .settingsstate
                    .workflows
                    .train
                    .request
                    .validationlanes,
                snapshot.settingsstate.workflows.validate.request.lanes,
                snapshot.settingsstate.workflows.predict.request.lanes
            ],
            [1; 4]
        );
        snapshot.trainexecution.settingsrevision = snapshot.revision;
        snapshot.trainexecution.effectivebatchpermodel = 24;
        snapshot.trainexecution.aggregateroundimages = 72;
        let mut settings = crate::view::settings::SettingsModel::default();
        settings.install(snapshot);
        assert_eq!(
            execution_facts(FeatureId::Train, false, &model, &settings)
                .unwrap()
                .effectivebatchpermodel,
            24
        );
        settings
            .draft
            .as_mut()
            .unwrap()
            .workflows
            .train
            .request
            .batchsize += 1;
        assert!(execution_facts(FeatureId::Train, false, &model, &settings).is_none());
        settings.install(model.settings_snapshot.as_ref().unwrap());
        model
            .settings_snapshot
            .as_mut()
            .unwrap()
            .trainexecution
            .settingsrevision += 1;
        assert!(execution_facts(FeatureId::Train, false, &model, &settings).is_none());
        let state = model.workflow.training.as_mut().unwrap();
        state.local.active = true;
        state.local.generationfrontier = 7;
        let mut execution = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .trainexecution
            .clone();
        execution.operationgeneration = 6;
        execution.admittedcapacity = 2;
        let mut retained = crate::view_model::test_support::saved_training_run(
            settings
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .clone(),
        )
        .run
        .unwrap()
        .execution;
        retained.training = execution.clone();
        retained.validation = execution;
        state.sources.execution = Some(retained);
        assert!(execution_facts(FeatureId::Train, false, &model, &settings).is_none());
        // CLEANUP-IGNORE: This field access changes generation; the later access independently changes admitted capacity.
        model
            .workflow
            .training
            .as_mut()
            .unwrap()
            .sources
            .execution
            .as_mut()
            .unwrap()
            .training
            .operationgeneration = 7;
        assert_eq!(
            execution_facts(FeatureId::Train, false, &model, &settings)
                .unwrap()
                .admittedcapacity,
            2
        );
        model
            .workflow
            .training
            .as_mut()
            .unwrap()
            .sources
            .execution
            .as_mut()
            .unwrap()
            .training
            .admittedcapacity = 0;
        assert!(execution_facts(FeatureId::Train, false, &model, &settings).is_none());
    }

    #[test]
    fn new_preparation_cannot_display_a_completed_operations_retained_capacity() {
        use crate::generated::*;
        for feature in [FeatureId::Train, FeatureId::Validate, FeatureId::Predict] {
            let mut model = crate::view_model::test_support::bootstrapped();
            let snapshot = model.settings_snapshot.as_mut().unwrap();
            for facts in [
                &mut snapshot.trainexecution,
                &mut snapshot.trainingvalidationexecution,
                &mut snapshot.validationexecution,
                &mut snapshot.predictionexecution,
            ] {
                facts.settingsrevision = snapshot.revision;
                facts.effectivebatchpermodel = 11;
            }
            let mut settings = crate::view::settings::SettingsModel::default();
            settings.install(snapshot);
            let retained = crate::view_model::test_support::saved_training_run(
                snapshot.settingsstate.workflows.train.request.clone(),
            )
            .run
            .unwrap()
            .execution;
            model.workflow.training.as_mut().unwrap().sources.execution = Some(retained);
            fn runtime(
                model: &mut crate::view_model::ApplicationModel,
                feature: FeatureId,
            ) -> (&mut ComputeUiState, &mut ExecutionFacts) {
                match feature {
                    FeatureId::Train => {
                        let state = model.workflow.training.as_mut().unwrap();
                        (
                            &mut state.local,
                            &mut state.sources.execution.as_mut().unwrap().training,
                        )
                    }
                    FeatureId::Validate => {
                        let state = model.workflow.validation.as_mut().unwrap();
                        (&mut state.operation, &mut state.execution)
                    }
                    FeatureId::Predict => {
                        let state = model.predict_snapshot.as_mut().unwrap();
                        (&mut state.operation, &mut state.execution)
                    }
                    _ => unreachable!(),
                }
            }
            let (operation, facts) = runtime(&mut model, feature);
            operation.active = false;
            operation.generationfrontier = 7;
            facts.operationgeneration = 7;
            facts.admittedcapacity = 3;
            facts.effectivebatchpermodel = 99;
            assert_eq!(
                execution_facts(feature, false, &model, &settings)
                    .unwrap()
                    .effectivebatchpermodel,
                11
            );
            model.workflow.pending_start = Some(crate::view_model::test_support::pending_start(
                settings.draft.as_ref().unwrap(),
                feature,
            ));
            assert_eq!(
                execution_facts(feature, false, &model, &settings)
                    .map(|facts| facts.effectivebatchpermodel),
                (feature == FeatureId::Train).then_some(11)
            );
            let (operation, _) = runtime(&mut model, feature);
            operation.active = true;
            operation.generationfrontier = 8;
            assert_eq!(
                execution_facts(feature, false, &model, &settings)
                    .map(|facts| facts.effectivebatchpermodel),
                (feature == FeatureId::Train).then_some(11)
            );
            let (_, facts) = runtime(&mut model, feature);
            facts.operationgeneration = 8;
            facts.admittedcapacity = 0;
            assert_eq!(
                execution_facts(feature, false, &model, &settings)
                    .map(|facts| facts.effectivebatchpermodel),
                (feature == FeatureId::Train).then_some(11)
            );
            runtime(&mut model, feature).1.admittedcapacity = 2;
            assert_eq!(
                execution_facts(feature, false, &model, &settings)
                    .unwrap()
                    .effectivebatchpermodel,
                99
            );
            if feature == FeatureId::Train {
                assert_eq!(
                    execution_facts(feature, true, &model, &settings)
                        .unwrap()
                        .effectivebatchpermodel,
                    11
                );
                let facts = &mut model
                    .workflow
                    .training
                    .as_mut()
                    .unwrap()
                    .sources
                    .execution
                    .as_mut()
                    .unwrap()
                    .validation;
                facts.operationgeneration = 8;
                facts.admittedcapacity = 1;
                facts.effectivebatchpermodel = 5;
                assert_eq!(
                    execution_facts(feature, true, &model, &settings)
                        .unwrap()
                        .effectivebatchpermodel,
                    5
                );
                settings.resize_training_models(2).unwrap();
                assert!(execution_facts(feature, false, &model, &settings).is_none());
                assert!(execution_facts(feature, true, &model, &settings).is_none());
            }
        }
    }
}
