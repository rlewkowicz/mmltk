use crate::fluent_theme::Element;
use crate::generated::FeatureId;
use crate::presentation_surface::Surface;
use crate::view::{annotation, explore, export, live, navigation, predict, train, validate};
use crate::view_model::ApplicationModel;

#[derive(Debug, Clone)]
pub enum Message {
    Navigation(navigation::Message),
    Train(train::Message),
    Validate(validate::Message),
    Predict(predict::Message),
    Live(live::Message),
    Export(export::Message),
    Explore(explore::Message),
    Annotation(annotation::Message),
}

#[derive(Debug, Clone)]
pub enum Outcome {
    FeatureSelected(FeatureId),
    SettingsRequested,
    Train(train::Outcome),
    Validate(validate::Outcome),
    Predict(predict::Outcome),
    Live(live::Outcome),
    Export(export::Outcome),
    Explore(explore::Outcome),
    Annotation(annotation::Outcome),
}

pub struct Router {
    pub(super) ordinary_scroll: iced::widget::scrollable::ScrollPosition,
    active: FeatureId,
    train: train::Component,
    validate: validate::Component,
    predict: predict::Component,
    live: live::Component,
    export: export::Component,
    explore: explore::Component,
    annotation: annotation::Component,
}

impl Default for Router {
    fn default() -> Self {
        Self {
            active: FeatureId::Train,
            ordinary_scroll: Default::default(),
            train: train::Component::default(),
            validate: validate::Component::default(),
            predict: predict::Component::default(),
            live: live::Component::default(),
            export: export::Component::default(),
            explore: explore::Component::default(),
            annotation: annotation::Component::default(),
        }
    }
}

impl Router {
    pub fn validation_preview(
        &self,
        snapshot: Option<&crate::generated::ValidationSnapshot>,
        display: crate::generated::ValidationDisplaySettings,
    ) -> crate::generated::ValidationRunPreview {
        self.validate.capture_preview(snapshot, display)
    }
    #[cfg(test)]
    pub(crate) fn explore_state_for_test(&mut self) -> &mut explore::state::State {
        self.explore.state_for_test()
    }

    pub const fn active(&self) -> FeatureId {
        self.active
    }

    pub fn select(&mut self, feature: FeatureId) {
        if self.active == FeatureId::Live && feature != self.active {
            self.live.discard_crop();
        }
        self.active = feature;
    }

    pub fn rebase(&mut self, feature: FeatureId, model: &mut ApplicationModel) {
        self.select(feature);
        self.train.rebase(model);
        self.sync_workflows(model);
    }

    pub(crate) fn train_chart_view(
        &self,
        chart: crate::view::metrics::Chart,
    ) -> Option<crate::view::metrics::ChartView> {
        self.train.chart_view(chart)
    }
    pub(crate) fn review_editor(&mut self) -> &mut annotation::Component {
        &mut self.annotation
    }
    pub(crate) fn live(&self) -> &live::Component {
        &self.live
    }
    pub(crate) fn train(&self) -> &train::Component {
        &self.train
    }
    pub(crate) fn live_editor(&mut self) -> &mut live::Component {
        &mut self.live
    }
    pub(crate) fn live_source(&self) -> crate::generated::LiveSource {
        self.live.source()
    }

    pub fn sync_workflows(&mut self, model: &mut ApplicationModel) {
        if self.active == FeatureId::Live {
            self.live.sync(model);
        }
        self.train
            .sync_metrics(model, self.active == FeatureId::Train);
    }
    pub fn install_authoritative_components(&mut self, model: &ApplicationModel) {
        self.explore.rebase(model);
        self.annotation.rebase(model);
    }

    pub fn set_workspace_connection(
        &self,
        connection: Option<crate::transport_connection::Connection>,
    ) {
        self.annotation.set_connection(connection.clone());
        self.explore.input.set_connection(connection.clone());
        self.predict.input.set_connection(connection.clone());
        self.validate.input.set_connection(connection.clone());
        self.live.input.set_connection(connection);
    }

