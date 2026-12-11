use super::sidebar::Message;
use crate::fluent_theme::Element;
use crate::generated::{self, AnnotationTool};
use crate::view::shared::controls::{grid, icon_action, selected_cell};
use crate::view::shared::icons::Icon;
use iced::widget::{column, container, text};

pub(crate) fn tool_id(tool: crate::generated::AnnotationTool) -> String {
    format!("annotation.tool.{tool:?}").to_ascii_lowercase()
}

pub(super) fn view<'a>(
    model: &'a crate::view_model::AnnotationModel,
    settings: &'a crate::view::settings::SettingsModel,
    available: bool,
    settings_available: bool,
) -> Element<'a, Message> {
    let ui = model.snapshot.as_ref().map(|snapshot| &snapshot.ui);
    let tools =
        generated::ANNOTATION_TOOL_VALUES
            .iter()
            .copied()
            .fold(grid(36.0, 9), |tools, tool| {
                tools.push(icon_action(
                    tool_id(tool),
                    Icon::Tool(tool),
                    tool_label(tool),
                    ui.is_some_and(|state| state.editor.tool == tool),
                    (available && ui.is_some_and(|state| tool_available(state, tool)))
                        .then_some(Message::ToolSelected(tool)),
                ))
            });
    let history = grid(96.0, 3)
        .push(
            icon_action(
                "annotation.undo", Icon::Undo, "Undo · Ctrl+Z", false,
                (available && ui.is_some_and(|state| state.canundo))
                    .then_some(Message::UndoRequested),
            ),
        )
        .push(
            icon_action(
                "annotation.redo", Icon::Redo, "Redo · Ctrl+Shift+Z", false,
                (available && ui.is_some_and(|state| state.canredo))
                    .then_some(Message::RedoRequested),
            ),
        )
        .push(selected_cell(
            "annotation.hold",
            if ui.is_some_and(|state| state.editor.holdsave) {
                "Release hold"
            } else {
                "Hold"
            },
            ui.is_some_and(|state| state.editor.holdsave),
            ui.filter(|_| available)
                .map(|state| Message::HoldChanged(!state.editor.holdsave)),
        ));
    let brush = ui
        .filter(|state| {
            matches!(
                state.editor.tool,
                AnnotationTool::MaskPaint | AnnotationTool::MaskErase
            )
        })
        .map(|_| {
            let radius = settings.draft.as_ref().map_or_else(
                || generated::default_uiannotationbrushradius().unwrap_or(12),
                |draft| draft.ui.annotationbrushradius,
            );
            container(crate::view::workflow::fields::number_i32(
                "Brush radius",
                radius,
                generated::constraint_uiannotationbrushradius(),
                settings.draft.is_some() && settings_available,
                Message::BrushRadiusChanged,
            ))
            .id("annotation.brush_radius")
        });
    container(
        column![
            tools,
            grid(205.0, 2).push(history).push_maybe(brush),
            text(ui.map_or("Open an image to begin", |state| tool_hint(
                state.editor.tool
            )))
            .size(12)
            .style(crate::fluent_theme::text_secondary)
        ]
        .spacing(6),
    )
    .padding(8)
    .width(iced::Fill)
    .style(crate::fluent_theme::container_card)
    .into()
}
fn tool_label(tool: crate::generated::AnnotationTool) -> &'static str {
    use crate::generated::AnnotationTool;
    match tool {
        AnnotationTool::Select => "Select · V",
        AnnotationTool::Box => "Box · B",
        AnnotationTool::MaskPaint => "Paint · P",
        AnnotationTool::MaskErase => "Erase · E",
        AnnotationTool::MaskFill => "Fill mask",
        AnnotationTool::Spline => "Spline · S",
        AnnotationTool::Point => "Point · G",
        AnnotationTool::Skeleton => "Joints · K",
        AnnotationTool::ColorSample => "Pick color",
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

fn tool_hint(tool: crate::generated::AnnotationTool) -> &'static str {
    use crate::generated::AnnotationTool;
    match tool {
        AnnotationTool::Select => {
            "Click an object to select it. Drag its body or a visible handle. Click empty image space to deselect."
        }
        AnnotationTool::Box => "Drag from one corner to the opposite corner to create a rectangle.",
        AnnotationTool::MaskPaint => {
            "Drag to paint a continuous circular stroke. Select an existing mask to extend it."
        }
        AnnotationTool::MaskErase => "Drag to erase support from the selected mask.",
        AnnotationTool::MaskFill => {
            "Click an empty connected region to fill it in the selected mask."
        }
        AnnotationTool::Spline => {
            "Click to add knots. Select mode moves knots and handles. Deselect first to start another spline."
        }
        AnnotationTool::Point => "Click to create a point. Use Select to move it.",
        AnnotationTool::Skeleton => {
            "Click to append connected joints. Use Select to reposition them."
        }
        AnnotationTool::ColorSample => {
            "Click the clean image to sample the selected mask's supported HSV color."
        }
    }
}
