use crate::fluent_theme::{self, Element};
use crate::generated::{
    FileDialogAction as Action, FileDialogBrowse, FileDialogMode, FileDialogPage,
    FileDialogSnapshot,
};
use crate::view::shared::{controls, status_text};
use crate::view_model::ApplicationModel;
use iced::widget::{button, column, container, row, scrollable, space, text, text_input};
use iced::{Center, Fill, Length};
use std::collections::VecDeque;
use std::path::Path;

pub const STABLE_ID: &str = "dialog.file.active";
pub const STOP_STABLE_ID: &str = "dialog.file.stop";
pub const LIST_ID: &str = "dialog.file.entries";

#[derive(Debug, Clone)]
pub enum Message {
    StopRequested,
    Location(String),
    Filename(String),
    FolderName(String),
    NewFolder,
    Pick {
        generation: u64,
        revision: u64,
        name: String,
    },
    Activate(iced::widget::Id),
    Request(FileDialogBrowse),
    Back(FileDialogBrowse),
    Step {
        focused: iced::widget::Id,
        down: bool,
    },
}

#[derive(Default)]
pub struct Component {
    generation: Option<u64>,
    directory: String,
    revision: Option<u64>,
    submitted_location: Option<String>,
    history: VecDeque<String>,
    going_back: bool,
    location: Option<String>,
    filename: String,
    submitted: Option<String>,
    folder_name: Option<String>,
}

pub fn entry_id(generation: u64, location: &str, name: &str) -> String {
    format!(
        "dialog.file.entry.{generation}.{}",
        Path::new(location).join(name).display()
    )
}

impl Component {
    pub fn observe(&mut self, snapshot: Option<&FileDialogSnapshot>) {
        let Some(snapshot) = snapshot.filter(|s| s.active) else {
            *self = Self::default();
            return;
        };
        if self.generation != Some(snapshot.generation) {
            *self = Self {
                generation: Some(snapshot.generation),
                ..Default::default()
            };
        }
        let Some(page) = snapshot
            .page
            .as_ref()
            .filter(|page| !page.loading && !page.location.is_empty())
        else {
            return;
        };
        if self.revision == Some(snapshot.revision) {
            return;
        }
        self.revision = Some(snapshot.revision);
        if self.directory != page.location {
            if self.going_back && self.history.back() == Some(&page.location) {
                self.history.pop_back();
            } else if !self.directory.is_empty() {
                if self.history.len() == 64 {
                    self.history.pop_front();
                }
                self.history.push_back(std::mem::take(&mut self.directory));
            }
            self.directory.clone_from(&page.location);
            if self.location == self.submitted_location {
                self.location = None;
            }
            self.filename.clear();
            self.folder_name = None;
        }
        self.submitted_location = None;
        self.going_back = false;
    }

    pub fn update(
        &mut self,
        message: Message,
        snapshot: &FileDialogSnapshot,
    ) -> Option<FileDialogBrowse> {
        match message {
            Message::Location(value) => self.location = Some(value),
            Message::Filename(value) => self.filename = value,
            Message::Pick {
                generation,
                revision,
                name,
            } => {
                if generation == snapshot.generation && revision == snapshot.revision {
                    self.filename = name;
                }
            }
            Message::Activate(id) => {
                let page = snapshot.page.as_ref()?;
                let entry = page.entries.iter().find(|e| {
                    iced::widget::Id::from(entry_id(snapshot.generation, &page.location, &e.name))
                        == id
                })?;
                self.filename.clone_from(&entry.name);
                let action = if entry.directory {
                    Action::Navigate
                } else {
                    Action::Select
                };
                self.submitted = Some(entry.name.clone());
                return Some(FileDialogBrowse {
                    generation: snapshot.generation,
                    revision: snapshot.revision,
                    action,
                    path: entry.name.clone(),
                });
            }
            Message::FolderName(value) => self.folder_name = Some(value),
            Message::NewFolder => self.folder_name = self.folder_name.is_none().then(String::new),
            Message::Request(request) | Message::Back(request)
                if request.generation != snapshot.generation
                    || request.revision != snapshot.revision => {}
            Message::Request(request) => {
                self.submitted_location.clone_from(&self.location);
                self.submitted = (request.action == Action::Select).then(|| request.path.clone());
                return Some(request);
            }
            Message::Back(request) => {
                self.submitted_location.clone_from(&self.location);
                self.going_back = true;
                return Some(request);
            }
            Message::StopRequested | Message::Step { .. } => {}
        }
        None
    }

