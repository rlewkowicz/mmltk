use super::{Message, Outcome};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view_model::ApplicationModel;

pub(crate) struct LiveProfiles<'a> {
    pub(crate) name: &'a str,
    pub(crate) selected: Option<LiveProfileName>,
    pub(crate) active: bool,
    pub(crate) available: bool,
    pub(crate) overwrite: bool,
    pub(crate) save: bool,
    pub(crate) load: bool,
}

impl crate::studio::Page for LiveProfiles<'_> {
    const FEATURE: FeatureId = FeatureId::Live;
}

#[derive(Debug, Clone)]
pub enum Action {
    Name(String),
    Select(String),
    Save,
    Load,
}

#[derive(Default)]
pub(super) struct Editor {
    name: String,
    selected: Option<String>,
    pending: Option<LiveProfileOperation>,
}

impl Editor {
    pub(super) fn settle(&mut self, ok: bool) -> bool {
        self.pending.take() == Some(LiveProfileOperation::Load) && ok
    }

    pub(super) fn update(&mut self, action: Action, available: bool) -> Option<Outcome> {
        let operation = match action {
            Action::Name(name) => {
                self.name = name;
                return None;
            }
            Action::Select(name) => {
                self.name = name.clone();
                self.selected = Some(name);
                return None;
            }
            Action::Save => LiveProfileOperation::Save,
            Action::Load => LiveProfileOperation::Load,
        };
        let name = if operation == LiveProfileOperation::Save {
            self.name.trim().to_owned()
        } else {
            self.selected.clone()?
        };
        if available && operation == LiveProfileOperation::Save && !name.is_empty() {
            self.selected = Some(name.clone());
        }
        if !available || name.is_empty() {
            return None;
        }
        self.pending = Some(operation);
        Some(Outcome::Profile(LiveProfileRequest {
            operation,
            profile: LiveProfileName { name },
        }))
    }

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
            .and_then(|name| names.iter().find(|profile| &profile.name == name));
        let overwrite = names.iter().any(|profile| profile.name == self.name.trim());
        let save = available && !self.name.trim().is_empty();
        let active = model.primary_action_active(FeatureId::Live);
        let profiles = LiveProfiles {
            name: &self.name,
            selected: selected.cloned(),
            active,
            available,
            save,
            overwrite,
            load: available && !active && selected.is_some(),
        };
        use crate::studio::live_profiles::{self, Action as Input};
        live_profiles::view(&live_profiles::State::default(), &profiles, names).map(|input| {
            Message::Profile(match input {
                Input::ProfilesName(name) => Action::Name(name),
                Input::ProfilesSelect(choice) => Action::Select(choice.name),
                Input::ProfilesSave => Action::Save,
                Input::ProfilesLoad => Action::Load,
            })
        })
    }
}
