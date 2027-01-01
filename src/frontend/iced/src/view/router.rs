use crate::fluent_theme::Element;
use crate::generated::FeatureId;
use crate::presentation_surface::Surface;
use crate::view::{annotation, explore, export, live, navigation, predict, train, validate};
use crate::view_model::ApplicationModel;

/// Routes workspace navigation and feature-specific interactions.
#[derive(Debug, Clone)]
pub enum Message {
    /// Request a switch to another workspace.
    Navigation(
        /// Destination feature from the route selector.
        FeatureId,
    ),
    /// Deliver an interaction to training.
    Train(
        /// Training control or metric dashboard input.
        train::Message,
    ),
    /// Deliver an interaction to validation.
    Validate(
        /// Validation setup or results interaction.
        validate::Message,
    ),
    /// Deliver an interaction to prediction.
    Predict(
        /// Prediction setup, playback or product interaction.
        predict::Message,
    ),
    /// Deliver an interaction to live capture.
    Live(
        /// Capture, editing or retention control input.
        live::Message,
    ),
    /// Deliver an interaction to model export.
    Export(
        /// Export configuration or execution request.
        export::Message,
    ),
    /// Deliver an interaction to dataset exploration.
    Explore(
        /// Dataset browsing, filtering or export input.
        explore::Message,
    ),
    /// Deliver an interaction to annotation.
    Annotation(
        /// Annotation tool or document interaction.
        annotation::Message,
    ),
}

/// Retains workspace components and selects the page supplying the Studio outlet.
pub struct Router {
    /// Studio local state shared across renders until transport reset.
    pub(super) locals: crate::studio::local::Scope,
    /// Feature occupying the application route outlet.
    active: FeatureId,
    /// Training editor and retained metrics dashboard.
    pub(crate) train: train::Component,
    /// Validation controls and sample inspection state.
    pub(crate) validate: validate::Component,
    /// Prediction controls and workspace input binding.
    pub(crate) predict: predict::Component,
    /// Live preview, model routing and capture editors.
    live: live::Component,
    /// Model export configuration and viewer state.
    pub(crate) export: export::Component,
    /// Dataset browser retained across workspace changes.
    explore: explore::Component,
    /// Document editor retained for annotation and review handoffs.
    annotation: annotation::Component,
}

impl Default for Router {
    /// Initialize all feature components with Train selected.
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
    /// Return the feature currently supplying the page.
    pub const fn active(&self) -> FeatureId {
        self.active
    }

    /// Switch features, unmounting the outgoing model selector and retiring a departing Live
    /// preview.
    pub fn select(&mut self, feature: FeatureId) {
        if self.active != feature
            && let Some(card) = self.model_selector_mut(self.active)
        {
            card.site.unmount();
        }
        if self.active == FeatureId::Live && feature != self.active {
            self.live.reset_preview();
        }
        self.active = feature;
    }

    /// Select a route and reconcile training and active workflow state with the application.
    pub fn rebase(&mut self, feature: FeatureId, model: &mut ApplicationModel) {
        self.select(feature);
        self.train.rebase(model);
        self.sync_workflows(model);
    }

    /// Borrow the annotation component for document review changes.
    pub(crate) fn review_editor(&mut self) -> &mut annotation::Component {
        &mut self.annotation
    }
    /// Inspect retained dataset browser state.
    pub(crate) fn explore(&self) -> &explore::Component {
        &self.explore
    }
    /// Borrow the dataset browser for local interaction updates.
    pub(crate) fn explore_editor(&mut self) -> &mut explore::Component {
        &mut self.explore
    }
    /// Access a workflow model selector, requiring Live to be active and excluding Explore and
    /// Annotate.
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
    /// Inspect the retained capture component.
    pub(crate) fn live(&self) -> &live::Component {
        &self.live
    }
    /// Borrow the Live component for capture edits.
    pub(crate) fn live_editor(&mut self) -> &mut live::Component {
        &mut self.live
    }
    /// Return the source selected by the Live component.
    pub(crate) fn live_source(&self) -> crate::generated::LiveSource {
        self.live.source()
    }

