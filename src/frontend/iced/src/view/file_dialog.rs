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

/// Identifies cancellation across picker page changes.
pub const STOP_STABLE_ID: &str = "dialog.file.stop";
/// Targets the file list for keyboard scrolling.
pub const LIST_ID: &str = "dialog.file.entries";

/// Picker input tied to the page that produced it.
#[derive(Debug, Clone)]
pub struct Message {
    /// Opening identity protecting against events from a prior dialog.
    generation: u64,
    /// Page version required for every action except cancellation.
    revision: u64,
    /// Captured edit, focus movement or navigation request.
    input: Input,
}

/// Local interaction awaiting validation against the active picker.
#[derive(Debug, Clone)]
enum Input {
    /// Close the matching dialog independently of its current page.
    Cancel,
    /// Edit the location bar without navigating yet.
    Location(
        /// Directory spelling retained until submission or replacement.
        String,
    ),
    /// Change the proposed selection text.
    Filename(
        /// User spelling preserved across overwrite confirmation.
        String,
    ),
    /// Edit the proposed child directory name.
    FolderName(
        /// New text accepted only while folder entry is visible.
        String,
    ),
    /// Toggle the child directory editor.
    NewFolder,
    /// Select a listed name with optional keyboard focus transfer.
    Pick {
        /// Entry basename rechecked against the current page.
        name: String,
        /// Deferred focus movement for keyboard navigation only.
        focus: Option<RowFocus>,
    },
    /// Open the focused directory or select the focused file.
    ActivateRow(
        /// Entry name resolved from the focused row identity.
        String,
    ),
    /// Submit a picker operation with its path argument.
    Request(
        /// Navigation, selection or confirmation operation.
        Action,
        /// Path interpreted according to the chosen operation.
        String,
    ),
    /// Return to a retained previous directory.
    Back(
        /// History destination removed only after successful navigation.
        String,
    ),
}

impl Message {
    /// Capture the opening identity and revision with the originating input.
    fn new(snapshot: &FileDialogSnapshot, input: Input) -> Self {
        Self {
            generation: snapshot.generation,
            revision: snapshot.revision,
            input,
        }
    }

    /// Create a cancellation message only for a stoppable picker.
    pub(crate) fn cancel(model: &ApplicationModel) -> Option<Self> {
        model
            .file_dialog
            .as_ref()
            .filter(|_| model.dialog_stop_available())
            .map(|snapshot| Self::new(snapshot, Input::Cancel))
    }
}

/// External work requested after updating local picker state.
pub(crate) enum Outcome {
    /// Send a revision-checked command to the file service.
    Browse {
        /// Command bound to the exact listing displayed.
        request: FileDialogBrowse,
        /// Mark this navigation as a trip through history.
        back: bool,
    },
    /// Recheck focus and reveal the destination row.
    Focus(
        /// Deferred movement scoped to the originating page.
        RowFocus,
    ),
    /// Ask the file service to end browsing.
    Stop(
        /// Cancellation bound to the active opening generation.
        FileDialogStop,
    ),
}

/// Derive a widget scope unique to this opening and page revision.
fn page_scope(snapshot: &FileDialogSnapshot) -> String {
    format!(
        "dialog.file.page.{}.{}",
        snapshot.generation, snapshot.revision
    )
}

/// Keyboard focus transfer conditional on an unchanged source row.
#[derive(Debug, Clone)]
pub(crate) struct RowFocus {
    /// Page identity restricting traversal after the shell rebuilds.
    scope: Id,
    /// Row that must still own focus before movement.
    from: Id,
    /// Destination row to focus and reveal.
    to: Id,
}

