use super::{Message, sidebar, toolbar};
use crate::fluent_theme::Element;
use crate::generated::{self, FeatureId};
use crate::studio::annotation_setup::{self as site, Action};
use crate::view::settings::SettingsModel;
use crate::view::shared::learning_profiles::LearningProfiles;
use crate::view_model::ApplicationModel;

/// Collect source, file, drawing and object controls for annotation setup.
pub(crate) struct AnnotationSetup<'a> {
    /// Import request for the selected detail image when available.
    pub(crate) source: Option<generated::AnnotationOpen>,
    /// Current editor state borrowed from the document snapshot.
    pub(crate) state: Option<&'a generated::AnnotationUiState>,
    /// Stable settings identity for the output directory picker.
    pub(crate) field: u64,
    /// Directory draft or empty text before settings arrive.
    pub(crate) output: &'a str,
    /// Permit typing in the output field.
    pub(crate) editable: bool,
    /// Notify the editor when setup text acquires focus.
    pub(crate) focused: bool,
    /// A legacy source remains attached to the document.
    pub(crate) legacy: bool,
    /// Allow import after settings settle and the source becomes available.
    pub(crate) open: bool,
    /// Allow loading from a settled destination when document operations are available.
    pub(crate) load: bool,
    /// Native editing is currently admitted.
    pub(crate) available: bool,
    /// Drawing tools projected from the same editor snapshot.
    pub(crate) tools: toolbar::Tools<'a>,
    /// Selectable scene rows when a document is present.
    pub(crate) objects: Option<sidebar::Objects<'a>>,
    /// Picker actions restricted to this output field.
    pub(crate) dialogs: Dialogs<'a>,
}

impl crate::studio::Page for AnnotationSetup<'_> {
    /// Bind the setup panel to the annotation workflow.
    const FEATURE: FeatureId = FeatureId::Annotate;
}

/// Filters installed application dialogs for one annotation destination.
pub(crate) struct Dialogs<'a> {
    /// Application state providing picker declarations and admission checks.
    model: &'a ApplicationModel,
    /// Output declaration key used to filter dialog choices.
    field: u64,
}

/// One matching picker declaration and its current availability.
pub(crate) struct Dialog {
    /// Process-lifetime metadata for the resolved settings picker.
    pub(crate) fact: &'static generated::FileDialogFact,
    /// The application can open this picker for annotation.
    pub(crate) enabled: bool,
}

impl Dialogs<'_> {
    /// Yield only annotation dialogs matching the output declaration.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Dialog> {
        self.model
            .workflow
            .dialogs(FeatureId::Annotate)
            .filter(|fact| fact.stable_field_id == self.field)
            .map(|fact| Dialog {
                fact,
                enabled: self
                    .model
                    .file_dialog_open_available(fact, FeatureId::Annotate),
            })
    }
}

/// Render annotation setup and translate its actions into workspace messages.
pub(super) fn view<'a>(
    model: &'a ApplicationModel,
    settings: &'a SettingsModel,
    editable: bool,
    settled: bool,
) -> Element<'a, Message> {
    let snapshot = model.annotation.snapshot.as_ref();
    let state = snapshot.map(|snapshot| &snapshot.ui);
    let field = generated::constraint_workflowsannotateoutputdir().stable_field_id;
    let available = model.annotation_edit_available();
    let annotate = settings
        .draft
        .as_ref()
        .map(|draft| &draft.workflows.annotate);
    let profiles = LearningProfiles::new(
        model,
        FeatureId::Annotate,
        annotate.map(|annotate| annotate.learningprofile.as_str()),
        settled && snapshot.is_some_and(|snapshot| !snapshot.busy),
    );
    let setup = AnnotationSetup {
        source: model.selected_detail_source(),
        state,
        field,
        output: annotate.map_or("", |annotate| annotate.outputdir.as_str()),
        editable,
        focused: true,
        legacy: snapshot.is_some_and(|snapshot| snapshot.legacysourceattached),
        open: settled && model.annotation_open_available(),
        load: settled && model.annotation_save_available(),
        available,
        tools: toolbar::Tools { state, available },
        objects: state.map(sidebar::Objects::new),
        dialogs: Dialogs { model, field },
    };
    site::view(&site::State::default(), &setup, &profiles).map(|action| match action {
        Action::ProfilesInvoke(profile) => Message::LearningProfile(profile),
        Action::SetupFocused => Message::TextFocused,
        Action::SetupDirectory(value) => Message::OutputDirectoryChanged(value),
        Action::SetupBrowse(field) => Message::DialogRequested(field),
        Action::SetupOpen => Message::OpenRequested,
        Action::SetupLoad => Message::LoadRequested,
        Action::SetupTool(tool) => Message::Sidebar(sidebar::Message::ToolSelected(tool)),
        Action::SetupObject(index) => Message::Sidebar(sidebar::Message::ObjectSelected(index)),
    })
}
