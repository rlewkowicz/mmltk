use super::{Message, Outcome};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view_model::ApplicationModel;

/// Presents the Live profile picker and its permitted operations.
pub(crate) struct LiveProfiles<'a> {
    /// Borrowed save name, including any untrimmed edits.
    pub(crate) name: &'a str,
    /// Chosen profile only while present in the settings snapshot.
    pub(crate) selected: Option<LiveProfileName>,
    /// Whether Live has an active primary action.
    pub(crate) active: bool,
    /// Whether the host currently accepts profile operations.
    pub(crate) available: bool,
    /// Whether the trimmed name matches a writable saved profile.
    pub(crate) overwrite: bool,
    /// Whether the selected load source is built in.
    pub(crate) builtin: bool,
    /// Whether a nonempty writable name and an available host permit saving.
    pub(crate) save: bool,
    /// Whether an available profile can be loaded while Live is idle.
    pub(crate) load: bool,
}

#[cfg(test)]
#[test]
fn builtin_selection_loads_the_native_profile_and_saves_an_editable_copy() {
    let mut editor = Editor::default();
    let source = LiveProfileName {
        name: "Four crops".into(),
        builtin: true,
    };
    editor.update(Action::Select(source.clone()), true);
    let Some(Outcome::Profile(load)) = editor.update(Action::Load, true) else {
        panic!("expected profile load");
    };
    assert_eq!(load.operation, LiveProfileOperation::Load);
    assert_eq!(load.profile, source);
    assert!(editor.settle(true));
    let Some(Outcome::Profile(save)) = editor.update(Action::Save, true) else {
        panic!("expected editable copy");
    };
    assert_eq!(save.profile.name, "Four crops copy");
    assert!(!save.profile.builtin);
    assert_eq!(save.operation, LiveProfileOperation::Save);
}

impl crate::studio::Page for LiveProfiles<'_> {
    /// Route profile controls to the Live feature.
    const FEATURE: FeatureId = FeatureId::Live;
}

/// Describes a local profile edit or an explicit persistence request.
#[derive(Debug, Clone)]
pub enum Action {
    /// Edit the destination name without changing the load selection.
    Name(
        /// New text retained verbatim until submission.
        String,
    ),
    /// Choose a load source and suggest an editable destination name.
    Select(
        /// Saved profile whose built-in flag determines the copy suggestion.
        LiveProfileName,
    ),
    /// Write the current configuration to a user profile.
    Save,
    /// Request the configuration of the selected profile.
    Load,
}

/// Keeps the editable save destination separate from the selected source.
#[derive(Default)]
pub(super) struct Editor {
    /// Destination text trimmed when constructing a save request.
    name: String,
    /// Load candidate retained across name edits.
    selected: Option<LiveProfileName>,
    /// Outstanding operation consumed by the next profile acknowledgement.
    pending: Option<LiveProfileOperation>,
}

impl Editor {
    /// Consume the pending operation and report whether a load succeeded.
    pub(super) fn settle(&mut self, ok: bool) -> bool {
        self.pending.take() == Some(LiveProfileOperation::Load) && ok
    }

    /// Stage edits locally and emit only available requests with a usable profile name.
    pub(super) fn update(&mut self, action: Action, available: bool) -> Option<Outcome> {
        let operation = match action {
            Action::Name(name) => {
                self.name = name;
                return None;
            }
            Action::Select(profile) => {
                self.name = if profile.builtin {
                    format!("{} copy", profile.name)
                } else {
                    profile.name.clone()
                };
                self.selected = Some(profile);
                return None;
            }
            Action::Save => LiveProfileOperation::Save,
            Action::Load => LiveProfileOperation::Load,
        };
        let profile = if operation == LiveProfileOperation::Save {
            LiveProfileName {
                name: self.name.trim().to_owned(),
                builtin: false,
            }
        } else {
            self.selected.clone()?
        };
        if !available || profile.name.is_empty() {
            return None;
        }
        if operation == LiveProfileOperation::Save {
            self.selected = Some(profile.clone());
        }
        self.pending = Some(operation);
        Some(Outcome::Profile(LiveProfileRequest { operation, profile }))
    }

    /// Render profile choices from settings, protecting built-ins and disabling loads while
    /// running.
    pub(super) fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        available: bool,
    ) -> Element<'a, Message> {
        let names = model
            .settings_snapshot
            .as_ref()
            .map_or(&[][..], |snapshot| snapshot.liveprofiles.as_slice());
        let selected = self
            .selected
            .as_ref()
            .filter(|profile| names.contains(profile));
        let target = names
            .iter()
            .find(|profile| profile.name == self.name.trim());
        let overwrite = target.is_some_and(|profile| !profile.builtin);
        let save = available && !self.name.trim().is_empty() && target.is_none_or(|p| !p.builtin);
        let active = model.primary_action_active(FeatureId::Live);
        let profiles = LiveProfiles {
            name: &self.name,
            selected: selected.cloned(),
            active,
            available,
            save,
            overwrite,
            builtin: selected.is_some_and(|p| p.builtin),
            load: available && !active && selected.is_some(),
        };
        use crate::studio::live_profiles::{self, Action as Input};
        live_profiles::view(&live_profiles::State::default(), &profiles, names).map(|input| {
            Message::Profile(match input {
                Input::ProfilesName(name) => Action::Name(name),
                Input::ProfilesSelect(choice) => Action::Select(choice),
                Input::ProfilesSave => Action::Save,
                Input::ProfilesLoad => Action::Load,
            })
        })
    }
}
