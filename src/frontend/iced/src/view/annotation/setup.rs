use super::{Message, sidebar, toolbar};
use crate::fluent_theme::Element;
use crate::generated::{self, FeatureId};
use crate::studio::annotation_setup::{self as site, Action};
use crate::view::settings::SettingsModel;
use crate::view_model::ApplicationModel;

pub(crate) struct AnnotationSetup<'a> {
    pub(crate) source: Option<generated::AnnotationOpen>,
    pub(crate) state: Option<&'a generated::AnnotationUiState>,
    pub(crate) field: u64,
    pub(crate) output: &'a str,
    pub(crate) editable: bool,
    pub(crate) focused: bool,
    pub(crate) legacy: bool,
    pub(crate) open: bool,
    pub(crate) load: bool,
    pub(crate) available: bool,
    pub(crate) tools: toolbar::Tools<'a>,
    pub(crate) objects: Option<sidebar::Objects<'a>>,
    pub(crate) dialogs: Dialogs<'a>,
}

impl crate::studio::Page for AnnotationSetup<'_> {
    const FEATURE: FeatureId = FeatureId::Annotate;
}

pub(crate) struct Dialogs<'a> {
    model: &'a ApplicationModel,
    field: u64,
}

pub(crate) struct Dialog {
    pub(crate) fact: &'static generated::FileDialogFact,
    pub(crate) enabled: bool,
}

impl Dialogs<'_> {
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
    let setup = AnnotationSetup {
        source: model.selected_detail_source(),
        state,
        field,
        output: settings
            .draft
            .as_ref()
            .map_or("", |draft| draft.workflows.annotate.outputdir.as_str()),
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
    site::view(&site::State::default(), &setup).map(|action| match action {
        Action::SetupFocused => Message::TextFocused,
        Action::SetupDirectory(value) => Message::OutputDirectoryChanged(value),
        Action::SetupBrowse(field) => Message::DialogRequested(field),
        Action::SetupOpen => Message::OpenRequested,
        Action::SetupLoad => Message::LoadRequested,
        Action::SetupTool(tool) => Message::Sidebar(sidebar::Message::ToolSelected(tool)),
        Action::SetupObject(index) => Message::Sidebar(sidebar::Message::ObjectSelected(index)),
    })
}
