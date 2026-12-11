use crate::fluent_theme::{self, Element};
use crate::generated::{
    FileDialogAction as Action, FileDialogBrowse, FileDialogMode, FileDialogPage,
    FileDialogSnapshot, FileDialogStop,
};
use crate::view::shared::controls::button;
use crate::view::shared::{controls, status_text};
use crate::view_model::ApplicationModel;
use iced::advanced::widget::operation::{self, Operation};
use iced::widget::{column, container, row, scrollable, space, text, text_input};
use iced::{Center, Fill, Length, Rectangle, Task, Vector, keyboard::key::Named, widget::Id};
use std::collections::VecDeque;
use std::path::Path;

pub const STABLE_ID: &str = "dialog.file.active";
pub const STOP_STABLE_ID: &str = "dialog.file.stop";
pub const LIST_ID: &str = "dialog.file.entries";

#[derive(Debug, Clone)]
pub struct Message {
    generation: u64,
    revision: u64,
    input: Input,
}

#[derive(Debug, Clone)]
enum Input {
    Cancel,
    Location(String),
    Filename(String),
    FolderName(String),
    NewFolder,
    Pick {
        name: String,
        focus: Option<RowFocus>,
    },
    ActivateFile(String),
    Request(Action, String),
    Back(String),
}

impl Message {
    fn new(snapshot: &FileDialogSnapshot, input: Input) -> Self {
        Self {
            generation: snapshot.generation,
            revision: snapshot.revision,
            input,
        }
    }

    pub(crate) fn cancel(model: &ApplicationModel) -> Option<Self> {
        model
            .file_dialog
            .as_ref()
            .filter(|_| model.dialog_stop_available())
            .map(|snapshot| Self::new(snapshot, Input::Cancel))
    }
}

pub(crate) enum Outcome {
    Browse {
        request: FileDialogBrowse,
        back: bool,
    },
    Focus(RowFocus),
    Stop(FileDialogStop),
}

fn page_scope(snapshot: &FileDialogSnapshot) -> Id {
    format!(
        "dialog.file.page.{}.{}",
        snapshot.generation, snapshot.revision
    )
    .into()
}

#[derive(Debug, Clone)]
pub(crate) struct RowFocus {
    scope: Id,
    from: Id,
    to: Id,
}

impl RowFocus {
    pub(crate) fn apply<T>(self) -> Task<T> {
        // The runtime rebuilds the shell after reducing the whole event batch.
        // Recheck custody there, before moving either focus or scroll.
        let Self { scope, from, to } = self;
        let destination = operation::map(operation::focusable::find_focused(), move |current| {
            (current == from).then(|| to.clone())
        });
        let move_row = operation::then(destination, |row| MoveRow {
            row,
            viewport: None,
            offset: 0.0,
        });
        iced_runtime::task::effect(iced_runtime::Action::widget(operation::scope(
            scope, move_row,
        )))
    }
}

struct MoveRow {
    row: Option<Id>,
    viewport: Option<Rectangle>,
    offset: f32,
}

impl Operation for MoveRow {
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation)) {
        if self.row.is_some() {
            visit(self);
        }
    }

    fn scrollable(
        &mut self,
        id: Option<&Id>,
        bounds: Rectangle,
        _: Rectangle,
        translation: Vector,
        _: &mut dyn operation::Scrollable,
    ) {
        if id == Some(&Id::new(LIST_ID)) {
            self.viewport = Some(bounds + translation);
        }
    }

    fn focusable(
        &mut self,
        id: Option<&Id>,
        bounds: Rectangle,
        state: &mut dyn operation::Focusable,
    ) {
        if self.row.as_ref() == id {
            state.focus();
            if let Some(clip) = self.viewport {
                self.offset = crate::view::shared::scroll::reveal_axis(
                    bounds.y,
                    bounds.height,
                    clip.y,
                    clip.height,
                );
            }
        } else {
            state.unfocus();
        }
    }

    fn finish(&self) -> operation::Outcome<()> {
        if self.offset == 0.0 {
            return operation::Outcome::None;
        }
        let offset = iced::widget::operation::AbsoluteOffset {
            x: 0.0,
            y: self.offset,
        };
        operation::Outcome::Chain(Box::new(operation::scrollable::scroll_by(
            Id::new(LIST_ID),
            offset,
        )))
    }
}

// A directory reply clears the drafts it supersedes. Text entered while the
// worker was listing belongs to the next action, including an intentionally empty field.
#[derive(Default)]
struct Draft {
    value: Option<String>,
    edited: bool,
}

impl Draft {
    fn edit(&mut self, value: String) {
        self.value = Some(value);
        self.edited = true;
    }