    /// Synchronize active Live controls and retain training metrics even while training is hidden.
    pub fn sync_workflows(&mut self, model: &mut ApplicationModel) {
        if self.active == FeatureId::Live {
            self.live.sync(model);
        }
        self.train
            .sync_metrics(model, self.active == FeatureId::Train);
    }
    /// Reconcile Explore and Annotation with authoritative application snapshots.
    pub fn install_authoritative_components(&mut self, model: &ApplicationModel) {
        self.explore.rebase(model);
        self.annotation.rebase(model);
    }

    /// Attach or detach the shared transport for workspaces accepting surface input.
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

    /// Refresh only the annotation document state from the application.
    pub fn rebase_annotation(&mut self, model: &ApplicationModel) {
        self.annotation.rebase(model);
    }

    /// Bootstrap the dataset browser and reconcile annotation state.
    pub fn bootstrap_components(&mut self, model: &ApplicationModel) {
        self.explore.bootstrap(model);
        self.annotation.rebase(model);
    }

    /// Discard connection-bound controls and previews while preserving training history for
    /// reconciliation.
    pub fn reset_transport(&mut self, model: &ApplicationModel) {
        self.locals = Default::default();
        self.live.disconnect_policy();
        self.annotation.assist_disconnected();
        self.live.reset_preview();
        self.train.reset(true);
        self.validate = validate::Component::default();
        self.predict = predict::Component::default();
        self.export = export::Component::default();
        self.bootstrap_components(model);
    }

    /// Build route controls that report navigation through workspace messages.
    pub fn navigation(
        &self,
        typography: crate::view_model::Typography,
        available: f32,
    ) -> Element<'static, Message> {
        navigation::view(self.active, typography, available).map(Message::Navigation)
    }

    /// Render the active typed Studio route at the supplied logical dimensions.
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

/// Carries borrowed render context into the selected feature's insertion point.
pub(crate) struct Outlet<'a> {
    /// Retained component owner for resolving the route.
    router: &'a Router,
    /// Application snapshot and action availability for the current render.
    model: &'a ApplicationModel,
    /// Settings editor providing draft values to each feature.
    settings: &'a crate::view::settings::SettingsModel,
    /// Optional presentation surface used by image workspaces.
    surface: Option<Surface>,
    /// Logical width supplied to the feature renderer.
    width: f32,
    /// Available logical page height used by height-sensitive views.
    body_height: f32,
}

/// Application message element borrowed for the route render lifetime.
type Body<'a> = Element<'a, crate::message::Message>;

impl<'a> Outlet<'a> {
    /// Mount training controls at the typed Train insertion point.
    pub(crate) fn slot_train(self, _: Slot<{ FeatureId::Train as usize }>) -> Body<'a> {
        self.router
            .train
            .view(self.model, self.settings, self.width)
    }

    /// Mount validation with the available surface and page height.
    pub(crate) fn slot_validate(self, _: Slot<{ FeatureId::Validate as usize }>) -> Body<'a> {
        self.router.validate.view(
            self.model,
            self.settings,
            self.surface,
            self.width,
            self.body_height,
        )
    }

    /// Mount prediction controls and their product viewer.
    pub(crate) fn slot_predict(self, _: Slot<{ FeatureId::Predict as usize }>) -> Body<'a> {
        self.router
            .predict
            .view(self.model, self.settings, self.surface, self.width)
    }

    /// Mount the export workflow with the current surface.
    pub(crate) fn slot_export(self, _: Slot<{ FeatureId::Export as usize }>) -> Body<'a> {
        self.router
            .export
            .view(self.model, self.settings, self.surface, self.width)
    }

    /// Mount capture controls and the Live display surface.
    pub(crate) fn slot_live(self, _: Slot<{ FeatureId::Live as usize }>) -> Body<'a> {
        self.router
            .live
            .view(self.model, self.settings, self.surface, self.width)
    }

    /// Render the document editor and wrap its actions as workspace annotation messages.
    pub(crate) fn slot_annotate(self, _: Slot<{ FeatureId::Annotate as usize }>) -> Body<'a> {
        self.router
            .annotation
            .view(self.model, self.settings, self.surface, self.width)
            .map(Message::Annotation)
            .map(crate::message::Message::Workspace)
    }

    /// Render dataset exploration and wrap its actions as workspace browsing messages.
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
