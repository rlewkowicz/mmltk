//! Page-supplied activity and an optional, already admitted page message.
//! The site chooses every visible role, target and label.
use crate::fluent_theme::Element;
use crate::generated::FeatureId;
use crate::studio::{motion, run_action};
use crate::view::shared::effect;

/// Selects the primary action presentation for the page's current activity.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Activity {
    /// Offer the admitted start action.
    Idle,
    /// Present ongoing work with a stop action when allowed.
    Running,
    /// Present preparation with a stop action where supported.
    Preparing,
}

impl From<bool> for Activity {
    /// Map a simple active flag to running or idle presentation.
    fn from(active: bool) -> Self {
        if active { Self::Running } else { Self::Idle }
    }
}

/// Exposes the owning page, activity and action availability to Studio.
pub(crate) struct WorkflowAction {
    /// Feature determining the operation's role, label and target.
    pub(crate) workflow: FeatureId,
    /// Current state determining whether start or stop applies.
    pub(crate) activity: Activity,
    /// Whether the selected action has an admitted message.
    pub(crate) invoke: bool,
}

impl WorkflowAction {
    /// Offer the shared primary action on every page except Explore.
    pub(crate) const fn supports(feature: FeatureId) -> bool {
        !matches!(feature, FeatureId::Explore)
    }
}

/// Run cards use the same start and stop admission as their owning pages.
/// Export needs a persisted draft. Training can stop a local worker.
pub fn compute<'a, Message: Clone + 'a>(
    page: FeatureId,
    model: &crate::view_model::ApplicationModel,
    settings: &crate::view::settings::SettingsModel,
    start: Message,
    stop: Message,
) -> Element<'a, Message> {
    let start_enabled = (page != FeatureId::Export || !settings.has_local_edits())
        && settings
            .draft
            .as_ref()
            .is_some_and(|draft| model.compute_start_available(draft, page));
    let stop_enabled = model.compute_stop_available(page);
    view(
        page,
        model.primary_action_active(page),
        start_enabled.then_some(start),
        stop_enabled.then_some(stop),
    )
}

/// Show the permitted start or stop action, disabling active Annotation and panicking for Explore.
pub fn view<'a, Message: Clone + 'a>(
    page: FeatureId,
    activity: impl Into<Activity>,
    start: Option<Message>,
    stop: Option<Message>,
) -> Element<'a, Message> {
    assert!(
        WorkflowAction::supports(page),
        "Explore has no workflow primary action"
    );
    let activity = activity.into();
    let admitted = match activity {
        Activity::Idle => start,
        _ if page == FeatureId::Annotate => None,
        Activity::Running | Activity::Preparing => stop,
    };
    let run = WorkflowAction {
        workflow: page,
        activity,
        invoke: admitted.is_some(),
    };
    let build = || {
        motion::page(page, || {
            run_action::view(&run_action::State::default(), &run)
        })
    };
    let element = if crate::integration_control::reporting_enabled() {
        effect::inspect(crate::integration_control::primary_action_draw, build)
    } else {
        build()
    };
    element.map(move |action| match action {
        run_action::Action::RunInvoke => admitted.clone().expect("disabled actions cannot publish"),
    })
}

#[cfg(test)]
mod tests;
