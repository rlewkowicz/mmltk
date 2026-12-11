use super::sidebar::Message;
use crate::fluent_theme::Element;
use crate::generated::{self, AnnotationTool};
use crate::view::shared::controls::{grid, icon_action, selected_cell};
use crate::view::shared::icons::Icon;
use iced::widget::{column, container, row, text};

pub(crate) fn tool_id(tool: crate::generated::AnnotationTool) -> String {
    format!("annotation.tool.{tool:?}").to_ascii_lowercase()
}

pub(super) fn palette(
    model: &crate::view_model::AnnotationModel,
    available: bool,
) -> Element<'_, Message> {
    let ui = model.snapshot.as_ref().map(|snapshot| &snapshot.ui);
    let tools =
        generated::ANNOTATION_TOOL_VALUES
            .iter()
            .copied()
            .fold(grid(36.0, 3), |tools, tool| {
                tools.push(icon_action(
                    tool_id(tool),
                    Icon::Tool(tool),
                    {
                        let (name, key) = binding(tool);
                        key.map_or_else(|| name.to_owned(), |key| format!("{name} · {key}"))
                    },
                    ui.is_some_and(|state| state.editor.tool == tool),
                    (available && ui.is_some_and(|state| tool_available(state, tool)))
                        .then_some(Message::ToolSelected(tool)),
                ))
            });
    crate::view::shared::card(
        "Drawing tools",
        "",
        column![
            tools,
            text(ui.map_or("Open an image to begin", |state| tool_hint(
                state.editor.tool
            )))
            .size(12)
            .style(crate::fluent_theme::text_secondary)
        ]
        .spacing(6),
    )
}

pub(super) fn actions<'a>(
    model: &'a crate::view_model::AnnotationModel,
    settings: &'a crate::view::settings::SettingsModel,
    available: bool,
    settings_available: bool,
) -> Element<'a, super::Message> {
    let ui = model.snapshot.as_ref().map(|snapshot| &snapshot.ui);
    let history: Element<'a, Message> = row![
        icon_action(
            "annotation.undo",
            Icon::Undo,
            "Undo · Ctrl+Z",
            false,
            (available && ui.is_some_and(|s| s.canundo)).then_some(Message::UndoRequested)
        ),
        icon_action(
            "annotation.redo",
            Icon::Redo,
            "Redo · Ctrl+Shift+Z",
            false,
            (available && ui.is_some_and(|s| s.canredo)).then_some(Message::RedoRequested)
        ),
        selected_cell(
            "annotation.hold",
            if ui.is_some_and(|s| s.editor.holdsave) {
                "Release hold"
            } else {
                "Hold"
            },
            ui.is_some_and(|s| s.editor.holdsave),
            ui.filter(|_| available)
                .map(|s| Message::HoldChanged(!s.editor.holdsave))
        )
        .width(iced::Length::Shrink)
    ]
    .align_y(iced::Center)
    .spacing(4)
    .into();
    let has_brush = ui.is_some_and(|state| {
        matches!(
            state.editor.tool,
            AnnotationTool::MaskPaint | AnnotationTool::MaskErase
        )
    });
    let radius = settings.draft.as_ref().map_or_else(
        || generated::default_uiannotationbrushradius().unwrap_or(12),
        |draft| draft.ui.annotationbrushradius,
    );
    let brush: Element<'a, Message> = container(crate::view::workflow::fields::number_i32(
        "Brush radius",
        radius,
        generated::constraint_uiannotationbrushradius(),
        settings_available && has_brush,
        Message::BrushRadiusChanged,
    ))
    .width(112)
    .id("annotation.brush_radius")
    .into();
    let brush = if has_brush {
        brush
    } else {
        crate::view::image_viewer::control_footprint(brush)
    };
    row![
        history.map(super::Message::Sidebar),
        icon_action(
            "annotation.fit",
            Icon::Fit,
            "Fit image · F",
            false,
            Some(super::Message::FitRequested)
        ),
        crate::view::shared::controls::button("Cancel gesture")
            .id("annotation.cancel")
            .focusable()
            .on_press(super::Message::CancelRequested),
        iced::widget::space::horizontal(),
        brush.map(super::Message::Sidebar)
    ]
    .align_y(iced::Center)
    .spacing(6)
    .into()
}

pub(super) fn binding(tool: AnnotationTool) -> (&'static str, Option<char>) {
    match tool {
        AnnotationTool::Select => ("Select", Some('V')),
        AnnotationTool::Box => ("Box", Some('B')),
        AnnotationTool::MaskPaint => ("Paint", Some('P')),
        AnnotationTool::MaskErase => ("Erase", Some('E')),
        AnnotationTool::MaskFill => ("Fill mask", None),
        AnnotationTool::Spline => ("Spline", Some('S')),
        AnnotationTool::Point => ("Point", Some('G')),
        AnnotationTool::Skeleton => ("Joints", Some('K')),
        AnnotationTool::ColorSample => ("Pick color", None),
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
