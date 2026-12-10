use super::{Message, Outcome};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::shared::{
    card,
    controls::{action_cell, grid},
    identified,
};
use crate::view_model::ApplicationModel;
use iced::widget::{column, container, pick_list, text, text_input};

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
        let load = available && !model.primary_action_active(FeatureId::Live) && selected.is_some();
        identified(
            "live.card.profiles",
            card(
                "Live profiles",
                "",
                column![
                    container(
                        pick_list(selected, names, |profile| profile.name.clone())
                            .on_select(|profile| Message::Profile(Action::Select(profile.name)))
                            .placeholder("Choose a profile")
                            .width(iced::Fill)
                    )
                    .id("live.profile.select"),
                    text_input("Profile name", &self.name)
                        .id("live.profile.name")
                        .on_input(|name| Message::Profile(Action::Name(name))),
                    grid(94.0, 2)
                        .push(
                            action_cell(
                                if overwrite {
                                    "Update profile"
                                } else {
                                    "Save profile"
                                },
                                save.then_some(Message::Profile(Action::Save))
                            )
                            .id("live.profile.save")
                        )
                        .push(
                            action_cell(
                                "Load profile",
                                load.then_some(Message::Profile(Action::Load))
                            )
                            .id("live.profile.load")
                        ),
                    (!available || model.primary_action_active(FeatureId::Live)).then(|| text(
                        "Apply crop and assist edits before saving. Stop Live before loading."
                    )
                    .size(12)),
                ]
                .spacing(6),
            ),
        )
    }
}