impl RowFocus {
    /// Recheck focus after reducing the event batch before moving or scrolling.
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

/// Widget operation focusing a row and computing minimal vertical movement.
struct MoveRow {
    /// Target identity, absent if the originating row lost focus.
    row: Option<Id>,
    /// List bounds translated into content coordinates.
    viewport: Option<Rectangle>,
    /// Vertical adjustment in logical pixels needed to reveal the row.
    offset: f32,
}

impl Operation for MoveRow {
    /// Visit descendants only when focus movement remains authorized.
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation)) {
        if self.row.is_some() {
            visit(self);
        }
    }

    /// Capture the file list’s translated viewport for visibility checks.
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

    /// Focus the requested row and compute its reveal offset.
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

    /// Chain a scroll operation only for a nonzero vertical adjustment.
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

/// Text retained across listing replies when edited after submission. An intentional empty edit
/// remains authoritative.
#[derive(Default)]
struct Draft {
    /// An explicit draft including intentionally empty text.
    value: Option<String>,
    /// The user changed this field since the last submitted command.
    edited: bool,
}

impl Draft {
    /// Keep the supplied spelling and protect it from an older reply.
    fn edit(&mut self, value: String) {
        self.value = Some(value);
        self.edited = true;
    }

    /// Allow the next directory change to supersede this text.
    fn submit(&mut self) {
        self.edited = false;
    }

    /// Clear superseded text while retaining edits made during listing.
    fn settle(&mut self) {
        if !self.edited {
            self.value = None;
        }
    }
}

/// Owns picker text, bounded navigation history and overwrite confirmation state.
#[derive(Default)]
pub struct Component {
    /// Current dialog lifetime used to reset all local state.
    generation: Option<u64>,
    /// Last nonempty directory accepted from a ready page.
    directory: String,
    /// Last settled listing version already reconciled.
    revision: Option<u64>,
    /// At most 64 prior locations available for back navigation.
    history: VecDeque<String>,
    /// A submitted command should consume the matching history entry.
    going_back: bool,
    /// Directory text overriding the displayed path during editing.
    location: Draft,
    /// Proposed path used for selection and confirmation.
    filename: Draft,
    /// Submitted spelling preserved while the same overwrite awaits confirmation.
    overwrite_name: Option<String>,
    /// Optional text field for creating a child directory.
    folder_name: Draft,
}

/// Build a row identity from the opening generation and joined display path.
pub fn entry_id(generation: u64, location: &str, name: &str) -> String {
    format!(
        "dialog.file.entry.{generation}.{}",
        Path::new(location).join(name).display()
    )
}

/// Borrow the current snapshot and listing only when browsing is available.
fn rendered_page(model: &ApplicationModel) -> Option<(&FileDialogSnapshot, &FileDialogPage)> {
    let snapshot = model.file_dialog.as_ref()?;
    model
        .dialog_browse_available()
        .then_some((snapshot, snapshot.page.as_ref()?))
}

/// Find an exact basename among the current page entries.
fn row_index(page: &FileDialogPage, name: &str) -> Option<usize> {
    page.entries.iter().position(|entry| entry.name == name)
}