    pub fn step(
        &mut self,
        snapshot: &FileDialogSnapshot,
        focused: &iced::widget::Id,
        down: bool,
    ) -> Option<iced::widget::Id> {
        let page = snapshot.page.as_ref()?;
        let index = page.entries.iter().position(|entry| {
            iced::widget::Id::from(entry_id(snapshot.generation, &page.location, &entry.name))
                == *focused
        })?;
        let index = if down {
            index.saturating_add(1).min(page.entries.len() - 1)
        } else {
            index.saturating_sub(1)
        };
        let name = &page.entries[index].name;
        self.filename.clone_from(name);
        Some(entry_id(snapshot.generation, &page.location, name).into())
    }

    pub fn view<'a>(&'a self, model: &'a ApplicationModel) -> Option<Element<'a, Message>> {
        let context = model.dialog_context()?;
        let active = model
            .file_dialog
            .as_ref()
            .filter(|s| s.active && s.target == context.target);
        let Some((snapshot, page)) = active.and_then(|s| Some((s, s.page.as_ref()?))) else {
            return Some(crate::view::shared::modal(
                STABLE_ID,
                460.0,
                column![text(context.title).size(23), text("Opening…")].spacing(8),
            ));
        };
        let cancel = |id, label| {
            action(
                id,
                label,
                model
                    .dialog_stop_available()
                    .then_some(Message::StopRequested),
            )
        };
        let ready = model.dialog_browse_available();
        let request = |kind, path: String| FileDialogBrowse {
            generation: snapshot.generation,
            revision: snapshot.revision,
            action: kind,
            path,
        };
        let send =
            |kind, path: &str| ready.then(|| Message::Request(request(kind, path.to_owned())));
        let navigate = |path: &str| send(Action::Navigate, path);
        let current = Path::new(&page.location);
        let draft = self.location.as_deref().unwrap_or(&page.location);
        let go = navigate(draft).filter(|_| !draft.is_empty());
        let parent = current.parent().filter(|_| page.location != page.root);
        let mut body = column![
            row![
                text(&page.title).size(23).width(Fill),
                cancel("dialog.file.close", "Close")
            ]
            .align_y(Center),
            row![
                action(
                    "dialog.file.back",
                    "Back",
                    self.history
                        .back()
                        .filter(|_| ready)
                        .map(|p| Message::Back(request(Action::Navigate, p.clone())))
                ),
                action(
                    "dialog.file.parent",
                    "Up",
                    parent.and_then(|p| navigate(p.to_str()?))
                ),
                text_input("Location", draft)
                    .id("dialog.file.location")
                    .on_input_maybe(model.dialog_stop_available().then_some(Message::Location))
                    .on_submit_maybe(go.clone()),
                action("dialog.file.go", "Go", go),
                action("dialog.file.refresh", "Refresh", send(Action::Refresh, "")),
            ]
            .align_y(Center)
            .spacing(5),
        ]
        .spacing(8);
        if page.location != page.root
            && let Some(parent) = parent
        {
            let mut crumbs =
                row![action("dialog.file.root", "Root", navigate(&page.root))].spacing(4);
            if parent != Path::new(&page.root)
                && let Some(name) = parent.file_name().and_then(|s| s.to_str())
            {
                crumbs = crumbs.push(action(
                    "dialog.file.ancestor",
                    name,
                    navigate(parent.to_str().unwrap_or(&page.root)),
                ));
            }
            if let Some(name) = current.file_name().and_then(|s| s.to_str()) {
                crumbs = crumbs.push(status_text(name));
            }
            body = body.push(crumbs.align_y(Center));
        }
        let mut list = column![].spacing(1);
        for entry in &page.entries {
            let selected = self.filename == entry.name;
            let intent = if entry.directory {
                navigate(&entry.name)
            } else {
                ready.then(|| Message::Pick {
                    generation: snapshot.generation,
                    revision: snapshot.revision,
                    name: entry.name.clone(),
                })
            };
            list = list.push(controls::selected_cell(
                entry_id(snapshot.generation, &page.location, &entry.name),
                row![
                    text(&entry.name).single_line().width(Fill),
                    text(if entry.directory { "Folder" } else { "File" }).size(12)
                ]
                .spacing(8),
                selected,
                intent,
            ));
        }
        if page.entries.is_empty() {
            list = list.push(text(if page.loading {
                "Loading…"
            } else {
                "No matching items"
            }));
        }
        body = body.push(scrollable(list).id(LIST_ID).height(Fill)).push(
            row![
                action(
                    "dialog.file.previous",
                    "Previous",
                    send(Action::Previous, "").filter(|_| page.previous)
                ),
                action(
                    "dialog.file.next",
                    "Next",
                    send(Action::Next, "").filter(|_| page.next)
                ),
                space::horizontal(),
                action(
                    "dialog.file.hidden",
                    if page.showhidden {
                        "Hide hidden"
                    } else {
                        "Show hidden"
                    },
                    send(Action::ToggleHidden, "")
                ),
                action(
                    "dialog.file.new",
                    "New folder",
                    ready.then_some(Message::NewFolder)
                ),
            ]
            .spacing(5),
        );
        if let Some(name) = &self.folder_name {
            let create = send(Action::CreateFolder, name).filter(|_| !name.is_empty());
            body = body.push(
                row![
                    text_input("New folder name", name)
                        .id("dialog.file.new_name")
                        .on_input_maybe(
                            model.dialog_stop_available().then_some(Message::FolderName)
                        )
                        .on_submit_maybe(create.clone()),
                    action("dialog.file.create", "Create", create)
                ]
                .spacing(5),
            );
        }
        let choose = self.choose(page).and_then(|(kind, path)| send(kind, path));
        let label = match page.mode {
            FileDialogMode::OpenFile => "Open",
            FileDialogMode::OpenFolder => "Select folder",
            FileDialogMode::SaveFile => "Save",
        };
        let mut selection = row![
            text_input(
                if page.mode == FileDialogMode::OpenFolder {
                    "Folder or path"
                } else {
                    "Filename or path"
                },
                &self.filename
            )
            .id("dialog.file.filename")
            .on_input_maybe(model.dialog_stop_available().then_some(Message::Filename))
            .on_submit_maybe(choose.clone())
        ]
        .spacing(5);
        if page.mode != FileDialogMode::OpenFolder {
            selection = selection.push(action(
                "dialog.file.filter",
                if page.allfiles {
                    "All files"
                } else {
                    &page.filter
                },
                send(Action::ToggleFilter, ""),
            ));
        }
        body = body.push(selection);
        if !page.error.is_empty() {
            body = body.push(status_text(page.error.as_str()).style(fluent_theme::text_warning));
        }
        if !page.overwrite.is_empty() {
            body = body.push(status_text(format!("Replace {}?", page.overwrite)));
        }
        let confirm =
            !page.overwrite.is_empty() && self.submitted.as_deref() == Some(self.filename.as_str());
        body = body.push(
            row![
                space::horizontal(),
                cancel(STOP_STABLE_ID, "Cancel"),
                button(text(if confirm { "Replace" } else { label }))
                    .id("dialog.file.select")
                    .focusable()
                    .style(fluent_theme::button_primary)
                    .on_press_maybe(choose),
            ]
            .spacing(6),
        );
        Some(crate::view::shared::modal(
            STABLE_ID,
            680.0,
            container(body).height(Length::Fill.max(550.0)).clip(true),
        ))
    }

    fn choose<'a>(&'a self, page: &'a FileDialogPage) -> Option<(Action, &'a str)> {
        if self.filename.is_empty() {
            return (page.mode == FileDialogMode::OpenFolder).then_some((Action::Select, "."));
        }
        if !page.overwrite.is_empty() && self.submitted.as_deref() == Some(self.filename.as_str()) {
            return Some((Action::ConfirmOverwrite, ""));
        }
        Some((Action::Select, &self.filename))
    }
}

fn action<'a>(id: &'static str, label: &'a str, message: Option<Message>) -> Element<'a, Message> {
    button(text(label).single_line())
        .id(id)
        .focusable()
        .on_press_maybe(message)
        .style(fluent_theme::button_secondary)
        .into()
}