    pub fn rebase_annotation(&mut self, model: &ApplicationModel) {
        self.annotation.rebase(model);
    }

    pub fn bootstrap_components(&mut self, model: &ApplicationModel) {
        self.explore.bootstrap(model);
        self.annotation.rebase(model);
    }

    pub fn reset_transport(&mut self, model: &ApplicationModel) {
        self.active = FeatureId::Train;
        self.live.disconnect_policy();
        self.annotation.assist_disconnected();
        self.live.discard_crop();
        self.train.reset(true);
        self.validate = validate::Component::default();
        self.predict = predict::Component::default();
        self.export = export::Component::default();
        self.bootstrap_components(model);
    }

    pub fn explore_record_submission(&mut self, request: crate::generated::ExploreFilterUpdate) {
        self.explore.record_submission(request);
    }

    pub fn explore_record_admission(&mut self, revision: u64) {
        self.explore.record_admission(revision);
    }

    pub fn explore_abandon_submission(&mut self) {
        self.explore.abandon_submission();
    }

    pub fn explore_submit_detail(&mut self, original: bool) {
        self.explore.submit_detail(original);
    }

    pub fn explore_settle_detail(&mut self, accepted: bool) {
        self.explore.settle_detail(accepted);
    }

    pub fn explore_request_viewport(
        &mut self,
        snapshot: Option<&crate::generated::ExploreSnapshot>,
        request: crate::generated::ExploreViewportUpdate,
    ) {
        self.explore.request_viewport(snapshot, request);
    }

    pub fn explore_dispatchable_viewport(&self) -> Option<crate::generated::ExploreViewportUpdate> {
        self.explore.dispatchable_viewport()
    }

    pub fn explore_viewport_queued(&mut self, request: crate::generated::ExploreViewportUpdate) {
        self.explore.viewport_queued(request);
    }

    pub fn explore_arm_writable_wait(&mut self) -> bool {
        self.explore.arm_viewport_writable_wait()
    }

    pub fn explore_viewport_writable(&mut self) {
        self.explore.viewport_writable();
    }

    pub fn explore_clear_viewport_admission(&mut self) {
        self.explore.clear_viewport_admission();
    }

    pub fn explore_measured_viewport(
        &self,
        columns: u32,
        first_row: u32,
        matching_count: u32,
    ) -> Option<crate::generated::ExploreViewport> {
        self.explore
            .measured_viewport(columns, first_row, matching_count)
    }

    pub(crate) fn explore_gallery_size(&self) -> Option<iced::Size> {
        self.explore.gallery_size()
    }

    #[cfg(test)]
    pub fn explore_measure_gallery(
        &mut self,
        width: f32,
        height: f32,
        maximum_extent: crate::generated::VisualExtent,
        columns: u32,
    ) -> bool {
        self.explore
            .measure_gallery(width, height, maximum_extent, columns)
    }

    pub fn explore_measured_layout_request(
        &self,
        snapshot: Option<&crate::generated::ExploreSnapshot>,
        columns: u32,
        matching_count: u32,
    ) -> Option<crate::generated::ExploreViewportUpdate> {
        self.explore
            .measured_layout_request(snapshot, columns, matching_count)
    }

