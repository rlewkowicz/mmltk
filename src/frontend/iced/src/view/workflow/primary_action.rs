//! Page-supplied activity and an optional, already admitted page message.
//! The site chooses every visible role, target and label.
use crate::fluent_theme::Element;
use crate::generated::FeatureId;
use crate::studio::{motion, run_action};
use crate::view::shared::effect;

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Activity {
    Idle,
    Running,
    Preparing,
}

impl From<bool> for Activity {
    fn from(active: bool) -> Self {
        if active { Self::Running } else { Self::Idle }
    }
}

pub(crate) struct WorkflowAction {
    pub(crate) workflow: FeatureId,
    pub(crate) activity: Activity,
    pub(crate) invoke: bool,
}

impl WorkflowAction {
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
    let stop_enabled = if page == FeatureId::Train {
        model.training_stop_available()
    } else {
        model.compute_stop_available(page)
    };
    view(
        page,
        model.primary_action_active(page),
        start_enabled.then_some(start),
        stop_enabled.then_some(stop),
    )
}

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