    fn settle(&mut self) {
        if !self.edited {
            self.value = None;
        }
    }
}

#[derive(Default)]
pub struct Component {
    generation: Option<u64>,
    directory: String,
    revision: Option<u64>,
    history: VecDeque<String>,
    going_back: bool,
    location: Draft,
    filename: Draft,
    overwrite_name: Option<String>,
    folder_name: Draft,
}

pub fn entry_id(generation: u64, location: &str, name: &str) -> String {
    format!(
        "dialog.file.entry.{generation}.{}",
        Path::new(location).join(name).display()
    )
}

pub(super) fn key_pressed(
    model: &ApplicationModel,
    key: Named,
    focused: &mut dyn FnMut() -> Option<Id>,
) -> Option<Message> {
    if key == Named::Escape {
        return Message::cancel(model);
    }
    if !matches!(key, Named::ArrowUp | Named::ArrowDown | Named::Enter)
        || !model.dialog_browse_available()
    {
        return None;
    }
    let from = focused()?;
    let id = from.to_string();
    let snapshot = model.file_dialog.as_ref()?;
    let page = snapshot.page.as_ref()?;
    let (_, name) = id.rsplit_once('/')?;
    if entry_id(snapshot.generation, &page.location, name) != id {
        return None;
    }
    let index = page.entries.iter().position(|entry| entry.name == name)?;
    let input = if key == Named::Enter {
        if page.entries[index].directory {
            Input::Request(Action::Navigate, name.to_owned())
        } else {
            Input::ActivateFile(name.to_owned())
        }
    } else {
        let next = if key == Named::ArrowDown {
            (index + 1).min(page.entries.len() - 1)
        } else {
            index.saturating_sub(1)
        };
        let name = &page.entries[next].name;
        Input::Pick {
            name: name.clone(),
            focus: Some(RowFocus {
                scope: page_scope(snapshot),
                from,
                to: entry_id(snapshot.generation, &page.location, name).into(),
            }),
        }
    };
    Some(Message::new(snapshot, input))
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
            self.location.settle();
            self.filename.settle();
            self.folder_name.settle();
        }
        // Keep the spelling the user submitted. A fresh component instead
        // presents the native absolute path until the user edits it.
        self.overwrite_name = if !page.overwrite.is_empty() && !self.filename.edited {
            self.filename.value.clone()
        } else {
            None
        };
        self.going_back = false;
    }

    pub(crate) fn submitted(&mut self, back: bool) {
        self.going_back = back;
        for field in [
            &mut self.location,
            &mut self.filename,
            &mut self.folder_name,
        ] {
            field.edited = false;
        }
    }

    pub(crate) fn update(&mut self, message: Message, model: &ApplicationModel) -> Option<Outcome> {
        let snapshot = model.file_dialog.as_ref()?;
        if message.generation != snapshot.generation || !model.dialog_stop_available() {
            return None;
        }
        if !matches!(message.input, Input::Cancel) && message.revision != snapshot.revision {
            return None;
        }
        let (action, path, back) = match message.input {
            Input::Cancel => {
                return Some(Outcome::Stop(FileDialogStop {
                    generation: message.generation,
                }));
            }
            Input::Location(value) => {
                self.location.edit(value);
                return None;
            }
            Input::Filename(value) => {
                self.filename.edit(value);
                return None;
            }
            Input::FolderName(value) => {
                if self.folder_name.value.is_some() {
                    self.folder_name.edit(value);
                }
                return None;
            }
            _ if !model.dialog_browse_available() => return None,
            Input::NewFolder => {
                self.folder_name.value = self.folder_name.value.is_none().then(String::new);
                return None;
            }
            Input::Pick { name, focus } => {
                self.filename.edit(name);
                return focus.map(Outcome::Focus);
            }
            Input::Request(action, path) => {
                if matches!(action, Action::Select | Action::ConfirmOverwrite)
                    && self.selection(snapshot.page.as_ref()?).1 != Some((action, path.as_str()))
                {
                    return None;
                }
                (action, path, false)
            }
            Input::Back(path) => (Action::Navigate, path, true),
            Input::ActivateFile(path) => {
                self.filename.edit(path.clone());
                (Action::Select, path, false)
            }
        };
        Some(Outcome::Browse {
            request: FileDialogBrowse {
                generation: message.generation,
                revision: message.revision,
                action,
                path,
            },
            back,
        })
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
                column![
                    text(context.title)
                        .size(22)
                        .font(fluent_theme::HEADING_FONT),
                    text("Opening…")
                ]
                .spacing(8),
            ));
        };
        let editable = model.dialog_stop_available();
        let cancel = |id, label| action(id, label, editable.then_some(Input::Cancel));
        let ready = model.dialog_browse_available();
        let send = |kind, path: &str| ready.then(|| Input::Request(kind, path.to_owned()));
        let navigate = |path: &str| send(Action::Navigate, path);
        let current = Path::new(&page.location);
        let draft = self.location.value.as_deref().unwrap_or(&page.location);
        let go = navigate(draft).filter(|_| !draft.is_empty());
        let parent = current.parent().filter(|_| page.location != page.root);
        let mut body = column![
            row![
                text(&page.title)
                    .size(22)
                    .font(fluent_theme::HEADING_FONT)
                    .width(Fill),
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
                        .map(|p| Input::Back(p.clone()))
                ),
                action(
                    "dialog.file.parent",
                    "Up",
                    parent.and_then(|p| navigate(p.to_str()?))
                ),
                text_input("Location", draft)
                    .id("dialog.file.location")
                    .on_input_maybe(editable.then_some(Input::Location))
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
        let filename = self.filename.value.as_deref().unwrap_or(&page.overwrite);
        let mut list = column![].spacing(1);
        for entry in &page.entries {
            let selected = filename == entry.name;
            let intent = if entry.directory {
                navigate(&entry.name)
            } else {
                ready.then(|| Input::Pick {
                    focus: None,
                    name: entry.name.clone(),
                })
            };
            let id =
                iced::widget::Id::from(entry_id(snapshot.generation, &page.location, &entry.name));
            list = list.push(controls::selected_cell(
                id.clone(),
                row![
                    status_text(entry.name.as_str()).with_hint().for_target(id),
                    text(if entry.directory { "Folder" } else { "File" })
                        .size(12)
                        .style(fluent_theme::text_secondary)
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
        let mut rows = container(
            scrollable(list)
                .id(LIST_ID)
                .style(fluent_theme::scrollable_default)
                .height(Fill),
        )
        .height(Fill);
        if ready {
            rows = rows.id(page_scope(snapshot));
        }
        body = body.push(rows).push(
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
                    ready.then_some(Input::NewFolder)
                ),
            ]
            .spacing(5),
        );
        if let Some(name) = &self.folder_name.value {
            let create = send(Action::CreateFolder, name).filter(|_| !name.is_empty());
            body = body.push(
                row![
                    text_input("New folder name", name)
                        .id("dialog.file.new_name")
                        .on_input_maybe(editable.then_some(Input::FolderName))
                        .on_submit_maybe(create.clone()),
                    action("dialog.file.create", "Create", create)
                ]
                .spacing(5),
            );
        }
        let (label, choice) = self.selection(page);
        let choose = choice.and_then(|(kind, path)| send(kind, path));
        let mut selection = row![
            text_input(
                if page.mode == FileDialogMode::OpenFolder {
                    "Folder or path"
                } else {
                    "Filename or path"
                },
                filename
            )
            .id("dialog.file.filename")
            .on_input_maybe(editable.then_some(Input::Filename))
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
        if matches!(choice, Some((Action::ConfirmOverwrite, _))) {
            body = body.push(status_text(format!("Replace {}?", page.overwrite)));
        }
        body = body.push(
            row![
                space::horizontal(),
                cancel(STOP_STABLE_ID, "Cancel"),
                button(text(label))
                    .id("dialog.file.select")
                    .focusable()
                    .style(fluent_theme::button_primary)
                    .on_press_maybe(choose),
            ]
            .spacing(6),
        );
        Some(
            crate::view::shared::modal(
                STABLE_ID,
                680.0,
                container(body).height(Length::Fill.max(550.0)).clip(true),
            )
            .map(move |input| Message::new(snapshot, input)),
        )
    }

    fn selection<'a>(&'a self, page: &FileDialogPage) -> (&'static str, Option<(Action, &'a str)>) {
        if !page.overwrite.is_empty()
            && (self.filename.value.is_none() || self.filename.value == self.overwrite_name)
        {
            return ("Replace", Some((Action::ConfirmOverwrite, "")));
        }
        let label = match page.mode {
            FileDialogMode::OpenFile => "Open",
            FileDialogMode::OpenFolder => "Select folder",
            FileDialogMode::SaveFile => "Save",
        };
        let path = self
            .filename
            .value
            .as_deref()
            .filter(|path| !path.is_empty())
            .or_else(|| (page.mode == FileDialogMode::OpenFolder).then_some("."));
        (label, path.map(|path| (Action::Select, path)))
    }
}

fn action<'a>(id: &'static str, label: &'a str, message: Option<Input>) -> Element<'a, Input> {
    button(text(label).single_line())
        .id(id)
        .focusable()
        .on_press_maybe(message)
        .style(fluent_theme::button_secondary)
        .into()
}