/// Map Escape to cancellation and arrows or Enter to a validated focused row.
pub(super) fn key_pressed(
    model: &ApplicationModel,
    key: Named,
    focused: &mut dyn FnMut() -> Option<Id>,
) -> Option<Message> {
    if key == Named::Escape {
        return Message::cancel(model);
    }
    if !matches!(key, Named::ArrowUp | Named::ArrowDown | Named::Enter) {
        return None;
    }
    let (snapshot, page) = rendered_page(model)?;
    let from = focused()?;
    let id = from.to_string();
    let (_, name) = id.rsplit_once('/')?;
    if entry_id(snapshot.generation, &page.location, name) != id {
        return None;
    }
    let index = row_index(page, name)?;
    let input = if key == Named::Enter {
        Input::ActivateRow(name.to_owned())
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
    /// Borrow all three local fields for submission or settlement.
    fn drafts(&mut self) -> [&mut Draft; 3] {
        [
            &mut self.location,
            &mut self.filename,
            &mut self.folder_name,
        ]
    }

    /// Reconcile ready pages and history, retaining newer edits and resetting on closure or
    /// replacement.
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
            self.drafts().into_iter().for_each(Draft::settle);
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

    /// Remember back navigation and mark current drafts as submitted.
    pub(crate) fn submitted(&mut self, back: bool) {
        self.going_back = back;
        self.drafts().into_iter().for_each(Draft::submit);
    }

    /// Reject stale input, edit local fields or return scoped navigation, focus or cancellation
    /// work.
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
            _ if rendered_page(model).is_none() => return None,
            Input::NewFolder => {
                self.folder_name.value = self.folder_name.value.is_none().then(String::new);
                return None;
            }
            Input::Pick { name, focus } => {
                let page = snapshot.page.as_ref()?;
                let row = &page.entries[row_index(page, &name)?];
                if focus.is_none() && row.directory {
                    return None;
                }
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
            Input::ActivateRow(path) => {
                let page = snapshot.page.as_ref()?;
                let row = &page.entries[row_index(page, &path)?];
                if row.directory {
                    (Action::Navigate, path, false)
                } else {
                    self.filename.edit(path.clone());
                    (Action::Select, path, false)
                }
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

    /// Render the active target’s picker when a dialog context exists.
    pub fn view<'a>(&'a self, model: &'a ApplicationModel) -> Option<Element<'a, Message>> {
        let context = model.dialog_context()?;
        let active = model
            .file_dialog
            .as_ref()
            .filter(|s| s.active && s.target == context.target);
        let ready = rendered_page(model).is_some();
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

    /// Confirm an unchanged overwrite or select typed text, defaulting folder mode to the current
    /// directory.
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

/// Picker shell combining application context with an optional matching listing.
pub(crate) struct Picker<'a> {
    /// Static caption supplied by the active dialog context.
    pub title: &'static str,
    /// Borrowed page projection when the active target matches.
    pub listing: Option<Listing<'a>>,
    /// The current page accepts browsing commands.
    pub ready: bool,
    /// Folder creation is available on the ready listing.
    pub new_folder: bool,
    /// The active opening still admits cancellation.
    pub cancel: bool,
}

impl crate::studio::Global for Picker<'_> {}

/// Directory controls and entry rows for one dialog revision.
pub(crate) struct Listing<'a> {
    /// Borrowed native listing and navigation capabilities.
    pub page: &'a FileDialogPage,
    /// Draft location when present, otherwise the installed display path.
    pub location: &'a str,
    /// Latest history destination if back navigation is possible.
    pub back: Option<&'a str>,
    /// Parent path unless the displayed directory is the picker root.
    pub parent: Option<&'a str>,
    /// Parent basename omitted at the navigation boundary.
    pub ancestor: Option<&'a str>,
    /// Current directory basename if representable as text.
    pub current: Option<&'a str>,
    /// Selection draft falling back to the pending overwrite path.
    pub filename: &'a str,
    /// Child name text when the creation field is visible.
    pub folder_name: Option<&'a str>,
    /// Selection or overwrite confirmation determined by the draft.
    pub action: Action,
    /// Submitted spelling, empty for confirmation and absent without a choice.
    pub choice: Option<&'a str>,
    /// Ready page identity used to constrain deferred keyboard movement.
    pub scope: Option<String>,
    /// Source rows for rendering the current directory page.
    pub entries: Entries<'a>,
}

/// Borrows a listing for generation-scoped row construction.
pub(crate) struct Entries<'a> {
    /// Dialog lifetime included in every entry identity.
    generation: u64,
    /// Native order and directory location underlying the rows.
    page: &'a FileDialogPage,
}

/// One displayed filesystem item with a stable widget identity.
pub(crate) struct Entry<'a> {
    /// Opening-specific control path for focus and activation.
    pub id: String,
    /// Basename borrowed for the lifetime of the listing.
    pub name: &'a str,
    /// Activation should navigate into this entry.
    pub directory: bool,
}

impl Entries<'_> {
    /// Yield rows in service order with generation-specific control identities.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Entry<'_>> {
        self.page.entries.iter().map(|entry| Entry {
            id: entry_id(self.generation, &self.page.location, &entry.name),
            name: &entry.name,
            directory: entry.directory,
        })
    }
}
