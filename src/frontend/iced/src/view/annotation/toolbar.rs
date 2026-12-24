use super::sidebar::Message;
use crate::fluent_theme::Element;
use crate::generated::{self, AnnotationTool};
use crate::studio::annotation_toolbar::{self as site, Action};
use crate::view::shared::icons::Icon;

pub(crate) fn tool_id(tool: crate::generated::AnnotationTool) -> String {
    format!("annotation.tool.{tool:?}").to_ascii_lowercase()
}

pub(crate) struct Tools<'a> {
    pub(super) state: Option<&'a generated::AnnotationUiState>,
    pub(super) available: bool,
}

pub(crate) struct Tool {
    pub(crate) kind: AnnotationTool,
    pub(crate) id: String,
    pub(crate) icon: Icon,
    pub(crate) shortcut: &'static str,
    pub(crate) selected: bool,
    pub(crate) enabled: bool,
}

impl Tools<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = Tool> {
        generated::ANNOTATION_TOOL_VALUES
            .iter()
            .copied()
            .map(|kind| Tool {
                kind,
                id: tool_id(kind),
                icon: Icon::Tool(kind),
                shortcut: shortcut(kind),
                selected: self.state.is_some_and(|state| state.editor.tool == kind),
                enabled: self.available
                    && self.state.is_some_and(|state| tool_available(state, kind)),
            })
    }
}

pub(crate) struct AnnotationToolbar {
    pub(crate) undo: bool,
    pub(crate) redo: bool,
    pub(crate) held: bool,
    pub(crate) available: bool,
    pub(crate) fit: bool,
    pub(crate) cancel: bool,
    pub(crate) brush: bool,
    pub(crate) editable: bool,
    pub(crate) radius: i32,
    pub(crate) constraint: generated::SettingsLeafConstraint,
}

impl crate::studio::Page for AnnotationToolbar {
    const FEATURE: generated::FeatureId = generated::FeatureId::Annotate;
}

pub(super) fn actions<'a>(
    model: &'a crate::view_model::AnnotationModel,
    settings: &'a crate::view::settings::SettingsModel,
    available: bool,
    settings_available: bool,
) -> Element<'a, super::Message> {
    let ui = model.snapshot.as_ref().map(|snapshot| &snapshot.ui);
    let bar = AnnotationToolbar {
        undo: available && ui.is_some_and(|s| s.canundo),
        redo: available && ui.is_some_and(|s| s.canredo),
        held: ui.is_some_and(|s| s.editor.holdsave),
        available: available && ui.is_some(),
        fit: true,
        cancel: true,
        brush: ui.is_some_and(|state| {
            matches!(
                state.editor.tool,
                AnnotationTool::MaskPaint | AnnotationTool::MaskErase
            )
        }),
        editable: settings_available,
        radius: settings.draft.as_ref().map_or_else(
            || generated::default_uiannotationbrushradius().unwrap_or(12),
            |draft| draft.ui.annotationbrushradius,
        ),
        constraint: generated::constraint_uiannotationbrushradius(),
    };
    site::view(&site::State::default(), &bar).map(|action| match action {
        Action::BarUndo => super::Message::Sidebar(Message::UndoRequested),
        Action::BarRedo => super::Message::Sidebar(Message::RedoRequested),
        Action::BarHold(value) => super::Message::Sidebar(Message::HoldChanged(value)),
        Action::BarResize(radius) => super::Message::Sidebar(Message::BrushRadiusChanged(radius)),
        Action::BarFit => super::Message::FitRequested,
        Action::BarCancel => super::Message::CancelRequested,
    })
}

pub(super) fn shortcut(tool: AnnotationTool) -> &'static str {
    match tool {
        AnnotationTool::Select => "V",
        AnnotationTool::Box => "B",
        AnnotationTool::MaskPaint => "P",
        AnnotationTool::MaskErase => "E",
        AnnotationTool::Spline => "S",
        AnnotationTool::Point => "G",
        AnnotationTool::Skeleton => "K",
        AnnotationTool::MaskFill | AnnotationTool::ColorSample => "",
    }
}

fn tool_available(
    state: &crate::generated::AnnotationUiState,
    tool: crate::generated::AnnotationTool,
) -> bool {
    state
        .toolcapabilities
        .iter()
        .any(|capability| capability.tool == tool && capability.available)
}
