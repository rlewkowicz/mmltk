use crate::fluent_theme::Element;
use crate::generated::FeatureId;
use crate::presentation_surface::Surface;
use crate::view::{annotation, explore, export, live, navigation, predict, train, validate};
use crate::view_model::ApplicationModel;

#[derive(Debug, Clone)]
pub enum Message {
    Navigation(FeatureId),
    Train(train::Message),
    Validate(validate::Message),
    Predict(predict::Message),
    Live(live::Message),
    Export(export::Message),
    Explore(explore::Message),
    Annotation(annotation::Message),
}

pub struct Router {
    pub(super) locals: crate::studio::local::Scope,
    active: FeatureId,
    pub(crate) train: train::Component,
    pub(crate) validate: validate::Component,
    pub(crate) predict: predict::Component,
    live: live::Component,
    pub(crate) export: export::Component,
    explore: explore::Component,
    annotation: annotation::Component,
}

impl Default for Router {
    fn default() -> Self {
        Self {
            active: FeatureId::Train,
            locals: Default::default(),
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
    pub const fn active(&self) -> FeatureId {
        self.active
    }

    pub fn select(&mut self, feature: FeatureId) {
        if self.active != feature
            && let Some(card) = self.model_selector_mut(self.active)
        {
            card.site.unmount();
        }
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

    pub(crate) fn review_editor(&mut self) -> &mut annotation::Component {
        &mut self.annotation
    }
    pub(crate) fn explore(&self) -> &explore::Component {
        &self.explore
    }
    pub(crate) fn explore_editor(&mut self) -> &mut explore::Component {
        &mut self.explore
    }
    pub(crate) fn model_selector_mut(
        &mut self,
        workflow: FeatureId,
    ) -> Option<&mut crate::view::workflow::model_card::Component> {
        match workflow {
            FeatureId::Train => Some(&mut self.train.model_card),
            FeatureId::Validate => Some(&mut self.validate.model_card),
            FeatureId::Predict => Some(&mut self.predict.model_card),
            FeatureId::Export => Some(&mut self.export.model_card),
            FeatureId::Live if self.active == workflow => Some(&mut self.live.model_card),
            FeatureId::Live | FeatureId::Explore | FeatureId::Annotate => None,
        }
    }
    pub(crate) fn live(&self) -> &live::Component {
        &self.live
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
        self.locals = Default::default();
        self.live.disconnect_policy();
        self.annotation.assist_disconnected();
        self.live.discard_crop();
        self.train.reset(true);
        self.validate = validate::Component::default();
        self.predict = predict::Component::default();
        self.export = export::Component::default();
        self.bootstrap_components(model);
    }

    pub fn navigation(
        &self,
        typography: crate::view_model::Typography,
        available: f32,
    ) -> Element<'static, Message> {
        navigation::view(self.active, typography, available).map(Message::Navigation)
    }

    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::Component,
        surface: Option<Surface>,
        width: f32,
        body_height: f32,
    ) -> Element<'a, crate::message::Message> {
        crate::studio::app::view(
            self.active,
            body_height,
            Outlet {
                router: self,
                model,
                settings: settings.state(),
                surface,
                width,
                body_height,
            },
        )
    }
}

/// The selected route supplies its own feature at the named insertion point.
/// A different slot's parameter type makes that call fail in the site source map.
pub(crate) struct Slot<const FEATURE: usize>;

pub(crate) struct Outlet<'a> {
    router: &'a Router,
    model: &'a ApplicationModel,
    settings: &'a crate::view::settings::SettingsModel,
    surface: Option<Surface>,
    width: f32,
    body_height: f32,
}

type Body<'a> = Element<'a, crate::message::Message>;

impl<'a> Outlet<'a> {
    pub(crate) fn slot_train(self, _: Slot<{ FeatureId::Train as usize }>) -> Body<'a> {
        self.router
            .train
            .view(self.model, self.settings, self.width, self.body_height)
    }

    pub(crate) fn slot_validate(self, _: Slot<{ FeatureId::Validate as usize }>) -> Body<'a> {
        self.router.validate.view(
            self.model,
            self.settings,
            self.surface,
            self.width,
            self.body_height,
        )
    }

    pub(crate) fn slot_predict(self, _: Slot<{ FeatureId::Predict as usize }>) -> Body<'a> {
        self.router
            .predict
            .view(self.model, self.settings, self.surface, self.width)
    }

    pub(crate) fn slot_export(self, _: Slot<{ FeatureId::Export as usize }>) -> Body<'a> {
        self.router
            .export
            .view(self.model, self.settings, self.surface, self.width)
    }

    pub(crate) fn slot_live(self, _: Slot<{ FeatureId::Live as usize }>) -> Body<'a> {
        self.router
            .live
            .view(self.model, self.settings, self.surface, self.width)
    }

    pub(crate) fn slot_annotate(self, _: Slot<{ FeatureId::Annotate as usize }>) -> Body<'a> {
        self.router
            .annotation
            .view(self.model, self.settings, self.surface, self.width)
            .map(Message::Annotation)
            .map(crate::message::Message::Workspace)
    }

    pub(crate) fn slot_explore(self, _: Slot<{ FeatureId::Explore as usize }>) -> Body<'a> {
        self.router
            .explore
            .view(self.model, self.settings, self.surface, self.width)
            .map(Message::Explore)
            .map(crate::message::Message::Workspace)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn persistent_router_accepts_every_generated_feature() {
        let mut router = Router::default();
        let model = ApplicationModel::default();
        for feature in crate::generated::FEATURE_ID_VALUES {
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