    pub fn update(
        &mut self,
        model: &mut ApplicationModel,
        settings: &mut crate::view::settings::Component,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        settings.state_mut().execution_edit_locked =
            [FeatureId::Train, FeatureId::Validate, FeatureId::Predict]
                .map(|feature| model.primary_action_active(feature));
        let outcome = match message {
            Message::Navigation(message) => match navigation::update(message) {
                navigation::Outcome::PageSelected(feature) => Outcome::FeatureSelected(feature),
                navigation::Outcome::SettingsRequested => Outcome::SettingsRequested,
            },
            Message::Train(message) => {
                let Some(outcome) =
                    self.train
                        .update(settings.state_mut(), model.file_dialog.as_ref(), message)?
                else {
                    return Ok(None);
                };
                Outcome::Train(outcome)
            }
            Message::Validate(message) => {
                let Some(outcome) = self.validate.update(
                    settings.state_mut(),
                    model.file_dialog.as_ref(),
                    message,
                )?
                else {
                    return Ok(None);
                };
                Outcome::Validate(outcome)
            }
            Message::Predict(message) => {
                let Some(outcome) = self.predict.update(
                    settings.state_mut(),
                    model.file_dialog.as_ref(),
                    message,
                )?
                else {
                    return Ok(None);
                };
                Outcome::Predict(outcome)
            }
            Message::Live(message) => {
                if self.active != FeatureId::Live {
                    return Ok(None);
                }
                let Some(outcome) = self.live.update(model, settings.state_mut(), message)? else {
                    return Ok(None);
                };
                Outcome::Live(outcome)
            }
            Message::Export(message) => {
                let Some(outcome) = self.export.update(
                    settings.state_mut(),
                    model.file_dialog.as_ref(),
                    message,
                )?
                else {
                    return Ok(None);
                };
                Outcome::Export(outcome)
            }
            Message::Explore(message) => {
                let Some(outcome) = self.explore.update(model, settings.state_mut(), message)?
                else {
                    return Ok(None);
                };
                Outcome::Explore(outcome)
            }
            Message::Annotation(message) => {
                let Some(outcome) = self
                    .annotation
                    .update(model, settings.state_mut(), message)?
                else {
                    return Ok(None);
                };
                Outcome::Annotation(outcome)
            }
        };
        Ok(Some(outcome))
    }

