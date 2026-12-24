use crate::fluent_theme::Element;
use crate::generated::{
    FileDialogAction as Action, FileDialogBrowse, FileDialogMode, FileDialogPage,
    FileDialogSnapshot, FileDialogStop,
};
use crate::studio::file_dialog as site;
use crate::view_model::ApplicationModel;
use iced::advanced::widget::operation::{self, Operation};
use iced::{Rectangle, Task, Vector, keyboard::key::Named, widget::Id};
use std::collections::VecDeque;
use std::path::Path;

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

fn page_scope(snapshot: &FileDialogSnapshot) -> String {
    format!(
        "dialog.file.page.{}.{}",
        snapshot.generation, snapshot.revision
    )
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
                scope: page_scope(snapshot).into(),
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
                if matches!(action, Action::Select | Action::ConfirmOverwrite) {
                    let (expected, choice) = self.selection(snapshot.page.as_ref()?);
                    if action != expected || choice != Some(path.as_str()) {
                        return None;
                    }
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
        let ready = model.dialog_browse_available();
        let picker = Picker {
            title: context.title,
            listing: active.and_then(|snapshot| {
                let page = snapshot.page.as_ref()?;
                let current = Path::new(&page.location);
                let parent = current.parent().filter(|_| page.location != page.root);
                let (action, choice) = self.selection(page);
                Some(Listing {
                    page,
                    location: self.location.value.as_deref().unwrap_or(&page.location),
                    back: self.history.back().map(String::as_str),
                    parent: parent.and_then(Path::to_str),
                    ancestor: parent
                        .filter(|path| *path != Path::new(&page.root))
                        .and_then(Path::file_name)
                        .and_then(|name| name.to_str()),
                    current: current.file_name().and_then(|name| name.to_str()),
                    filename: self.filename.value.as_deref().unwrap_or(&page.overwrite),
                    folder_name: self.folder_name.value.as_deref(),
                    action,
                    choice,
                    scope: ready.then(|| page_scope(snapshot)),
                    entries: Entries {
                        generation: snapshot.generation,
                        page,
                    },
                })
            }),
            ready,
            new_folder: ready,
            cancel: model.dialog_stop_available(),
        };
        Some(
            site::view(&site::State::default(), &picker).map(move |event| {
                use site::Action::*;
                let input = match event {
                    PickerCancel => Input::Cancel,
                    PickerLocation(value) => Input::Location(value),
                    PickerFilename(value) => Input::Filename(value),
                    PickerFolderName(value) => Input::FolderName(value),
                    PickerNewFolder => Input::NewFolder,
                    PickerPick(name) => Input::Pick { name, focus: None },
                    PickerRequest(action, path) => Input::Request(action, path),
                    PickerBack(path) => Input::Back(path),
                };
                Message::new(active.expect("the opening dialog has no controls"), input)
            }),
        )
    }

    fn selection<'a>(&'a self, page: &FileDialogPage) -> (Action, Option<&'a str>) {
        if !page.overwrite.is_empty()
            && (self.filename.value.is_none() || self.filename.value == self.overwrite_name)
        {
            return (Action::ConfirmOverwrite, Some(""));
        }
        let path = self
            .filename
            .value
            .as_deref()
            .filter(|path| !path.is_empty())
            .or_else(|| (page.mode == FileDialogMode::OpenFolder).then_some("."));
        (Action::Select, path)
    }
}

pub(crate) struct Picker<'a> {
    pub title: &'static str,
    pub listing: Option<Listing<'a>>,
    pub ready: bool,
    pub new_folder: bool,
    pub cancel: bool,
}

impl crate::studio::Global for Picker<'_> {}

pub(crate) struct Listing<'a> {
    pub page: &'a FileDialogPage,
    pub location: &'a str,
    pub back: Option<&'a str>,
    pub parent: Option<&'a str>,
    pub ancestor: Option<&'a str>,
    pub current: Option<&'a str>,
    pub filename: &'a str,
    pub folder_name: Option<&'a str>,
    pub action: Action,
    pub choice: Option<&'a str>,
    pub scope: Option<String>,
    pub entries: Entries<'a>,
}

pub(crate) struct Entries<'a> {
    generation: u64,
    page: &'a FileDialogPage,
}

pub(crate) struct Entry<'a> {
    pub id: String,
    pub name: &'a str,
    pub directory: bool,
}

impl Entries<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = Entry<'_>> {
        self.page.entries.iter().map(|entry| Entry {
            id: entry_id(self.generation, &self.page.location, &entry.name),
            name: &entry.name,
            directory: entry.directory,
        })
    }
}
