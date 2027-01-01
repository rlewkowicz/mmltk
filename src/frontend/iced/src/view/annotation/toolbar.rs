use super::sidebar::Message;
use crate::fluent_theme::Element;
use crate::generated::{self, AnnotationTool};
use crate::studio::annotation_toolbar::{self as site, Action};
use crate::view::shared::icons::Icon;

/// Build the lowercase control identity for a drawing tool.
pub(crate) fn tool_id(tool: crate::generated::AnnotationTool) -> String {
    format!("annotation.tool.{tool:?}").to_ascii_lowercase()
}

/// Projects drawing choices for one document snapshot.
pub(crate) struct Tools<'a> {
    /// Editor state supplying the active tool and capabilities.
    pub(super) state: Option<&'a generated::AnnotationUiState>,
    /// Allow tool selection only when native edits are available.
    pub(super) available: bool,
}

/// One drawing control with its icon and keyboard hint.
pub(crate) struct Tool {
    /// Generated tool selected by this control.
    pub(crate) kind: AnnotationTool,
    /// Stable widget identity shared with tool inspection.
    pub(crate) id: String,
    /// Drawing glyph corresponding to the selected tool kind.
    pub(crate) icon: Icon,
    /// Single-letter key label or empty for pointer-only tools.
    pub(crate) shortcut: &'static str,
    /// The installed editor is using this tool.
    pub(crate) selected: bool,
    /// Both document admission and native capabilities allow selection.
    pub(crate) enabled: bool,
}

impl Tools<'_> {
    /// Pair generated tools with icons, shortcuts and selection eligibility.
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

/// History, viewport and brush settings for the annotation action bar.
pub(crate) struct AnnotationToolbar {
    /// Permit undo when the editable document has previous changes.
    pub(crate) undo: bool,
    /// Permit redo when the editable document has reversed changes.
    pub(crate) redo: bool,
    /// Current hold-on-save choice from the editor.
    pub(crate) held: bool,
    /// Document controls have a snapshot and accept edits.
    pub(crate) available: bool,
    /// Expose viewport fitting independently of document availability.
    pub(crate) fit: bool,
    /// Expose gesture cancellation independently of edit admission.
    pub(crate) cancel: bool,
    /// Show brush controls during mask painting or erasing.
    pub(crate) brush: bool,
    /// Settings admission permits a radius change.
    pub(crate) editable: bool,
    /// Draft brush radius in pixels with a default fallback.
    pub(crate) radius: i32,
    /// Generated bounds and identity for the brush setting.
    pub(crate) constraint: generated::SettingsLeafConstraint,
}

impl crate::studio::Page for AnnotationToolbar {
    /// Associate the action bar with the annotation editor.
    const FEATURE: generated::FeatureId = generated::FeatureId::Annotate;
}

/// Build toolbar actions from document capabilities and editable settings.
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

/// Return the assigned key label or empty for tools without shortcuts.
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

/// Check the installed capability list for an enabled matching tool.
fn tool_available(
    state: &crate::generated::AnnotationUiState,
    tool: crate::generated::AnnotationTool,
) -> bool {
    state
        .toolcapabilities
        .iter()
        .any(|capability| capability.tool == tool && capability.available)
}