    pub fn navigation(
        &self,
        typography: crate::view_model::Typography,
    ) -> Element<'static, Message> {
        navigation::view(self.active, typography).map(Message::Navigation)
    }

    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::Component,
        surface: Option<Surface>,
        width: f32,
        body_height: f32,
    ) -> Element<'a, Message> {
        match self.active {
            FeatureId::Train => self
                .train
                .view(model, settings.state(), width, body_height)
                .map(Message::Train),
            FeatureId::Validate => self
                .validate
                .view(model, settings.state(), surface, width)
                .map(Message::Validate),
            FeatureId::Predict => self
                .predict
                .view(model, settings.state(), surface, width)
                .map(Message::Predict),
            FeatureId::Live => iced::widget::container(
                self.live
                    .view(model, settings.state(), surface, width)
                    .map(Message::Live),
            )
            .height(body_height)
            .width(iced::Fill)
            .into(),
            FeatureId::Export => self
                .export
                .view(model, settings.state(), surface, width)
                .map(Message::Export),
            FeatureId::Explore => self
                .explore
                .view(model, settings.state(), surface, width)
                .map(Message::Explore),
            FeatureId::Annotate => iced::widget::container(
                self.annotation
                    .view(model, settings.state(), surface, width)
                    .map(Message::Annotation),
            )
            .height(body_height)
            .width(iced::Fill)
            .into(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn routed_model_selections_share_component_admission_and_reset() {
        use crate::view::workflow::model_card;
        use crate::view_model::test_support::{
            bootstrapped, inadmissible_model_dialogs, selected_model_dialog,
        };
        let route = |workflow, message| match workflow {
            FeatureId::Train => Message::Train(train::Message::Model(message)),
            FeatureId::Validate => Message::Validate(validate::Message::Model(message)),
            FeatureId::Predict => Message::Predict(predict::Message::Model(message)),
            FeatureId::Export => Message::Export(export::Message::Model(message)),
            _ => unreachable!(),
        };
        for workflow in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
        ] {
            for row in crate::generated::MODEL_SELECTION_COMPATIBILITY_CATALOG
                .iter()
                .filter(|row| row.workflow == workflow && row.customallowed)
            {
                let mut router = Router::default();
                let mut model = bootstrapped();
                let mut settings = crate::view::settings::Component::default();
                settings.install(model.settings_snapshot.as_ref().unwrap());
                let path = format!(
                    "/tmp/model{}",
                    row.dialogpattern
                        .split_whitespace()
                        .next()
                        .unwrap()
                        .trim_start_matches('*')
                );
                // The combined chooser opens on the current input, independently of the selected extension.
                let dialog = selected_model_dialog(settings.draft().unwrap(), workflow, &path, 7);
                let select = || {
                    route(
                        workflow,
                        model_card::Message::ArtifactSelected {
                            path: path.clone(),
                            generation: 7,
                        },
                    )
                };
                let before = settings.draft().cloned();
                let queued = settings.state().clone().take_request([true; 3]);
                for (case, invalid) in inadmissible_model_dialogs(&dialog) {
                    model.file_dialog = invalid;
                    assert!(
                        router.update(&mut model, &mut settings, select()).is_err(),
                        "{workflow:?}: {case}"
                    );
                    assert_eq!(settings.draft(), before.as_ref(), "{case}");
                    assert_eq!(
                        settings.state().clone().take_request([true; 3]),
                        queued,
                        "{case}"
                    );
                }
                model.file_dialog = Some(dialog.clone());
                let outcome = router.update(&mut model, &mut settings, select()).unwrap();
                assert!(matches!(
                    outcome,
                    Some(Outcome::Train(train::Outcome::Model(
                        model_card::Outcome::ArtifactSelected(_)
                    ))) | Some(Outcome::Validate(validate::Outcome::Model(
                        model_card::Outcome::ArtifactSelected(_)
                    ))) | Some(Outcome::Predict(predict::Outcome::Model(
                        model_card::Outcome::ArtifactSelected(_)
                    ))) | Some(Outcome::Export(export::Outcome::Model(
                        model_card::Outcome::ArtifactSelected(_)
                    )))
                ));
                let projection = crate::view_model::model_settings_projection(
                    settings.draft().unwrap(),
                    workflow,
                )
                .unwrap();
                assert_eq!(projection.selection.key.input, row.input);
                assert_eq!(projection.selection.artifact, path);
                let selected = settings.draft().cloned();
                let edits = settings.state().clone().take_request([true; 3]);
                router.rebase(workflow, &mut model);
                router.select(FeatureId::Explore);
                router.select(workflow);
                assert!(router.update(&mut model, &mut settings, select()).is_err());
                assert_eq!(settings.draft(), selected.as_ref());
                assert_eq!(settings.state().clone().take_request([true; 3]), edits);
                for generation in [8, 1] {
                    if generation == 1 {
                        // A new transport resets the component's generation frontier.
                        router.reset_transport(&model);
                    }
                    model.file_dialog = Some(selected_model_dialog(
                        settings.draft().unwrap(),
                        workflow,
                        &path,
                        generation,
                    ));
                    assert!(
                        router
                            .update(
                                &mut model,
                                &mut settings,
                                route(
                                    workflow,
                                    model_card::Message::ArtifactSelected {
                                        path: path.clone(),
                                        generation,
                                    }
                                ),
                            )
                            .is_ok()
                    );
                }
            }
        }
    }

    #[test]
    fn persistent_router_accepts_every_generated_feature() {
        let mut router = Router::default();
        let mut model = ApplicationModel::default();
        let mut settings = crate::view::settings::Component::default();
        for feature in crate::generated::FEATURE_ID_VALUES {
            let previous = router.active();
            let outcome = router
                .update(
                    &mut model,
                    &mut settings,
                    Message::Navigation(navigation::Message::PageSelected(*feature)),
                )
                .unwrap();
            assert!(
                matches!(outcome, Some(Outcome::FeatureSelected(selected)) if selected == *feature)
            );
            assert_eq!(router.active(), previous);
            router.select(*feature);
            assert_eq!(router.active(), *feature);
            drop(router.view(
                &model,
                &crate::view::settings::Component::default(),
                None,
                1280.0,
                720.0,
            ));
        }
    }
}
